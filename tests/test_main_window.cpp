#include <gtest/gtest.h>

#include "app/MainWindow.h"
#include "platform/FileIO.h"

#include <chrono>
#include <cstring>
#include <thread>

using namespace notepadx;

namespace {

bool spinUntil(const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
        g_main_context_iteration(nullptr, FALSE);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return ready();
}

GtkWidget* findWidget(GtkWidget* root, const std::function<bool(GtkWidget*)>& matches) {
    if (matches(root)) {
        return root;
    }
    GtkWidget* result = nullptr;
    if (GTK_IS_CONTAINER(root)) {
        auto* children = gtk_container_get_children(GTK_CONTAINER(root));
        for (auto* child = children; child && !result; child = child->next) {
            result = findWidget(GTK_WIDGET(child->data), matches);
        }
        g_list_free(children);
    }
    return result;
}

GtkWidget* messageDialogFor(GtkWidget* parent) {
    auto* windows = gtk_window_list_toplevels();
    GtkWidget* result = nullptr;
    for (auto* item = windows; item; item = item->next) {
        auto* widget = GTK_WIDGET(item->data);
        if (GTK_IS_MESSAGE_DIALOG(widget) && gtk_widget_get_visible(widget) &&
            gtk_window_get_transient_for(GTK_WINDOW(widget)) == GTK_WINDOW(parent)) {
            result = widget;
            break;
        }
    }
    g_list_free(windows);
    return result;
}

class MainWindowTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        if (!gtk_init_check(nullptr, nullptr)) {
            return;
        }
        app_ = gtk_application_new("org.notepadx.test", G_APPLICATION_NON_UNIQUE);
        GError* registrationError = nullptr;
        const bool registered = g_application_register(G_APPLICATION(app_), nullptr, &registrationError);
        const std::string registrationMessage = registrationError ? registrationError->message : "";
        g_clear_error(&registrationError);
        ASSERT_TRUE(registered) << registrationMessage;
    }

    static void TearDownTestSuite() {
        g_clear_object(&app_);
    }

    void SetUp() override {
        if (!app_) {
            GTEST_SKIP() << "GTK could not be initialized (no display available)";
        }
        auto* directory = g_dir_make_tmp("notepadx-window-test-XXXXXX", nullptr);
        ASSERT_NE(directory, nullptr);
        profile_ = directory;
        g_free(directory);
        ASSERT_TRUE(writeFileAtomically(profile_ / "settings.json", R"({"fontName":"Monospace"})"));
        ASSERT_TRUE(startWindow());
    }

    bool startWindow() {
        if (window_ && window_->window()) {
            gtk_widget_destroy(window_->window());
            window_.reset();
        }
        window_ = std::make_unique<MainWindow>(app_, profile_);
        window_->show();
        const auto restored = std::make_shared<bool>(false);
        window_->whenSessionRestored([restored] { *restored = true; });
        return spinUntil([&] { return *restored; });
    }

    bool openFile(const std::filesystem::path& path) {
        const auto opened = std::make_shared<std::optional<bool>>();
        window_->openFile(path.string(), [opened](bool success) { *opened = success; });
        return spinUntil([&] { return opened->has_value(); }) && **opened;
    }

    bool respondToWindowClose(int choice) {
        struct CloseResponse {
            GtkWidget* parent;
            int choice;
            bool seen{false};
        } response{window_->window(), choice};
        const auto responseSource = g_timeout_add(1, +[](gpointer data) -> gboolean {
            auto& response = *static_cast<CloseResponse*>(data);
            if (auto* dialog = messageDialogFor(response.parent)) {
                response.seen = true;
                gtk_dialog_response(GTK_DIALOG(dialog), response.choice);
                return G_SOURCE_REMOVE;
            }
            return G_SOURCE_CONTINUE;
        }, &response);
        gtk_window_close(GTK_WINDOW(window_->window()));
        spinUntil([&] { return response.seen || !window_->window(); });
        if (!response.seen) {
            g_source_remove(responseSource);
        }
        return response.seen;
    }

    void TearDown() override {
        if (window_ && window_->window()) {
            gtk_widget_destroy(window_->window());
        }
        window_.reset();
        if (!profile_.empty()) {
            std::error_code error;
            std::filesystem::remove_all(profile_, error);
        }
    }

    static inline GtkApplication* app_{nullptr};
    std::unique_ptr<MainWindow> window_;
    std::filesystem::path profile_;
};

