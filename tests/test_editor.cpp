#include <gtest/gtest.h>
#include "editor/Editor.h"
#include "session/Autosave.h"

#include <gtk/gtk.h>

using namespace notepadx;

class EditorTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        if (!gtk_init_check(nullptr, nullptr)) {
            GTEST_SKIP() << "GTK could not be initialized (no display available)";
        }
    }
};

TEST_F(EditorTest, LineNumberMarginDefaultsToTwoDigitsWithoutShifting) {
    EditorConfig cfg = EditorConfig::createDefault();
    cfg.showLineNumbers = true;
    Editor ed(cfg);

    // Initial 1 line document defaults to 2-digit width on margin 0 (<= 25px)
    const sptr_t width1 = ed.adapter().send(SCI_GETMARGINWIDTHN, 0);
    EXPECT_GT(width1, 0);
    EXPECT_LE(width1, 25);

    // Bookmark margin (margin 1) has 0 width (no wasted padding strip)
    EXPECT_EQ(ed.adapter().send(SCI_GETMARGINWIDTHN, 1), 0);

    // 15 lines still uses 2 digits: width stays exactly the same (no jitter up to 99)
    std::string multiLines;
    for (int i = 1; i <= 15; ++i) {
        multiLines += "Line " + std::to_string(i) + "\n";
    }
    ed.adapter().setText(multiLines);
    const sptr_t width15 = ed.adapter().send(SCI_GETMARGINWIDTHN, 0);
    EXPECT_EQ(width15, width1);

    // Adding 105 lines expands to 3 digits
    std::string hundredLines;
    for (int i = 1; i <= 105; ++i) {
        hundredLines += "Line " + std::to_string(i) + "\n";
    }
    ed.adapter().setText(hundredLines);
    const sptr_t width105 = ed.adapter().send(SCI_GETMARGINWIDTHN, 0);
    EXPECT_GT(width105, width1);
}

TEST_F(EditorTest, SealUndoActionCreatesAtomicSteps) {
    EditorConfig cfg = EditorConfig::createDefault();
    Editor ed(cfg);
    ed.adapter().setText("");

    // Simulate typing first token and sealing action (like pressing Enter or pause)
    const std::string first = "hello ";
    ed.adapter().send(SCI_ADDTEXT, static_cast<uptr_t>(first.size()), reinterpret_cast<sptr_t>(first.data()));
    ed.sealUndoAction();

    // Type second token
    const std::string second = "world";
    ed.adapter().send(SCI_ADDTEXT, static_cast<uptr_t>(second.size()), reinterpret_cast<sptr_t>(second.data()));

    EXPECT_EQ(ed.adapter().getText(), "hello world");

    // First undo removes "world", leaves "hello "
    ed.undo();
    EXPECT_EQ(ed.adapter().getText(), "hello ");

    // Second undo removes "hello "
    ed.undo();
    EXPECT_EQ(ed.adapter().getText(), "");

    // Redo restores "hello "
    ed.redo();
    EXPECT_EQ(ed.adapter().getText(), "hello ");

    // Redo restores "world"
    ed.redo();
    EXPECT_EQ(ed.adapter().getText(), "hello world");
}

TEST_F(EditorTest, ReplaceDocumentTextPreservesEarlierEditsAndSavePoint) {
    Editor ed;
    ed.adapter().setText("foo foo");
    ed.adapter().send(SCI_APPENDTEXT, 1, reinterpret_cast<sptr_t>("!"));
    ASSERT_TRUE(ed.isModified());

    ed.replaceDocumentText("bar bar!");
    EXPECT_EQ(ed.adapter().getText(), "bar bar!");
    EXPECT_TRUE(ed.isModified());

    ed.undo();
    EXPECT_EQ(ed.adapter().getText(), "foo foo!");
    EXPECT_TRUE(ed.isModified());
    ed.undo();
    EXPECT_EQ(ed.adapter().getText(), "foo foo");
    EXPECT_FALSE(ed.isModified());

    ed.redo();
    ed.redo();
    EXPECT_EQ(ed.adapter().getText(), "bar bar!");
    EXPECT_TRUE(ed.isModified());
}

TEST_F(EditorTest, ReplacingSavedTextWithEmptyTextIsUndoable) {
    Editor ed;
    ed.adapter().setText("foo");
    ed.replaceDocumentText("");
    EXPECT_EQ(ed.adapter().getText(), "");
    EXPECT_TRUE(ed.isModified());

    ed.undo();
    EXPECT_EQ(ed.adapter().getText(), "foo");
    EXPECT_FALSE(ed.isModified());
}

TEST_F(EditorTest, LoadingTextResetsCaretViewportAndUndoHistory) {
    Editor ed;
    auto& adapter = ed.adapter();
    const std::string manyLines(120, '\n');
    adapter.setText(manyLines);
    adapter.setCurrentPos(adapter.getLength());
    adapter.setFirstVisibleLine(50);
    ASSERT_GT(adapter.getCurrentPos(), 0);

    const std::string replacement{"A\0B\n", 4};
    adapter.setText(replacement);
    EXPECT_EQ(adapter.getText(), replacement);
    EXPECT_EQ(adapter.getCurrentPos(), 0);
    EXPECT_EQ(adapter.send(SCI_GETANCHOR), 0);
    EXPECT_EQ(adapter.getFirstVisibleLine(), 0);
    EXPECT_FALSE(adapter.canUndo());
    EXPECT_FALSE(ed.isModified());
}