TEST_F(MainWindowTest, ReplaceAllOnNamedTabPromptsBeforeWindowClose) {
    const auto path = profile_ / "document.txt";
    ASSERT_TRUE(writeFileAtomically(path, "foo foo"));
    ASSERT_TRUE(openFile(path));

    window_->showFindBar(true);
    auto* find = findWidget(window_->window(), [](GtkWidget* widget) { return GTK_IS_SEARCH_ENTRY(widget); });
    auto* replacement = findWidget(window_->window(), [](GtkWidget* widget) {
        if (!GTK_IS_ENTRY(widget)) return false;
        const auto* placeholder = gtk_entry_get_placeholder_text(GTK_ENTRY(widget));
        return placeholder && std::strcmp(placeholder, "Replace with...") == 0;
    });
    auto* replaceAll = findWidget(window_->window(), [](GtkWidget* widget) {
        if (!GTK_IS_BUTTON(widget)) return false;
        const auto* label = gtk_button_get_label(GTK_BUTTON(widget));
        return label && std::strcmp(label, "Replace All") == 0;
    });
    ASSERT_NE(find, nullptr);
    ASSERT_NE(replacement, nullptr);
    ASSERT_NE(replaceAll, nullptr);
    gtk_entry_set_text(GTK_ENTRY(find), "foo");
    gtk_entry_set_text(GTK_ENTRY(replacement), "bar");
    gtk_button_clicked(GTK_BUTTON(replaceAll));
    ASSERT_TRUE(spinUntil([&] { return window_->activeEditor()->adapter().getText() == "bar bar"; }));
    ASSERT_TRUE(window_->activeDocument()->isModified());

    ASSERT_TRUE(respondToWindowClose(GTK_RESPONSE_CANCEL));
    ASSERT_NE(window_->window(), nullptr);
    EXPECT_TRUE(window_->activeDocument()->isModified());
    EXPECT_EQ(window_->activeEditor()->adapter().getText(), "bar bar");
    EXPECT_EQ(readFileBytes(path), "foo foo");

    ASSERT_TRUE(respondToWindowClose(GTK_RESPONSE_YES));
    ASSERT_TRUE(spinUntil([&] { return !window_->window(); }));
    EXPECT_EQ(readFileBytes(path), "bar bar");
}

TEST_F(MainWindowTest, FailedSessionDraftKeepsWindowAndTextOpen) {
    ASSERT_TRUE(writeFileAtomically(profile_ / "documents", "blocks the draft directory"));
    window_->activeEditor()->replaceDocumentText("unsaved draft");
    gtk_window_close(GTK_WINDOW(window_->window()));
    ASSERT_TRUE(spinUntil([&] {
        return !window_->window() || messageDialogFor(window_->window());
    }));
    ASSERT_NE(window_->window(), nullptr);
    EXPECT_TRUE(window_->acceptsOpenRequests());
    EXPECT_EQ(window_->activeEditor()->adapter().getText(), "unsaved draft");
    EXPECT_FALSE(std::filesystem::exists(profile_ / "session.json"));
}