TEST_F(EditorTest, StaleSaveCompletionDoesNotCleanOldUndoSavePoint) {
    Editor ed;
    ed.adapter().setText("original");
    ed.replaceDocumentText("edited");
    ed.markSavePointStale();
    ed.undo();
    EXPECT_EQ(ed.adapter().getText(), "original");
    EXPECT_TRUE(ed.isModified());
    ed.setSavePoint();
    EXPECT_FALSE(ed.isModified());
}

TEST_F(EditorTest, LineNumberVisibilitySurvivesLineCountChanges) {
    Editor ed;
    const auto width = [&] { return ed.adapter().send(SCI_GETMARGINWIDTHN, 0); };
    EXPECT_GT(width(), 0);
    ed.adapter().setLineNumbers(false);
    EXPECT_EQ(width(), 0);
    ed.adapter().setText(std::string(120, '\n'));
    EXPECT_EQ(width(), 0);
    ed.adapter().setLineNumbers(true);
    EXPECT_GT(width(), 0);
    ed.adapter().setLineNumbers(false);
    ed.adapter().setLineNumbers(true);
    EXPECT_GT(width(), 0);
}

TEST_F(EditorTest, LineNumberMarginFollowsZoom) {
    Editor ed;
    ed.adapter().setText(std::string(9, '\n'));
    const auto width = [&] { return ed.adapter().send(SCI_GETMARGINWIDTHN, 0); };
    const auto needed = [&] {
        return ed.adapter().send(SCI_TEXTWIDTH, STYLE_LINENUMBER, reinterpret_cast<sptr_t>("10"));
    };
    const sptr_t normal = width();
    for (int i = 0; i < 6; ++i) {
        ed.adapter().send(SCI_ZOOMIN);
    }
    EXPECT_GT(width(), normal);
    EXPECT_GE(width(), needed());
    ed.adapter().send(SCI_SETZOOM, 0);
    EXPECT_EQ(width(), normal);
    ed.adapter().setLineNumbers(false);
    ed.adapter().send(SCI_ZOOMIN);
    EXPECT_EQ(width(), 0);
}

TEST_F(EditorTest, RuledLinesDrawBeneathEveryRowDownThePage) {
    Editor ed;
    ed.adapter().setWordWrap(true);
    ed.adapter().send(SCI_SETCARETSTYLE, CARETSTYLE_INVISIBLE);
    std::string text;
    for (int i = 0; i < 60; ++i) {
        text += "word ";
    }
    ed.adapter().setText(text + "\nlast");

    GtkWidget* window = gtk_offscreen_window_new();
    gtk_window_set_default_size(GTK_WINDOW(window), 400, 600);
    gtk_container_add(GTK_CONTAINER(window), ed.adapter().widget());
    gtk_widget_show_all(window);

    const auto render = [&] {
        for (int i = 0; i < 1000 && gtk_events_pending(); ++i) {
            gtk_main_iteration_do(FALSE);
        }
        // GTK refuses to draw a widget whose layout is still pending.
        GtkRequisition natural;
        gtk_widget_get_preferred_size(ed.adapter().widget(), nullptr, &natural);
        GtkAllocation area{0, 0, 400, 600};
        gtk_widget_size_allocate(ed.adapter().widget(), &area);
        cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 400, 600);
        cairo_t* cr = cairo_create(surface);
        gtk_widget_draw(ed.adapter().widget(), cr);
        cairo_destroy(cr);
        cairo_surface_flush(surface);
        return surface;
    };
    const auto pixel = [](cairo_surface_t* surface, sptr_t x, sptr_t y) {
        const auto* row = cairo_image_surface_get_data(surface) + y * cairo_image_surface_get_stride(surface);
        return reinterpret_cast<const guint32*>(row)[x];
    };

    cairo_surface_t* plain = render();
    ed.adapter().setRuledLines(true);
    cairo_surface_t* ruled = render();
    ed.adapter().setRuledLines(false);
    cairo_surface_t* restored = render();

    const sptr_t height = ed.adapter().send(SCI_TEXTHEIGHT);
    const sptr_t rows = ed.adapter().send(SCI_WRAPCOUNT, 0) + 1;
    const sptr_t gutter = ed.adapter().send(SCI_GETMARGINWIDTHN, 0);
    const sptr_t x = gutter + 20;
    ASSERT_NE(pixel(plain, x, 599), 0u) << "nothing was rendered";
    ASSERT_NE(pixel(ruled, x, 599), 0u) << "nothing was rendered";
    EXPECT_GT(rows, 2); // the first line really wrapped
    ASSERT_LT((rows + 1) * height, 600);
    for (sptr_t row = 0; (row + 1) * height <= 600; ++row) { // continues past the last text row
        const sptr_t y = (row + 1) * height - 1;
        EXPECT_NE(pixel(plain, x, y), pixel(ruled, x, y)) << "row " << row;
        EXPECT_EQ(pixel(plain, gutter / 2, y), pixel(ruled, gutter / 2, y)) << "gutter, row " << row;
        EXPECT_EQ(pixel(plain, x, y), pixel(restored, x, y)) << "restored, row " << row;
    }

    cairo_surface_destroy(plain);
    cairo_surface_destroy(ruled);
    cairo_surface_destroy(restored);
    gtk_widget_destroy(window);
}

TEST(AutosaveTest, DefaultDelayIs500ms) {
    Autosave autosave([](const std::string&) { return true; });
    EXPECT_EQ(autosave.delayMs(), 500);
}