TEST_F(MainWindowTest, RestoredUtf16TabSavesInItsOriginalByteOrder) {
    const auto path = profile_ / "utf16.txt";
    const std::string original("\xfe\xff\x00\x41\x00\x0d\x00\x0a\x00\x42\x00\x0a", 12);
    ASSERT_TRUE(writeFileAtomically(path, original));
    SessionState state;
    SessionTab tab;
    tab.id = "utf16-tab";
    tab.title = "utf16.txt";
    tab.filePath = path.string();
    state.tabs.push_back(std::move(tab));
    ASSERT_TRUE(SessionManager::saveSession(state, profile_ / "session.json"));
    ASSERT_TRUE(startWindow());

    ASSERT_NE(window_->activeDocument(), nullptr);
    EXPECT_EQ(window_->activeDocument()->encoding(), "UTF-16 BE");
    EXPECT_EQ(window_->activeEditor()->adapter().getText(), "A\r\nB\n");
    window_->activeEditor()->replaceDocumentText("A\r\n😀\n");

    const auto saved = std::make_shared<std::optional<bool>>();
    ASSERT_TRUE(window_->saveDocument(window_->activeDocument(), path.string(), [saved](bool ok) { *saved = ok; }));
    ASSERT_TRUE(spinUntil([&] { return saved->has_value(); }));
    ASSERT_TRUE(**saved);
    EXPECT_FALSE(window_->activeDocument()->isModified());
    const std::string expected("\xfe\xff\x00\x41\x00\x0d\x00\x0a\xd8\x3d\xde\x00\x00\x0a", 14);
    EXPECT_EQ(readFileBytes(path), expected);
}

TEST_F(MainWindowTest, OpenResolvesDotDotAfterFollowingSymlink) {
    const auto original = profile_ / "notes.txt";
    const auto other = profile_ / "other";
    const auto alias = profile_ / "alias";
    ASSERT_TRUE(std::filesystem::create_directories(other / "leaf"));
    std::filesystem::create_directory_symlink(other / "leaf", alias);
    ASSERT_TRUE(writeFileAtomically(original, "original"));
    ASSERT_TRUE(writeFileAtomically(other / "notes.txt", "resolved"));
    ASSERT_TRUE(openFile(original));
    ASSERT_TRUE(openFile(alias / ".." / "notes.txt"));
    EXPECT_EQ(window_->activeEditor()->adapter().getText(), "resolved");
    ASSERT_TRUE(openFile(other / "notes.txt"));
    EXPECT_EQ(window_->documentStats().first, 2);
}

TEST_F(MainWindowTest, DuplicateBasenamesKeepTheirTabIdentityAfterReorderAndClose) {
    constexpr int tabCount = 50;
    struct OpenResults { int completed{0}; bool allOpened{true}; };
    const auto opened = std::make_shared<OpenResults>();
    for (int i = 0; i < tabCount; ++i) {
        const auto dir = profile_ / ("folder-" + std::to_string(i));
        ASSERT_TRUE(std::filesystem::create_directory(dir));
        const auto path = dir / "same.txt";
        ASSERT_TRUE(writeFileAtomically(path, std::to_string(i)));
        window_->openFile(path.string(), [opened](bool ok) {
            ++opened->completed;
            opened->allOpened &= ok;
        });
    }
    ASSERT_TRUE(spinUntil([&] { return opened->completed == tabCount; }));
    ASSERT_TRUE(opened->allOpened);
    ASSERT_EQ(window_->documentStats().first, tabCount);
    auto* notebook = GTK_NOTEBOOK(findWidget(window_->window(), [](GtkWidget* widget) { return GTK_IS_NOTEBOOK(widget); }));
    ASSERT_NE(notebook, nullptr);
    auto* last = gtk_notebook_get_nth_page(notebook, tabCount - 1);
    ASSERT_NE(last, nullptr);
    gtk_notebook_reorder_child(notebook, last, 0);
    window_->switchToTab(0);
    EXPECT_EQ(window_->activeEditor()->adapter().getText(), "49");
    EXPECT_NE(std::string(gtk_window_get_title(GTK_WINDOW(window_->window()))).find("folder-49"), std::string::npos);

    GdkEventScroll wheel{};
    wheel.type = GDK_SCROLL;
    wheel.direction = GDK_SCROLL_DOWN;
    gboolean handled = FALSE;
    g_signal_emit_by_name(notebook, "scroll-event", &wheel, &handled);
    EXPECT_TRUE(handled);
    EXPECT_EQ(window_->activeEditor()->adapter().getText(), "0");
    ASSERT_TRUE(window_->closeActiveTab());
    EXPECT_EQ(window_->documentStats().first, tabCount - 1);
    EXPECT_NE(window_->activeEditor()->adapter().getText(), "0");
    window_->switchToTab(0);
    EXPECT_EQ(window_->activeEditor()->adapter().getText(), "49");
}

} // namespace
