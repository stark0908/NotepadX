#include "app/MainWindow.h"

#include <gdk/gdkkeysyms.h>
#include "platform/Encoding.h"
#include "platform/FileIO.h"
#include <filesystem>

namespace notepadx {

struct LoadedTextFile {
    std::string content;
    DetectedEncoding encoding;
    FileVersion version;
    bool containsNul{false};

    const char* warning() const {
        if (encoding.type == EncodingType::Latin1) {
            return "This file is not valid UTF-8. It was opened as ISO-8859-1 and may contain binary data.";
        }
        if (containsNul) {
            return "This file contains NUL bytes. They will be preserved when saving.";
        }
        return nullptr;
    }
};

struct ClosedTabArchive {
    RecentlyClosed history;
    bool loaded{false};

    bool load(const std::filesystem::path& path) {
        if (!loaded) {
            std::error_code error;
            const bool exists = std::filesystem::exists(path, error);
            loaded = !error && (!exists || history.loadFromFile(path));
        }
        return loaded;
    }
};

struct SessionRestore {
    std::deque<std::pair<size_t, SessionTab>> tabs;
    std::vector<size_t> installedPositions;
    std::string failedTabs;
    std::string encodingWarnings;
};

struct SessionSave {
    SessionState state;
    std::deque<std::string> unnamedDocuments;
    std::function<void(bool)> onComplete;
};

namespace {

using WorkClock = std::chrono::steady_clock;

double elapsedMs(WorkClock::time_point begin) {
    return std::chrono::duration<double, std::milli>(WorkClock::now() - begin).count();
}

std::optional<LoadedTextFile> loadTextFile(const std::string& path, FileOpenTiming* timing = nullptr) {
    FileVersion version{};
    const auto beforeRead = timing ? WorkClock::now() : WorkClock::time_point{};
    auto bytes = readFileBytes(path, &version);
    if (timing) timing->readMs = elapsedMs(beforeRead);
    if (!bytes) {
        return std::nullopt;
    }
    const auto beforeDecode = timing ? WorkClock::now() : WorkClock::time_point{};
    auto encoding = Encoding::detect(*bytes);
    if (encoding.type == EncodingType::Utf8) {
        const bool containsNul = bytes->find('\0') != std::string::npos;
        if (timing) timing->decodeMs = elapsedMs(beforeDecode);
        return LoadedTextFile{std::move(*bytes), std::move(encoding), version, containsNul};
    }
    auto content = Encoding::toUtf8(*bytes, encoding.type);
    if (!content) {
        return std::nullopt;
    }
    const bool containsNul = content->find('\0') != std::string::npos;
    if (timing) timing->decodeMs = elapsedMs(beforeDecode);
    return LoadedTextFile{std::move(*content), std::move(encoding), version, containsNul};
}

EncodingType encodingType(std::string_view name) {
    if (name == "UTF-8 BOM") return EncodingType::Utf8Bom;
    if (name == "ISO-8859-1") return EncodingType::Latin1;
    if (name == "UTF-16 LE") return EncodingType::Utf16Le;
    if (name == "UTF-16 BE") return EncodingType::Utf16Be;
    return EncodingType::Utf8;
}

} // namespace

MainWindow::MainWindow(GtkApplication* app, const std::filesystem::path& profile)
    : window_(gtk_application_window_new(app)),
      mainBox_(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0)),
      settingsPath_(profile.empty() ? Settings::defaultSettingsFile() : profile / "settings.json"),
      sessionPath_(profile.empty() ? SessionManager::defaultSessionFile() : profile / "session.json"),
      historyPath_(profile.empty() ? SessionManager::defaultTrashFile() : profile / "trash.json"),
      docStore_(profile.empty() ? DocumentStore::defaultStorageDir() : profile / "documents"),
      recentlyClosed_(std::make_shared<ClosedTabArchive>()),
      autosave_([this](const std::string& docId) { return queueDocumentCheckpoint(docId); }, 500) {
    if (!settings_.loadFromFile(settingsPath_) && !profile.empty()) {
        settings_.loadFromFile();
    }
    setupMenuBar();

    gtk_window_set_title(GTK_WINDOW(window_), "NotepadX");
    gtk_window_set_default_size(GTK_WINDOW(window_), 900, 600);
    setupAppIcon();

    gtk_container_add(GTK_CONTAINER(window_), mainBox_);
    gtk_box_pack_start(GTK_BOX(mainBox_), menuBar_->widget(), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mainBox_), tabBar_.widget(), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(mainBox_), searchBar_.widget(), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mainBox_), statusBar_.widget(), FALSE, FALSE, 0);

    statusBar_.setLanguageClickedCallback([this]() {
        menuBar_->showLanguageMenu();
    });
    statusBar_.setEolClickedCallback([this]() {
        if (auto* ed = activeEditor()) {
            const int cur = ed->config().eolMode;
            const int next = (cur == 0) ? 2 : 0;
            auto cfg = ed->config();
            cfg.eolMode = next;
            ed->applyConfig(cfg);
            ed->adapter().send(SCI_CONVERTEOLS, next);
            statusBar_.updateEol(next);
        }
    });

    autosave_.setTimerScheduler([this](uint32_t delayMs, std::function<void()> cb) {
        if (autosaveTimeoutId_ != 0) {
            if (auto* source = g_main_context_find_source_by_id(nullptr, autosaveTimeoutId_)) {
                g_source_set_ready_time(source, g_get_monotonic_time() + delayMs * G_TIME_SPAN_MILLISECOND);
                return;
            }
        }
        struct TimeoutData {
            MainWindow* self;
            std::function<void()> cb;
        };
        auto* data = new TimeoutData{this, std::move(cb)};
        autosaveTimeoutId_ = g_timeout_add_full(G_PRIORITY_DEFAULT, delayMs, +[](gpointer ptr) -> gboolean {
            auto* d = static_cast<TimeoutData*>(ptr);
            d->self->autosaveTimeoutId_ = 0;
            d->cb();
            return G_SOURCE_REMOVE;
        }, data, +[](gpointer ptr) { delete static_cast<TimeoutData*>(ptr); });
    }, [this]() {
        if (autosaveTimeoutId_ != 0) {
            g_source_remove(autosaveTimeoutId_);
            autosaveTimeoutId_ = 0;
        }
    });

    tabBar_.setTabChangedCallback([this](int /*pageIndex*/, Document* doc) {
        if (doc) {
            const bool switchedDocument = activeTabId_ != doc->id();
            activeTabId_ = doc->id();
            docManager_.setActiveDocument(doc);
            updateWindowTitle();
            updateStatusBar();
            if (auto* ed = activeEditor()) {
                gtk_widget_grab_focus(ed->widget());
            }
            if (switchedDocument) {
                cancelSearch();
                clearSearchHighlights();
                if (searchBar_.isVisible()) {
                    highlightMatches(searchBar_.currentOptions());
                }
            }
        }
    });

    tabBar_.setTabCloseCallback([this](int pageIndex, Document* /*doc*/) {
        closeTab(pageIndex);
    });

    tabBar_.setTabCloseOthersCallback([this](int keepPageIndex) {
        closeOtherTabs(keepPageIndex);
    });

    tabBar_.setTabCloseAllCallback([this]() {
        closeAllTabs();
    });

    g_signal_connect(window_, "delete-event", G_CALLBACK(onDeleteEvent), this);
    g_signal_connect(window_, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer data) {
        auto* self = static_cast<MainWindow*>(data);
        self->window_ = nullptr;
        self->cancelSearch();
        self->dispatcher_.stop();
        self->fileWatcher_.unwatchAll();
    }), this);

    setupShortcuts();
    setupDragAndDrop();
    setupSearch();
    restoreSession();
}

MainWindow::~MainWindow() {
    searchLifetime_.reset();
    dispatcher_.stop();
    cancelSearch();
    if (searchHighlightId_ != 0) {
        g_source_remove(searchHighlightId_);
    }
    if (searchRefreshId_ != 0) {
        g_source_remove(searchRefreshId_);
    }
    autosave_.setTimerScheduler({}, {});
    if (settingsTimeoutId_ != 0) {
        g_source_remove(settingsTimeoutId_);
    }
    if (iconIdleId_ != 0) {
        g_source_remove(iconIdleId_);
    }
}

Document* MainWindow::newTab() {
    return openDocument(docManager_.createUntitledDocument(), "");
}

Document* MainWindow::openDocument(std::unique_ptr<Document> doc, std::string_view content,
                                   std::optional<FileVersion> fileVersion, bool activate, int position,
                                   TextInstallTiming* timing) {
    if (!doc) {
        return nullptr;
    }

    const std::string filePath = doc->filePath();
    auto* previous = activeDocument();
    Document* rawDoc = docManager_.addDocument(std::move(doc));
    if (!rawDoc) {
        return nullptr;
    }
    auto editor = std::make_unique<Editor>(settings_.editorConfig());

    if (!content.empty()) {
        editor->adapter().setText(content, timing);
    }

    const std::string lang = (rawDoc->language().empty() || rawDoc->language() == "Plain Text") && !rawDoc->filePath().empty()
        ? lexerManager_.detectLanguage(rawDoc->filePath())
        : rawDoc->language();
    rawDoc->setLanguage(lang);
    lexerManager_.applyLanguage(editor->adapter(), lang, settings_.isDarkTheme());

    // Setup search highlight indicator
    constexpr int kSearchIndicator = 8;
    editor->adapter().send(SCI_INDICSETSTYLE, kSearchIndicator, INDIC_ROUNDBOX);
    editor->adapter().send(SCI_INDICSETFORE, kSearchIndicator, 0x00D7FF); // Gold / orange
    editor->adapter().send(SCI_INDICSETALPHA, kSearchIndicator, 100);
    editor->adapter().send(SCI_INDICSETOUTLINEALPHA, kSearchIndicator, 180);

    editor->setModifiedChangedCallback([this, rawDoc](bool modified) {
        if (rawDoc->isModified() == modified) {
            return;
        }
        rawDoc->setModified(modified);
        updateTabTitle(*rawDoc);
        if (docManager_.activeDocument() == rawDoc) {
            updateWindowTitle();
            updateStatusBar();
        }
    });

    editor->setContentChangedCallback([this, rawDoc]() {
        rawDoc->noteContentChange();
        if (rawDoc->isUnnamed()) {
            autosave_.markDirty(rawDoc->id());
        }
        if (rawDoc == activeDocument()) {
            if (searchCache_.text) {
                cancelSearch();
            }
            if (searchBar_.isVisible() && !applyingSearchReplacement_) {
                scheduleSearchRefresh();
            }
        }
    });

    editor->setUpdateUiCallback([this]() {
        updateStatusBar();
    });

    editor->setMarginClickCallback([this](int line, int margin) {
        if (margin == 0 || margin == 1) {
            toggleBookmark(line);
        }
    });

    GtkWidget* edWidget = editor->widget();
    const std::string docId = rawDoc->id();
    editors_[docId] = std::move(editor);

    if (!activate && previous) {
        docManager_.setActiveDocument(previous);
    }
    tabBar_.addTab(rawDoc, edWidget, activate || !previous, position);
    if (docManager_.documentsWithTitle(rawDoc->title()).size() == 2) {
        updateTitleGroupIfSize(rawDoc->title(), 2);
    } else {
        updateTabTitle(*rawDoc);
    }
    updateWindowTitle();

    if (!filePath.empty()) {
        watchDocument(*rawDoc, fileVersion);
    }

    return rawDoc;
}

void MainWindow::openFile(std::string filePath, std::function<void(bool)> onComplete) {
    if (filePath.empty() || !acceptsOpenRequests()) {
        if (onComplete) {
            onComplete(false);
        }
        return;
    }
    pendingOpens_.push_back({std::move(filePath), std::move(onComplete)});
    startNextOpen();
}

void MainWindow::startNextOpen() {
    if (openInFlight_ || pendingOpens_.empty() || !window_ || closingWindow_ || restoringSession_) {
        return;
    }
    auto request = std::move(pendingOpens_.front());
    pendingOpens_.pop_front();
    openInFlight_ = true;
    const std::weak_ptr<int> lifetime = searchLifetime_;
    const bool measure = fileOpenTiming_.has_value();
    fileReader_.submit([this, lifetime, measure, request = std::move(request)]() mutable {
        std::string targetPath;
        FileOpenTiming timing;
        try {
            const auto beforePath = measure ? WorkClock::now() : WorkClock::time_point{};
            std::error_code error;
            const auto canonical = std::filesystem::canonical(request.path, error);
            if (!error) {
                targetPath = canonical.string();
            }
            if (measure) timing.pathMs = elapsedMs(beforePath);
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, request = std::move(request), targetPath = std::move(targetPath), timing,
                          measure]() mutable {
            if (lifetime.expired()) {
                return;
            }
            if (!acceptsOpenRequests()) {
                completeOpen(request.onComplete, false);
            } else if (targetPath.empty()) {
                showFileError("Could not resolve the file path.", request.path);
                completeOpen(request.onComplete, false);
            } else if (auto* existing = docManager_.findByPath(targetPath)) {
                switchToTab(tabBar_.indexOfDocument(existing));
                completeOpen(request.onComplete, true);
            } else {
                loadOpenPath(std::move(targetPath), std::move(request.onComplete), timing, measure);
            }
        });
    });
}

void MainWindow::loadOpenPath(std::string path, std::function<void(bool)> onComplete, FileOpenTiming timing, bool measure) {
    const std::weak_ptr<int> lifetime = searchLifetime_;
    fileReader_.submit([this, lifetime, path = std::move(path), onComplete = std::move(onComplete), timing,
                        measure]() mutable {
        std::optional<LoadedTextFile> loaded;
        try {
            loaded = loadTextFile(path, measure ? &timing : nullptr);
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, path = std::move(path), onComplete = std::move(onComplete),
                          loaded = std::move(loaded), timing, measure] {
            if (lifetime.expired()) {
                return;
            }
            bool opened = false;
            if (acceptsOpenRequests()) {
                if (auto* existing = docManager_.findByPath(path)) {
                    switchToTab(tabBar_.indexOfDocument(existing));
                    opened = true;
                } else if (savingTargets_.contains(path)) {
                    showFileError("The file is currently being saved. Open it again after the save completes.", path);
                } else if (loaded) {
                    const auto beforeInstall = measure ? WorkClock::now() : WorkClock::time_point{};
                    opened = installOpenedFile(path, *loaded) != nullptr;
                    if (measure && fileOpenTiming_) {
                        fileOpenTiming_->pathMs += timing.pathMs;
                        fileOpenTiming_->readMs += timing.readMs;
                        fileOpenTiming_->decodeMs += timing.decodeMs;
                        fileOpenTiming_->installMs += elapsedMs(beforeInstall);
                    }
                } else {
                    showFileError("Could not read or decode the file.", path);
                }
            }
            completeOpen(onComplete, opened);
        });
    });
}

void MainWindow::completeOpen(const std::function<void(bool)>& onComplete, bool opened) {
    if (onComplete) {
        onComplete(opened);
    }
    openInFlight_ = false;
    startNextOpen();
}

Document* MainWindow::installOpenedFile(const std::string& targetPath, const LoadedTextFile& loaded) {
    const auto& content = loaded.content;
    auto* textTiming = fileOpenTiming_ ? &fileOpenTiming_->textInstall : nullptr;
    if (const char* warning = loaded.warning()) {
        showFileError(warning, targetPath, GTK_MESSAGE_WARNING);
    }

    noteRecentFile(targetPath);

    // If current tab is unnamed, empty, and unmodified -> reuse it
    Document* current = activeDocument();
    if (current && current->isUnnamed() && !current->isModified() && !reopeningClosedTab_ &&
        !savingDocuments_.contains(current->id()) && !closingTabs_.contains(current->id())) {
        auto it = editors_.find(current->id());
        if (it != editors_.end() && it->second->adapter().getLength() == 0) {
            if (checkpointedRevisions_.contains(current->id()) || checkpointWrites_.contains(current->id())) {
                removeDocumentCheckpoint(current->id());
            }
            setDocumentPath(*current, targetPath);
            current->setEncoding(loaded.encoding.name);
            it->second->adapter().setText(content, textTiming);
            it->second->setSavePoint();
            const std::string lang = lexerManager_.detectLanguage(targetPath);
            current->setLanguage(lang);
            lexerManager_.applyLanguage(it->second->adapter(), lang, settings_.isDarkTheme());
            updateWindowTitle();
            updateStatusBar();
            watchDocument(*current, loaded.version);
            return current;
        }
    }

    auto doc = std::make_unique<Document>("", "", targetPath);
    doc->setEncoding(loaded.encoding.name);
    doc->setLanguage(lexerManager_.detectLanguage(targetPath));
    return openDocument(std::move(doc), content, loaded.version, true, -1, textTiming);
}

bool MainWindow::openFileDialog() {
    GtkWidget* dialog = gtk_file_chooser_dialog_new(
        "Open File",
        GTK_WINDOW(window_),
        GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Open", GTK_RESPONSE_ACCEPT,
        nullptr
    );

    bool success = false;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        char* filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (filename) {
            openFile(filename);
            success = true;
            g_free(filename);
        }
    }
    gtk_widget_destroy(dialog);
    return success;
}

bool MainWindow::saveActiveDocument() {
    Document* doc = activeDocument();
    if (!doc) {
        return false;
    }

    if (doc->isUnnamed()) {
        return saveActiveDocumentAs();
    }
    return saveDocument(doc, doc->filePath());
}

bool MainWindow::saveActiveDocumentAs() {
    Document* doc = activeDocument();
    if (!doc) {
        return false;
    }
    const std::string docId = doc->id();
    const auto revision = doc->revision();
    const auto originalPath = doc->filePath();

    GtkWidget* dialog = gtk_file_chooser_dialog_new(
        "Save File As",
        GTK_WINDOW(window_),
        GTK_FILE_CHOOSER_ACTION_SAVE,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Save", GTK_RESPONSE_ACCEPT,
        nullptr
    );

    if (!doc->isUnnamed()) {
        gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(dialog), doc->filePath().c_str());
    } else {
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), doc->title().c_str());
    }

    bool success = false;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        char* filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (filename) {
            doc = docManager_.findById(docId);
            if (doc && doc->revision() == revision && doc->filePath() == originalPath) {
                success = saveDocument(doc, filename);
            }
            g_free(filename);
        }
    }
    gtk_widget_destroy(dialog);
    return success;
}

bool MainWindow::saveDocument(Document* doc, const std::string& requestedPath, std::function<void(bool)> onComplete) {
    if (!doc || requestedPath.empty()) {
        if (onComplete) onComplete(false);
        return false;
    }
    const std::string id = doc->id();
    const auto editor = editors_.find(id);
    if (editor == editors_.end() || (!onComplete && closingTabs_.contains(id)) || !savingDocuments_.insert(id).second) {
        if (onComplete) onComplete(false);
        return false;
    }
    std::optional<std::string> text;
    if (doc->isModified() || doc->filePath() != requestedPath) {
        text = editor->second->adapter().getText();
    }
    auto request = std::make_shared<FileSave>(FileSave{id, doc->filePath(), requestedPath, doc->encoding(),
        std::move(text), doc->revision(), std::nullopt, std::move(onComplete)});
    const std::weak_ptr<int> lifetime = searchLifetime_;
    persistenceWriter_.submit([this, lifetime, request] {
        bool resolved = false;
        try {
            std::error_code error;
            const auto absolute = std::filesystem::absolute(request->targetPath, error);
            if (!error) {
                const auto normalized = std::filesystem::weakly_canonical(absolute, error);
                request->targetPath = error ? absolute.lexically_normal().string() : normalized.string();
                request->expected = readFileVersion(request->targetPath);
                resolved = true;
            }
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, request, resolved] {
            if (!lifetime.expired() && window_) {
                if (resolved) {
                    confirmFileSave(request);
                } else {
                    completeFileSave(request, std::nullopt, "Could not resolve the path for saving.");
                }
            }
        });
    });
    return true;
}

void MainWindow::confirmFileSave(const std::shared_ptr<FileSave>& request) {
    auto* doc = docManager_.findById(request->id);
    if (!doc || doc->filePath() != request->oldPath) {
        completeFileSave(request, std::nullopt);
        return;
    }
    const auto* alreadyOpen = docManager_.findByPath(request->targetPath);
    if ((alreadyOpen && alreadyOpen != doc) || !savingTargets_.emplace(request->targetPath, request->id).second) {
        completeFileSave(request, std::nullopt, "The target file is open or being saved in another tab.");
        return;
    }
    const auto original = documentFileVersions_.find(request->id);
    const bool currentPath = request->oldPath == request->targetPath;
    const bool diskChanged = original == documentFileVersions_.end() || original->second != request->expected;
    if (!request->text && currentPath && request->expected && !diskChanged) {
        request->unchanged = true;
        completeFileSave(request, request->expected);
        return;
    }
    if (!request->text) {
        if (doc->revision() != request->revision) {
            completeFileSave(request, std::nullopt, "The document changed before the save could start.");
            return;
        }
        request->text = editors_.at(request->id)->adapter().getText();
    }
    if ((currentPath && diskChanged) || (!currentPath && request->expected)) {
        const char* message = currentPath ? "This file changed on disk since it was loaded."
                                          : "Replace the existing file?";
        GtkWidget* dialog = gtk_message_dialog_new(GTK_WINDOW(window_), GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING,
                                                  GTK_BUTTONS_NONE, "%s", message);
        gtk_dialog_add_button(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL);
        gtk_dialog_add_button(GTK_DIALOG(dialog), "Overwrite", GTK_RESPONSE_YES);
        gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
        const gint response = gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
        doc = docManager_.findById(request->id);
        if (response != GTK_RESPONSE_YES || !doc || doc->revision() != request->revision ||
            doc->filePath() != request->oldPath) {
            completeFileSave(request, std::nullopt);
            return;
        }
    }

    const std::weak_ptr<int> lifetime = searchLifetime_;
    persistenceWriter_.submit([this, lifetime, request] {
        std::optional<FileVersion> installed;
        const char* error = "Could not save the file. The on-disk file may have changed.";
        try {
            const auto type = encodingType(request->encoding);
            const auto encoded = type == EncodingType::Utf8 ? std::optional<std::string>{} :
                                 Encoding::fromUtf8(*request->text, type);
            if (encoded || (type == EncodingType::Utf8 && Encoding::isValidUtf8(*request->text))) {
                FileVersion version{};
                if (writeFileAtomically(request->targetPath, encoded ? *encoded : *request->text, true,
                                        &request->expected, &version)) {
                    installed = version;
                }
            } else {
                error = "The document cannot be saved in its current encoding.";
            }
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, request, installed, error] {
            if (!lifetime.expired() && window_) {
                completeFileSave(request, installed, installed ? nullptr : error);
            }
        });
    });
}

void MainWindow::completeFileSave(const std::shared_ptr<FileSave>& request, std::optional<FileVersion> installed,
                                  const char* error) {
    savingDocuments_.erase(request->id);
    const auto target = savingTargets_.find(request->targetPath);
    if (target != savingTargets_.end() && target->second == request->id) {
        savingTargets_.erase(target);
    }
    bool savedCurrentRevision = false;
    auto* doc = docManager_.findById(request->id);
    if (installed && doc && doc->filePath() == request->oldPath) {
        auto& editor = *editors_.at(request->id);
        savedCurrentRevision = doc->revision() == request->revision;
        noteRecentFile(request->targetPath);
        if (doc->isUnnamed()) {
            removeDocumentCheckpoint(doc->id());
        } else if (request->oldPath != request->targetPath) {
            fileWatcher_.unwatch(request->oldPath);
        }
        setDocumentPath(*doc, request->targetPath);
        if (savedCurrentRevision) {
            editor.setSavePoint();
        } else if (!request->unchanged) {
            editor.markSavePointStale();
        }
        if (request->oldPath != request->targetPath) {
            doc->setLanguage(lexerManager_.detectLanguage(request->targetPath));
            lexerManager_.applyLanguage(editor.adapter(), doc->language(), settings_.isDarkTheme());
        }
        watchDocument(*doc, installed);
        updateWindowTitle();
        updateStatusBar();
    } else if (error) {
        showFileError(error, request->targetPath);
    }
    if (!installed && doc && !doc->isUnnamed()) {
        const auto version = documentFileVersions_.find(doc->id());
        if (version != documentFileVersions_.end()) {
            watchDocument(*doc, version->second);
        }
    }
    if (request->onComplete) {
        request->onComplete(savedCurrentRevision);
    }
    prepareToCloseWindow();
}

void MainWindow::promptToSaveIfModified(Document* doc, std::function<void(bool)> onComplete) {
    if (!doc || !doc->isModified()) {
        onComplete(true);
        return;
    }

    // Unnamed documents are frictionlessly persisted to trash without prompts
    if (doc->isUnnamed()) {
        onComplete(true);
        return;
    }

    const std::string docId = doc->id();
    const auto revision = doc->revision();
    const std::string filePath = doc->filePath();
    std::string msg = "Save changes to \"" + doc->title() + "\" before closing?";
    GtkWidget* dialog = gtk_message_dialog_new(
        GTK_WINDOW(window_),
        GTK_DIALOG_MODAL,
        GTK_MESSAGE_QUESTION,
        GTK_BUTTONS_NONE,
        "%s", msg.c_str()
    );

    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(dialog),
        "If you close without saving, your changes will be discarded."
    );

    gtk_dialog_add_button(GTK_DIALOG(dialog), "Don't Save", GTK_RESPONSE_NO);
    gtk_dialog_add_button(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL);
    gtk_dialog_add_button(GTK_DIALOG(dialog), "Save", GTK_RESPONSE_YES);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_YES);

    const gint response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);

    doc = docManager_.findById(docId);
    if (!doc) {
        onComplete(true);
        return;
    }
    if (doc->revision() != revision || doc->filePath() != filePath) {
        onComplete(false);
        return;
    }
    if (response == GTK_RESPONSE_YES) {
        saveDocument(doc, filePath, std::move(onComplete));
        return;
    }
    onComplete(response == GTK_RESPONSE_NO);
}

void MainWindow::watchDocument(const Document& doc, std::optional<FileVersion> version) {
    documentFileVersions_[doc.id()] = version;
    if (!fileWatcher_.watch(doc.filePath(), version, [this](const std::string& path, std::optional<FileVersion> changed) {
        onExternalFileChanged(path, changed);
    })) {
        showFileError("Could not monitor the file for external changes.", doc.filePath(), GTK_MESSAGE_WARNING);
    }
}

void MainWindow::onExternalFileChanged(const std::string& path, std::optional<FileVersion> version) {
    const auto* doc = docManager_.findByPath(path);
    if (!doc) {
        return;
    }
    if (closingWindow_) {
        deferredWatchChecks_.insert(path);
        return;
    }
    if (savingDocuments_.contains(doc->id())) {
        return;
    }

    if (!version) {
        showFileError("The file is no longer available on disk. The open document was kept.", path, GTK_MESSAGE_WARNING);
        return;
    }
    const std::string docId = doc->id();
    if (!reloadPrompts_.insert(docId).second) {
        return;
    }
    std::string msg = "\"" + doc->title() + "\" has been modified by another program.\nDo you want to reload it?";
    GtkWidget* dialog = gtk_message_dialog_new(
        GTK_WINDOW(window_),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        GTK_MESSAGE_QUESTION,
        GTK_BUTTONS_YES_NO,
        "%s", msg.c_str()
    );

    if (doc->isModified()) {
        gtk_message_dialog_format_secondary_text(
            GTK_MESSAGE_DIALOG(dialog),
            "Reloading will discard your current unsaved modifications."
        );
    }

    struct ReloadPrompt {
        MainWindow* window;
        std::weak_ptr<int> lifetime;
        std::string id;
        std::string path;
        uint64_t revision;
    };
    auto* request = new ReloadPrompt{this, searchLifetime_, docId, path, doc->revision()};
    g_object_set_data_full(G_OBJECT(dialog), "notepadx-reload-prompt", request,
                           +[](gpointer data) { delete static_cast<ReloadPrompt*>(data); });
    g_signal_connect(dialog, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer data) {
        auto* prompt = static_cast<ReloadPrompt*>(data);
        if (!prompt->lifetime.expired()) {
            prompt->window->reloadPrompts_.erase(prompt->id);
        }
    }), request);
    g_signal_connect(dialog, "response", G_CALLBACK(+[](GtkDialog* widget, gint response, gpointer data) {
        const auto prompt = *static_cast<ReloadPrompt*>(data);
        gtk_widget_destroy(GTK_WIDGET(widget));
        if (response == GTK_RESPONSE_YES && !prompt.lifetime.expired() && !prompt.window->closingWindow_) {
            prompt.window->reloadDocument(prompt.id, prompt.path, prompt.revision);
        }
    }), request);
    gtk_widget_show(dialog);
}

void MainWindow::reloadDocument(const std::string& docId, const std::string& path, uint64_t revision) {
    const auto* doc = docManager_.findById(docId);
    if (!doc || doc->filePath() != path) {
        return;
    }
    if (doc->revision() != revision) {
        showFileError("The document changed after the reload prompt. The open document was kept.", path,
                      GTK_MESSAGE_WARNING);
        return;
    }

    const std::weak_ptr<int> lifetime = searchLifetime_;
    fileReader_.submit([this, lifetime, docId, path, revision] {
        std::optional<LoadedTextFile> loaded;
        try {
            loaded = loadTextFile(path);
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, docId, path, revision, loaded = std::move(loaded)] {
            if (lifetime.expired() || !window_ || closingWindow_) {
                return;
            }
            auto* current = docManager_.findById(docId);
            const auto editor = editors_.find(docId);
            if (!current || current->filePath() != path || editor == editors_.end() ||
                savingDocuments_.contains(docId)) {
                return;
            }
            if (current->revision() != revision || !loaded) {
                showFileError("Could not reload the file. The open document was kept.", path);
                return;
            }
            if (const char* warning = loaded->warning()) {
                showFileError(warning, path, GTK_MESSAGE_WARNING);
            }
            current->setEncoding(loaded->encoding.name);
            editor->second->adapter().setText(loaded->content);
            editor->second->setSavePoint();
            watchDocument(*current, loaded->version);
            updateWindowTitle();
            updateStatusBar();
        });
    });
}

bool MainWindow::closeTab(int pageIndex) {
    if (!tabBar_.documentAt(pageIndex) || closingWindow_) return false;
    requestCloseTab(pageIndex, [](bool) {});
    return true;
}

void MainWindow::requestCloseTab(int pageIndex, std::function<void(bool)> onComplete) {
    Document* doc = tabBar_.documentAt(pageIndex);
    if (!doc || closingWindow_) {
        onComplete(false);
        return;
    }
    const std::string docId = doc->id();
    if (savingDocuments_.contains(docId) || !closingTabs_.insert(docId).second) {
        onComplete(false);
        return;
    }
    promptToSaveIfModified(doc, [this, docId, onComplete = std::move(onComplete)](bool approved) {
        auto finish = [this, docId, onComplete](bool closed) {
            closingTabs_.erase(docId);
            onComplete(closed);
            if (!closed && closingWindow_) {
                cancelWindowClose();
            } else {
                prepareToCloseWindow();
            }
        };
        if (approved) {
            archiveClosedTab(docId, std::move(finish));
        } else {
            finish(false);
        }
    });
}

void MainWindow::archiveClosedTab(const std::string& docId, std::function<void(bool)> onComplete) {
    const auto* doc = docManager_.findById(docId);
    const auto editor = editors_.find(docId);
    if (!doc || !doc->isUnnamed() || editor == editors_.end() || editor->second->adapter().getLength() == 0) {
        onComplete(removeClosedTab(docId));
        return;
    }

    auto& adapter = editor->second->adapter();
    const auto revision = doc->revision();
    ClosedTabEntry entry;
    entry.id = docId;
    entry.title = doc->title();
    entry.content = adapter.getText();
    entry.cursorPosition = adapter.getCurrentPos();
    entry.scrollLine = adapter.getFirstVisibleLine();
    adapter.send(SCI_SETREADONLY, 1);
    const auto history = recentlyClosed_;
    const auto path = historyPath_;
    const std::weak_ptr<int> lifetime = searchLifetime_;
    persistenceWriter_.submit([this, lifetime, history, path, revision, entry = std::move(entry),
                               onComplete = std::move(onComplete)]() mutable {
        bool saved = false;
        const auto id = entry.id;
        const auto title = entry.title;
        try {
            saved = history->load(path) && history->history.archive(std::move(entry), path);
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, id, title, revision, saved, onComplete = std::move(onComplete)] {
            if (lifetime.expired() || !window_) {
                return;
            }
            const auto editor = editors_.find(id);
            if (editor != editors_.end()) {
                editor->second->adapter().send(SCI_SETREADONLY, 0);
            }
            const auto* current = docManager_.findById(id);
            if (!saved || (current && current->revision() != revision)) {
                showFileError("Could not archive the current tab. The tab is still open.", title);
                onComplete(false);
                return;
            }
            onComplete(removeClosedTab(id));
        });
    });
}

bool MainWindow::removeClosedTab(const std::string& docId) {
    auto* doc = docManager_.findById(docId);
    if (!doc) {
        return true;
    }
    const int pageIndex = tabBar_.indexOfDocument(doc);
    if (pageIndex < 0) {
        return false;
    }
    auto it = editors_.find(docId);
    if (it != editors_.end()) {
        if (doc->isUnnamed()) {
            removeDocumentCheckpoint(docId);
        } else if (!doc->filePath().empty()) {
            fileWatcher_.unwatch(doc->filePath());
        }
    }

    autosave_.markClean(docId);
    documentFileVersions_.erase(docId);
    if (searchCache_.documentId == docId) {
        cancelSearch();
    }
    if (highlightedDocumentId_ == docId) {
        clearSearchHighlights();
    }
    const auto title = doc->title();
    tabBar_.removeTab(pageIndex);
    editors_.erase(docId);
    docManager_.removeDocument(docId);
    updateTitleGroupIfSize(title, 1);

    if (tabBar_.count() == 0) {
        newTab();
    } else {
        updateWindowTitle();
    }
    return true;
}

bool MainWindow::closeActiveTab() {
    return closeTab(tabBar_.activeIndex());
}

void MainWindow::nextTab() {
    const int total = tabBar_.count();
    if (total > 1) {
        const int next = (tabBar_.activeIndex() + 1) % total;
        tabBar_.setActiveIndex(next);
    }
}

void MainWindow::prevTab() {
    const int total = tabBar_.count();
    if (total > 1) {
        const int prev = (tabBar_.activeIndex() - 1 + total) % total;
        tabBar_.setActiveIndex(prev);
    }
}

void MainWindow::switchToTab(int index) {
    if (index >= 0 && index < tabBar_.count()) {
        tabBar_.setActiveIndex(index);
    }
}

void MainWindow::closeOtherTabs(int keepIndex) {
    const auto* keep = tabBar_.documentAt(keepIndex);
    if (!keep) {
        return;
    }
    auto toClose = std::make_shared<std::deque<std::string>>();
    for (int i = tabBar_.count() - 1; i >= 0; --i) {
        if (const auto* tab = tabBar_.documentAt(i); tab && tab != keep) {
            toClose->push_back(tab->id());
        }
    }
    closeTabsInOrder(std::move(toClose), keep->id());
}

void MainWindow::closeAllTabs() {
    auto toClose = std::make_shared<std::deque<std::string>>();
    for (int i = 0; i < tabBar_.count(); ++i) {
        if (const auto* doc = tabBar_.documentAt(i)) {
            toClose->push_back(doc->id());
        }
    }
    closeTabsInOrder(std::move(toClose));
}

void MainWindow::closeTabsInOrder(std::shared_ptr<std::deque<std::string>> ids, std::string keepId) {
    if (closingWindow_ || (!keepId.empty() && !docManager_.findById(keepId))) {
        return;
    }
    while (!ids->empty()) {
        const int index = tabBar_.indexOfDocument(docManager_.findById(ids->front()));
        ids->pop_front();
        if (index >= 0) {
            requestCloseTab(index, [this, ids = std::move(ids), keepId = std::move(keepId)](bool closed) {
                if (closed) {
                    dispatcher_.post([this, ids, keepId] {
                        if (window_) closeTabsInOrder(ids, keepId);
                    });
                }
            });
            return;
        }
    }
}

bool MainWindow::reopenClosedTab() {
    if (closingWindow_ || restoringSession_ || reopeningClosedTab_) {
        return false;
    }
    reopeningClosedTab_ = true;
    const auto history = recentlyClosed_;
    const auto path = historyPath_;
    const std::weak_ptr<int> lifetime = searchLifetime_;
    persistenceWriter_.submit([this, lifetime, history, path] {
        std::optional<ClosedTabEntry> entry;
        bool error = false;
        try {
            if (!history->load(path)) {
                error = true;
            } else if (!history->history.empty()) {
                entry = history->history.latest();
                error = !entry;
            }
        } catch (const std::exception&) {
            error = true;
        }
        dispatcher_.post([this, lifetime, history, path, entry = std::move(entry), error] {
            if (lifetime.expired() || !window_) {
                return;
            }
            if (!entry || closingWindow_) {
                reopeningClosedTab_ = false;
                if (error) showFileError("Could not read closed-tab history.", path.string());
                prepareToCloseWindow();
                return;
            }
            if (auto* existing = docManager_.findById(entry->id)) {
                switchToTab(tabBar_.indexOfDocument(existing));
            } else {
                auto doc = std::make_unique<Document>(entry->id, entry->title, entry->filePath);
                auto* created = openDocument(std::move(doc), entry->content);
                if (!created) {
                    reopeningClosedTab_ = false;
                    prepareToCloseWindow();
                    return;
                }
                auto& adapter = editors_.at(created->id())->adapter();
                adapter.setCurrentPos(entry->cursorPosition);
                adapter.setFirstVisibleLine(entry->scrollLine);
            }
            saveCurrentSession([this, lifetime, history, path, id = entry->id](bool saved) {
                if (!saved) {
                    reopeningClosedTab_ = false;
                    prepareToCloseWindow();
                    return;
                }
                persistenceWriter_.submit([this, lifetime, history, path, id] {
                    bool removed = false;
                    try {
                        removed = history->history.remove(id, path);
                    } catch (const std::exception&) {
                    }
                    dispatcher_.post([this, lifetime, path, removed] {
                        if (!lifetime.expired() && window_) {
                            reopeningClosedTab_ = false;
                            if (!removed) {
                                showFileError("Could not update closed-tab history. The archived copy was kept.", path.string());
                            }
                            prepareToCloseWindow();
                        }
                    });
                });
            });
        });
    });
    return true;
}

void MainWindow::updateTabTitle(const Document& doc) {
    const int index = tabBar_.indexOfDocument(&doc);
    if (index >= 0) {
        tabBar_.updateTabTitle(index, docManager_.displayName(&doc), doc.filePath());
    }
}

void MainWindow::updateTitleGroupIfSize(std::string_view title, size_t size) {
    const auto& group = docManager_.documentsWithTitle(title);
    if (group.size() == size) {
        for (const auto* doc : group) {
            updateTabTitle(*doc);
        }
    }
}

void MainWindow::setDocumentPath(Document& doc, const std::string& path) {
    if (doc.filePath() == path) {
        return;
    }
    const auto oldTitle = doc.title();
    docManager_.setDocumentPath(doc, path);
    if (doc.title() != oldTitle) {
        updateTitleGroupIfSize(oldTitle, 1);
        updateTitleGroupIfSize(doc.title(), 2);
    }
    updateTabTitle(doc);
}

bool MainWindow::queueDocumentCheckpoint(const std::string& docId) {
    const Document* doc = docManager_.findById(docId);
    if (!doc || !doc->isUnnamed() || closingWindow_ || checkpointWrites_.contains(docId)) {
        return true;
    }
    if (pendingCheckpointIds_.insert(docId).second) {
        pendingCheckpoints_.push_back(docId);
        startNextCheckpoint();
    }
    return true;
}

void MainWindow::startNextCheckpoint() {
    if (!window_ || closingWindow_ || !checkpointWrites_.empty()) {
        return;
    }
    while (!pendingCheckpoints_.empty()) {
        auto docId = std::move(pendingCheckpoints_.front());
        pendingCheckpoints_.pop_front();
        pendingCheckpointIds_.erase(docId);
        const auto* doc = docManager_.findById(docId);
        const auto editor = editors_.find(docId);
        if (!doc || !doc->isUnnamed() || editor == editors_.end()) {
            continue;
        }
        const auto stored = checkpointedRevisions_.find(docId);
        if (stored != checkpointedRevisions_.end() && stored->second == doc->revision()) {
            continue;
        }
        auto text = editor->second->adapter().getText();
        checkpointWrites_.insert(docId);
        const auto revision = doc->revision();
        const auto storage = docStore_.storageDir();
        const std::weak_ptr<int> lifetime = searchLifetime_;
        persistenceWriter_.submit([this, lifetime, storage, docId, revision, text = std::move(text)] {
            bool saved = false;
            try {
                saved = DocumentStore(storage).saveDocumentContent(docId, text);
            } catch (const std::exception&) {
            }
            dispatcher_.post([this, lifetime, docId, revision, saved] {
                if (lifetime.expired() || !window_) {
                    return;
                }
                checkpointWrites_.erase(docId);
                const auto* current = docManager_.findById(docId);
                if (current && current->isUnnamed()) {
                    if (saved && current->revision() == revision) {
                        checkpointedRevisions_[docId] = revision;
                        autosave_.markClean(docId);
                    } else if (!closingWindow_) {
                        if (saved) {
                            autosave_.markDirty(docId);
                        } else {
                            autosave_.retryLater(docId);
                        }
                    }
                }
                continueWindowClose();
                startNextCheckpoint();
            });
        });
        return;
    }
}

void MainWindow::removeDocumentCheckpoint(const std::string& docId) {
    checkpointedRevisions_.erase(docId);
    autosave_.markClean(docId);
    persistenceWriter_.submit([storage = docStore_.storageDir(), docId] {
        DocumentStore(storage).deleteDocumentContent(docId);
    });
}

void MainWindow::saveCurrentSession(std::function<void(bool)> onComplete) {
    auto session = std::make_shared<SessionSave>();
    session->onComplete = std::move(onComplete);
    session->state.activeTabIndex = tabBar_.activeIndex();

    const int count = tabBar_.count();
    for (int i = 0; i < count; ++i) {
        Document* doc = tabBar_.documentAt(i);
        if (!doc) {
            continue;
        }

        SessionTab tab;
        tab.id = doc->id();
        tab.title = doc->title();
        tab.filePath = doc->filePath();
        tab.isModified = doc->isUnnamed() && doc->isModified();
        tab.language = doc->language();

        auto it = editors_.find(doc->id());
        if (it != editors_.end()) {
            tab.cursorPosition = it->second->adapter().getCurrentPos();
            tab.scrollLine = it->second->adapter().getFirstVisibleLine();
        }
        if (doc->isUnnamed()) {
            session->unnamedDocuments.push_back(doc->id());
        }
        session->state.tabs.push_back(std::move(tab));
    }

    for (const auto& tab : unrestoredTabs_) {
        if (!docManager_.findById(tab.id) &&
            (tab.filePath.empty() || !docManager_.findByPath(tab.filePath))) {
            session->state.tabs.push_back(tab);
        }
    }

    saveNextSessionDraft(session);
}

void MainWindow::saveNextSessionDraft(const std::shared_ptr<SessionSave>& session) {
    while (!session->unnamedDocuments.empty()) {
        auto id = std::move(session->unnamedDocuments.front());
        session->unnamedDocuments.pop_front();
        const auto* doc = docManager_.findById(id);
        const auto editor = editors_.find(id);
        if (!doc || !doc->isUnnamed() || editor == editors_.end()) {
            session->onComplete(false);
            return;
        }
        const auto revision = doc->revision();
        const auto saved = checkpointedRevisions_.find(id);
        if (saved != checkpointedRevisions_.end() && saved->second == revision) {
            continue;
        }
        const auto storage = docStore_.storageDir();
        const std::weak_ptr<int> lifetime = searchLifetime_;
        persistenceWriter_.submit([this, lifetime, session, storage, id = std::move(id), title = doc->title(),
                                   revision, text = editor->second->adapter().getText()] {
            bool written = false;
            try {
                written = DocumentStore(storage).saveDocumentContent(id, text);
            } catch (const std::exception&) {
            }
            dispatcher_.post([this, lifetime, session, id, title, revision, written] {
                if (lifetime.expired() || !window_) {
                    return;
                }
                const auto* current = docManager_.findById(id);
                if (!written || !current || !current->isUnnamed()) {
                    if (!written) showFileError("Could not save the tab for recovery. The window is still open.", title);
                    session->onComplete(false);
                    return;
                }
                if (current->revision() == revision) {
                    checkpointedRevisions_[id] = revision;
                    autosave_.markClean(id);
                }
                saveNextSessionDraft(session);
            });
        });
        return;
    }

    const auto path = sessionPath_;
    const std::weak_ptr<int> lifetime = searchLifetime_;
    persistenceWriter_.submit([this, lifetime, path, session] {
        bool sessionSaved = false;
        try {
            sessionSaved = SessionManager::saveSession(session->state, path);
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, sessionSaved, session] {
            if (lifetime.expired() || !window_) {
                return;
            }
            if (!sessionSaved) {
                showFileError("Could not save the session. The window is still open.", sessionPath_.string());
            }
            session->onComplete(sessionSaved);
        });
    });
}

void MainWindow::prepareToCloseWindow() {
    if (!waitingForDocumentSaves_ || !savingDocuments_.empty() || !closingTabs_.empty() ||
        restoringSession_ || reopeningClosedTab_) {
        return;
    }
    waitingForDocumentSaves_ = false;
    auto modifiedIds = std::make_shared<std::deque<std::string>>();
    for (int i = 0; i < tabBar_.count(); ++i) {
        const Document* doc = tabBar_.documentAt(i);
        if (doc && !doc->isUnnamed() && doc->isModified()) {
            modifiedIds->push_back(doc->id());
        }
    }
    promptToCloseWindowDocuments(std::move(modifiedIds));
}

void MainWindow::promptToCloseWindowDocuments(std::shared_ptr<std::deque<std::string>> ids) {
    if (ids->empty()) {
        waitingToSaveSession_ = true;
        continueWindowClose();
        return;
    }
    auto* doc = docManager_.findById(ids->front());
    ids->pop_front();
    promptToSaveIfModified(doc, [this, ids = std::move(ids)](bool accepted) {
        if (accepted) {
            promptToCloseWindowDocuments(ids);
        } else {
            cancelWindowClose();
        }
    });
}

void MainWindow::continueWindowClose() {
    if (!waitingToSaveSession_ || !checkpointWrites_.empty()) {
        return;
    }
    waitingToSaveSession_ = false;
    saveCurrentSession([this](bool saved) {
        if (!saved) {
            cancelWindowClose();
            return;
        }
        flushSettings([this](bool settingsSaved) {
            if (!settingsSaved) {
                cancelWindowClose();
                showFileError("Could not save settings. The window is still open.", settingsPath_.string());
                return;
            }
            gtk_widget_destroy(window_);
        });
    });
}

void MainWindow::cancelWindowClose() {
    closingWindow_ = false;
    waitingForDocumentSaves_ = false;
    waitingToSaveSession_ = false;
    gtk_widget_set_sensitive(window_, TRUE);
    for (const auto& path : std::exchange(deferredWatchChecks_, {})) {
        if (const auto* doc = docManager_.findByPath(path)) {
            const auto version = documentFileVersions_.find(doc->id());
            if (version != documentFileVersions_.end()) {
                watchDocument(*doc, version->second);
            }
        }
    }
    for (const auto& doc : docManager_.documents()) {
        const auto saved = checkpointedRevisions_.find(doc->id());
        if (doc->isUnnamed() && (saved == checkpointedRevisions_.end() || saved->second != doc->revision())) {
            autosave_.markDirty(doc->id());
        }
    }
    startNextOpen();
    startNextCheckpoint();
}

void MainWindow::showFileError(const char* message, const std::string& details, GtkMessageType type) {
    GtkWidget* dialog = gtk_message_dialog_new(GTK_WINDOW(window_), GTK_DIALOG_DESTROY_WITH_PARENT,
                                              type, GTK_BUTTONS_CLOSE, "%s", message);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", details.c_str());
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

void MainWindow::noteRecentFile(const std::string& path) {
    if (settings_.addRecentFile(path)) {
        menuBar_->updateRecentFiles(settings_.recentFiles());
        scheduleSettingsSave();
    }
}

void MainWindow::scheduleSettingsSave() {
    settingsDirty_ = true;
    ++settingsRevision_;
    if (settingsTimeoutId_ == 0) {
        settingsTimeoutId_ = g_timeout_add(500, +[](gpointer data) -> gboolean {
            auto* self = static_cast<MainWindow*>(data);
            self->settingsTimeoutId_ = 0;
            self->flushSettings();
            return G_SOURCE_REMOVE;
        }, this);
    }
}

void MainWindow::flushSettings(std::function<void(bool)> onComplete) {
    if (settingsTimeoutId_ != 0) {
        g_source_remove(settingsTimeoutId_);
        settingsTimeoutId_ = 0;
    }
    if (!settingsDirty_) {
        if (onComplete) {
            onComplete(true);
        }
        return;
    }
    const auto path = settingsPath_;
    const auto revision = settingsRevision_;
    const std::weak_ptr<int> lifetime = searchLifetime_;
    persistenceWriter_.submit([this, lifetime, path, revision, settings = settings_,
                               onComplete = std::move(onComplete)]() mutable {
        bool saved = false;
        try {
            saved = settings.saveToFile(path);
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, revision, saved, onComplete = std::move(onComplete)] {
            if (lifetime.expired() || !window_) {
                return;
            }
            if (saved && revision == settingsRevision_) {
                settingsDirty_ = false;
            }
            if (onComplete) {
                onComplete(saved);
            }
        });
    });
}

void MainWindow::restoreSession() {
    restoringSession_ = true;
    const auto path = sessionPath_;
    const auto historyPath = historyPath_;
    const auto storage = docStore_.storageDir();
    const std::weak_ptr<int> lifetime = searchLifetime_;
    fileReader_.submit([this, lifetime, path, historyPath, storage] {
        auto restore = std::make_shared<SessionRestore>();
        auto state = SessionManager::loadSession(path);
        std::unordered_set<std::string> knownDocuments;
        for (const auto& tab : state.tabs) {
            knownDocuments.insert(tab.id);
        }
        auto recoveryIds = DocumentStore(storage).recoveryIds();
        std::erase_if(recoveryIds, [&](const std::string& id) { return knownDocuments.contains(id); });
        if (!recoveryIds.empty()) {
            RecentlyClosed history;
            if (history.loadFromFile(historyPath)) {
                for (const auto& entry : history.entries()) {
                    knownDocuments.insert(entry.id);
                }
            }
            for (const auto& id : recoveryIds) {
                if (!knownDocuments.contains(id)) {
                    SessionTab recovered;
                    recovered.id = id;
                    recovered.title = "Recovered " + id.substr(0, 8);
                    recovered.isModified = true;
                    state.tabs.push_back(std::move(recovered));
                }
            }
        }
        for (size_t i = 0; i < state.tabs.size(); ++i) {
            if (i == static_cast<size_t>(state.activeTabIndex)) {
                restore->tabs.emplace_front(i, state.tabs[i]);
            } else {
                restore->tabs.emplace_back(i, state.tabs[i]);
            }
        }
        dispatcher_.post([this, lifetime, restore = std::move(restore)] {
            if (!lifetime.expired() && window_) {
                restoreNextTab(restore);
            }
        });
    });
}

void MainWindow::whenSessionRestored(std::function<void()> callback) {
    if (restoringSession_) {
        restoreCallbacks_.push_back(std::move(callback));
    } else {
        callback();
    }
}

void MainWindow::restoreNextTab(const std::shared_ptr<SessionRestore>& restore) {
    if (restore->tabs.empty()) {
        if (tabBar_.count() == 0) {
            newTab();
        }
        if (!restore->failedTabs.empty()) {
            showFileError("Some tabs could not be restored. Their session entries were kept.", restore->failedTabs);
        }
        if (!restore->encodingWarnings.empty()) {
            showFileError("Some restored files have encoding warnings.", restore->encodingWarnings, GTK_MESSAGE_WARNING);
        }
        restoringSession_ = false;
        auto callbacks = std::exchange(restoreCallbacks_, {});
        for (const auto& callback : callbacks) {
            callback();
        }
        prepareToCloseWindow();
        startNextOpen();
        return;
    }

    auto [position, tab] = std::move(restore->tabs.front());
    restore->tabs.pop_front();
    const auto storage = docStore_.storageDir();
    const std::weak_ptr<int> lifetime = searchLifetime_;
    fileReader_.submit([this, lifetime, restore, storage, position, tab = std::move(tab)]() mutable {
        std::optional<LoadedTextFile> loaded;
        try {
            if (tab.filePath.empty()) {
                auto bytes = DocumentStore(storage).loadDocumentContent(tab.id);
                if (bytes) {
                    loaded = LoadedTextFile{std::move(*bytes), {}, {}, false};
                }
            } else {
                loaded = loadTextFile(tab.filePath);
            }
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, lifetime, restore, position, tab = std::move(tab), loaded = std::move(loaded)] {
            if (lifetime.expired() || !window_) {
                return;
            }
            Document* restored = nullptr;
            if (loaded) {
                if (const char* warning = loaded->warning()) {
                    restore->encodingWarnings += tab.filePath + "\n" + warning + "\n";
                }
                auto doc = std::make_unique<Document>(tab.id, tab.title, tab.filePath);
                doc->setLanguage(tab.language);
                doc->setEncoding(loaded->encoding.name);
                const auto& order = restore->installedPositions;
                const int index = static_cast<int>(std::lower_bound(order.begin(), order.end(), position) - order.begin());
                const auto version = tab.filePath.empty() ? std::optional<FileVersion>{} : loaded->version;
                restored = openDocument(std::move(doc), loaded->content, version, false, index);
                if (restored) {
                    restore->installedPositions.insert(restore->installedPositions.begin() + index, position);
                    if (restored->isUnnamed()) {
                        checkpointedRevisions_[tab.id] = restored->revision();
                    }
                    auto& adapter = editors_.at(tab.id)->adapter();
                    adapter.setCurrentPos(tab.cursorPosition);
                    adapter.setFirstVisibleLine(tab.scrollLine);
                    updateStatusBar();
                }
            }
            if (!restored) {
                restore->failedTabs += (tab.filePath.empty() ? tab.title : tab.filePath) + "\n";
                unrestoredTabs_.push_back(tab);
            }
            restoreNextTab(restore);
        });
    });
}

Editor* MainWindow::activeEditor() const {
    Document* doc = docManager_.activeDocument();
    if (!doc) {
        return nullptr;
    }
    auto it = editors_.find(doc->id());
    if (it != editors_.end()) {
        return it->second.get();
    }
    return nullptr;
}

std::pair<int, size_t> MainWindow::documentStats() const {
    size_t bytes = 0;
    for (const auto& [id, editor] : editors_) {
        bytes += editor->adapter().getLength();
    }
    return {tabBar_.count(), bytes};
}

Document* MainWindow::activeDocument() const {
    return docManager_.activeDocument();
}

void MainWindow::updateWindowTitle() {
    Document* doc = activeDocument();
    if (!doc) {
        gtk_window_set_title(GTK_WINDOW(window_), "NotepadX");
        return;
    }
    std::string title = docManager_.displayName(doc) + " - NotepadX";
    gtk_window_set_title(GTK_WINDOW(window_), title.c_str());
}

void MainWindow::setupShortcuts() {
    g_signal_connect(window_, "key-press-event", G_CALLBACK(onKeyPress), this);
}

void MainWindow::setupDragAndDrop() {
    gtk_drag_dest_set(window_, GTK_DEST_DEFAULT_ALL, nullptr, 0, GDK_ACTION_COPY);
    gtk_drag_dest_add_uri_targets(window_);
    g_signal_connect(window_, "drag-data-received", G_CALLBACK(onDragDataReceived), this);
}

void MainWindow::setupAppIcon() {
    gtk_window_set_icon_name(GTK_WINDOW(window_), "notepadx");
    gtk_window_set_default_icon_name("notepadx");

    // Add local search paths to GTK's icon theme
    GtkIconTheme* theme = gtk_icon_theme_get_default();
    if (theme) {
        gtk_icon_theme_append_search_path(theme, "data/icons");
        gtk_icon_theme_append_search_path(theme, "../data/icons");
        if (const char* appdir = getenv("APPDIR")) {
            std::string appIcons = std::string(appdir) + "/usr/share/icons";
            gtk_icon_theme_append_search_path(theme, appIcons.c_str());
        }
    }

    // On Wayland, compositors match icons via desktop entry app_id and ignore _NET_WM_ICON.
    // Skip synchronous rasterization to avoid blocking startup presentation.
    GdkDisplay* display = gdk_display_get_default();
    const bool isWayland = display && (g_strcmp0(G_OBJECT_TYPE_NAME(display), "GdkWaylandDisplay") == 0);
    if (isWayland) {
        return;
    }

    // Locate the SVG icon file across local dev, AppImage, or system install paths
    std::string iconPath;
    const std::vector<std::string> candidates = {
        "data/icons/hicolor/scalable/apps/notepadx.svg",
        "../data/icons/hicolor/scalable/apps/notepadx.svg",
        "/usr/share/icons/hicolor/scalable/apps/notepadx.svg"
    };
    for (const auto& c : candidates) {
        if (std::filesystem::exists(c)) {
            iconPath = c;
            break;
        }
    }
    if (iconPath.empty()) {
        if (const char* appdir = getenv("APPDIR")) {
            std::string p = std::string(appdir) + "/usr/share/icons/hicolor/scalable/apps/notepadx.svg";
            if (std::filesystem::exists(p)) {
                iconPath = p;
            }
        }
    }

    if (!iconPath.empty()) {
        // Multi-resolution pixbuf list deferred to idle for X11 / XWayland
        struct IconIdleData {
            MainWindow* owner;
            GWeakRef window;
            std::string path;
        };
        auto* data = new IconIdleData{this, {}, std::move(iconPath)};
        g_weak_ref_init(&data->window, G_OBJECT(window_));
        iconIdleId_ = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer p) -> gboolean {
            auto* d = static_cast<IconIdleData*>(p);
            d->owner->iconIdleId_ = 0;
            auto* window = static_cast<GObject*>(g_weak_ref_get(&d->window));
            if (!window) {
                return G_SOURCE_REMOVE;
            }
            GList* iconList = nullptr;
            for (int sz : {16, 24, 32, 48, 64, 128, 256}) {
                GError* err = nullptr;
                GdkPixbuf* pix = gdk_pixbuf_new_from_file_at_scale(d->path.c_str(), sz, sz, TRUE, &err);
                if (pix) {
                    iconList = g_list_append(iconList, pix);
                } else {
                    g_clear_error(&err);
                }
            }
            if (iconList) {
                gtk_window_set_default_icon_list(iconList);
                if (!gtk_widget_in_destruction(GTK_WIDGET(window))) {
                    gtk_window_set_icon_list(GTK_WINDOW(window), iconList);
                }
                g_list_free_full(iconList, g_object_unref);
            }
            g_object_unref(window);
            return G_SOURCE_REMOVE;
        }, data, +[](gpointer p) {
            auto* d = static_cast<IconIdleData*>(p);
            g_weak_ref_clear(&d->window);
            delete d;
        });
    }
}

void MainWindow::onDragDataReceived([[maybe_unused]] GtkWidget* widget,
                                   GdkDragContext* context,
                                   [[maybe_unused]] gint x,
                                   [[maybe_unused]] gint y,
                                   GtkSelectionData* data,
                                   [[maybe_unused]] guint info,
                                   guint time,
                                   gpointer userData) {
    auto* self = static_cast<MainWindow*>(userData);
    if (!self || !data) {
        gtk_drag_finish(context, FALSE, FALSE, time);
        return;
    }

    gchar** uris = gtk_selection_data_get_uris(data);
    bool anyOpened = false;
    if (uris) {
        for (gchar** u = uris; *u; ++u) {
            gchar* filename = g_filename_from_uri(*u, nullptr, nullptr);
            if (filename) {
                self->openFile(filename);
                anyOpened = true;
                g_free(filename);
            }
        }
        g_strfreev(uris);
    }
    gtk_drag_finish(context, anyOpened ? TRUE : FALSE, FALSE, time);
}

gboolean MainWindow::onKeyPress([[maybe_unused]] GtkWidget* widget, GdkEventKey* event, gpointer userData) {
    auto* self = static_cast<MainWindow*>(userData);
    if (!self || !event) {
        return FALSE;
    }

    const guint state = event->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK);

    // Ctrl+N -> New Tab
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_n || event->keyval == GDK_KEY_N)) {
        self->newTab();
        return TRUE;
    }

    // Ctrl+O -> Open File
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_o || event->keyval == GDK_KEY_O)) {
        self->openFileDialog();
        return TRUE;
    }

    // Ctrl+Shift+S -> Save As
    if ((state == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) &&
        (event->keyval == GDK_KEY_s || event->keyval == GDK_KEY_S)) {
        self->saveActiveDocumentAs();
        return TRUE;
    }

    // Ctrl+S -> Save
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_s || event->keyval == GDK_KEY_S)) {
        self->saveActiveDocument();
        return TRUE;
    }

    // Ctrl+W -> Close Tab
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_w || event->keyval == GDK_KEY_W)) {
        self->closeActiveTab();
        return TRUE;
    }

    // Ctrl+Tab -> Next Tab
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_Tab || event->keyval == GDK_KEY_ISO_Left_Tab)) {
        self->nextTab();
        return TRUE;
    }

    // Ctrl+Shift+Tab -> Prev Tab
    if ((state == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) &&
        (event->keyval == GDK_KEY_Tab || event->keyval == GDK_KEY_ISO_Left_Tab)) {
        self->prevTab();
        return TRUE;
    }

    // Ctrl+Shift+T -> Reopen last closed tab
    if ((state == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) &&
        (event->keyval == GDK_KEY_t || event->keyval == GDK_KEY_T)) {
        self->reopenClosedTab();
        return TRUE;
    }

    // Alt+1 through Alt+9 -> Switch to Tab 1-9
    if (state == GDK_MOD1_MASK) {
        if (event->keyval >= GDK_KEY_1 && event->keyval <= GDK_KEY_9) {
            const int targetIdx = static_cast<int>(event->keyval - GDK_KEY_1);
            self->switchToTab(targetIdx);
            return TRUE;
        }
    }

    // Ctrl+F -> Find
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_f || event->keyval == GDK_KEY_F)) {
        self->showFindBar(false);
        return TRUE;
    }

    // Ctrl+H -> Replace
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_h || event->keyval == GDK_KEY_H)) {
        self->showFindBar(true);
        return TRUE;
    }

    // Ctrl+G -> Go to Line
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_g || event->keyval == GDK_KEY_G)) {
        self->goToLineDialog();
        return TRUE;
    }

    // Ctrl+D -> Duplicate Line
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_d || event->keyval == GDK_KEY_D)) {
        self->duplicateLine();
        return TRUE;
    }

    // Ctrl+L -> Delete Line
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_l || event->keyval == GDK_KEY_L)) {
        self->deleteLine();
        return TRUE;
    }

    // Alt+Up -> Move Line Up
    if ((state == GDK_MOD1_MASK) && (event->keyval == GDK_KEY_Up)) {
        self->moveLineUp();
        return TRUE;
    }

    // Alt+Down -> Move Line Down
    if ((state == GDK_MOD1_MASK) && (event->keyval == GDK_KEY_Down)) {
        self->moveLineDown();
        return TRUE;
    }

    // Alt+Z -> Toggle Word Wrap
    if ((state == GDK_MOD1_MASK) && (event->keyval == GDK_KEY_z || event->keyval == GDK_KEY_Z)) {
        self->toggleWordWrap();
        return TRUE;
    }

    // Ctrl++ / Ctrl+= -> Zoom In
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_plus || event->keyval == GDK_KEY_equal || event->keyval == GDK_KEY_KP_Add)) {
        self->zoomIn();
        return TRUE;
    }

    // Ctrl+- -> Zoom Out
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_minus || event->keyval == GDK_KEY_KP_Subtract)) {
        self->zoomOut();
        return TRUE;
    }

    // Ctrl+0 -> Reset Zoom
    if ((state == GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_0 || event->keyval == GDK_KEY_KP_0)) {
        self->resetZoom();
        return TRUE;
    }

    // F3 -> Find Next
    if (event->keyval == GDK_KEY_F3) {
        const bool backward = (state & GDK_SHIFT_MASK) != 0;
        self->findNextOrPrev(self->searchBar_.currentOptions(), backward);
        return TRUE;
    }

    // Ctrl+Shift+F2 -> Clear All Bookmarks
    if ((state == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) && event->keyval == GDK_KEY_F2) {
        self->clearAllBookmarks();
        return TRUE;
    }

    // Ctrl+F2 -> Toggle Bookmark
    if ((state == GDK_CONTROL_MASK) && event->keyval == GDK_KEY_F2) {
        self->toggleBookmark();
        return TRUE;
    }

    // Shift+F2 -> Previous Bookmark
    if ((state == GDK_SHIFT_MASK) && event->keyval == GDK_KEY_F2) {
        self->prevBookmark();
        return TRUE;
    }

    // F2 -> Next Bookmark
    if (state == 0 && event->keyval == GDK_KEY_F2) {
        self->nextBookmark();
        return TRUE;
    }

    // Esc -> Hide Find Bar
    if (event->keyval == GDK_KEY_Escape && self->searchBar_.isVisible()) {
        self->hideFindBar();
        return TRUE;
    }

    return FALSE;
}

void MainWindow::setupSearch() {
    searchBar_.setFindCallback([this](const SearchOptions& opt, bool backward) {
        findNextOrPrev(opt, backward);
    });

    searchBar_.setQueryChangedCallback([this](const SearchOptions& opt) {
        highlightMatches(opt);
    });

    searchBar_.setReplaceCallback([this](const SearchOptions& opt) {
        replaceCurrent(opt);
    });

    searchBar_.setReplaceAllCallback([this](const SearchOptions& opt) {
        replaceAllMatches(opt);
    });

    searchBar_.setCloseCallback([this]() {
        cancelSearch();
        if (searchRefreshId_ != 0) {
            g_source_remove(searchRefreshId_);
            searchRefreshId_ = 0;
        }
        clearSearchHighlights();
        if (auto* ed = activeEditor()) {
            gtk_widget_grab_focus(ed->widget());
        }
    });
}

void MainWindow::showFindBar(bool replaceMode) {
    searchBar_.show(replaceMode);
}

void MainWindow::hideFindBar() {
    searchBar_.hide();
}

void MainWindow::clearSearchHighlights() {
    if (searchHighlightId_ != 0) {
        g_source_remove(searchHighlightId_);
        searchHighlightId_ = 0;
    }
    if (!highlightedDocumentId_.empty()) {
        const auto editor = editors_.find(highlightedDocumentId_);
        if (editor != editors_.end() && editor->second->widget()) {
            auto& adapter = editor->second->adapter();
            adapter.send(SCI_SETINDICATORCURRENT, 8);
            adapter.send(SCI_INDICATORCLEARRANGE, 0, adapter.getLength());
        }
        highlightedDocumentId_.clear();
    }
}

void MainWindow::highlightMatches(const SearchOptions& opt) {
    if (searchBar_.isVisible()) {
        startSearch(opt, SearchAction::Highlight);
    }
}

void MainWindow::findNextOrPrev(const SearchOptions& opt, bool backward) {
    startSearch(opt, backward ? SearchAction::Previous : SearchAction::Next);
}

void MainWindow::replaceCurrent(const SearchOptions& opt) {
    startSearch(opt, SearchAction::ReplaceCurrent);
}

void MainWindow::replaceAllMatches(const SearchOptions& opt) {
    startSearch(opt, SearchAction::ReplaceAll);
}

void MainWindow::cancelSearch() {
    if (searchRunning_) {
        searchWorker_.cancel();
        searchRunning_ = false;
    }
    ++searchGeneration_;
    searchCache_ = {};
}

void MainWindow::scheduleSearchRefresh() {
    if (searchRefreshId_ != 0) {
        if (auto* source = g_main_context_find_source_by_id(nullptr, searchRefreshId_)) {
            g_source_set_ready_time(source, g_get_monotonic_time() + 120 * G_TIME_SPAN_MILLISECOND);
            return;
        }
    }
    searchRefreshId_ = g_timeout_add(120, +[](gpointer data) -> gboolean {
        auto* self = static_cast<MainWindow*>(data);
        self->searchRefreshId_ = 0;
        if (self->searchBar_.isVisible()) {
            self->highlightMatches(self->searchBar_.currentOptions());
        }
        return G_SOURCE_REMOVE;
    }, this);
}

void MainWindow::startSearch(const SearchOptions& options, SearchAction action) {
    const auto* doc = activeDocument();
    auto* editor = activeEditor();
    if (searchRefreshId_ != 0) {
        g_source_remove(searchRefreshId_);
        searchRefreshId_ = 0;
    }
    if (!doc || !editor || options.query.empty()) {
        cancelSearch();
        clearSearchHighlights();
        searchBar_.setStatusText("");
        return;
    }

    const bool sameRevision = searchCache_.text && searchCache_.documentId == doc->id() &&
                              searchCache_.revision == doc->revision();
    if (!sameRevision || !options.samePattern(searchCache_.options)) {
        auto text = sameRevision ? searchCache_.text : std::make_shared<const std::string>(editor->adapter().getText());
        cancelSearch();
        clearSearchHighlights();
        searchCache_.documentId = doc->id();
        searchCache_.revision = doc->revision();
        searchCache_.options = options;
        searchCache_.text = std::move(text);
    }

    MatchSpan selection{
        static_cast<size_t>(editor->adapter().send(SCI_GETSELECTIONSTART)),
        static_cast<size_t>(editor->adapter().send(SCI_GETSELECTIONEND))
    };
    if (action == SearchAction::ReplaceCurrent && selection.empty()) {
        const auto& results = searchCache_.results;
        const auto index = searchCache_.selectedMatch;
        if (!results || !index || results->matches[*index] != selection) {
            action = SearchAction::Next;
        }
    }
    const bool replacing = action == SearchAction::ReplaceCurrent || action == SearchAction::ReplaceAll;
    if (!replacing && searchCache_.results) {
        showSearchResults(action, options);
        return;
    }
    if (!replacing && searchRunning_) {
        const bool pendingReplace = pendingSearchAction_ == SearchAction::ReplaceCurrent ||
                                    pendingSearchAction_ == SearchAction::ReplaceAll;
        if (!pendingReplace && action != SearchAction::Highlight) {
            pendingSearchAction_ = action;
        }
        return;
    }

    pendingSearchAction_ = action;
    searchRunning_ = true;
    const auto generation = ++searchGeneration_;
    const auto text = searchCache_.text;
    const std::weak_ptr<int> lifetime = searchLifetime_;
    searchBar_.setStatusText("Searching…");
    searchWorker_.submit([this, generation, options, action, selection, replacing, text, lifetime](std::stop_token stop) {
        SearchMatches matches;
        ReplacementResult replacement;
        try {
            if (action == SearchAction::ReplaceCurrent) {
                replacement = searchEngine_.replaceSelection(*text, selection, options, stop);
            } else if (action == SearchAction::ReplaceAll) {
                replacement = searchEngine_.replaceAll(*text, options, stop);
            } else {
                matches = searchEngine_.findAll(*text, options, stop);
            }
        } catch (const std::bad_alloc&) {
            constexpr const char* message = "The search exceeded available memory.";
            matches.status = replacement.status = MatchStatus::Error;
            matches.error = replacement.error = message;
        }
        if (stop.stop_requested()) {
            return;
        }
        dispatcher_.post([this, generation, options, action, selection, replacing, lifetime,
                       matches = std::move(matches), replacement = std::move(replacement)]() mutable {
            if (lifetime.expired() || generation != searchGeneration_ || !activeEditor() || !activeEditor()->widget()) {
                return;
            }
            searchRunning_ = false;
            const auto currentOptions = searchBar_.currentOptions();
            if (!options.samePattern(currentOptions) || (replacing && options.replacement != currentOptions.replacement)) {
                searchBar_.setStatusText("");
                return;
            }
            if (replacing) {
                applySearchReplacement(std::move(replacement), action, selection, options);
            } else {
                searchCache_.results = std::move(matches);
                showSearchResults(pendingSearchAction_, currentOptions);
            }
        });
    });
}

void MainWindow::showSearchResults(SearchAction action, const SearchOptions& options) {
    const auto& results = *searchCache_.results;
    if (results.status == MatchStatus::Error) {
        searchBar_.setStatusText(results.error);
        return;
    }
    if (results.matches.empty()) {
        searchBar_.setStatusText("No matches found");
        return;
    }

    if (action == SearchAction::Highlight) {
        searchBar_.setStatusText(std::to_string(results.matches.size()) + " matches");
    } else if (auto* editor = activeEditor()) {
        const bool backwards = action == SearchAction::Previous;
        auto& adapter = editor->adapter();
        const MatchSpan selection{
            static_cast<size_t>(adapter.send(SCI_GETSELECTIONSTART)),
            static_cast<size_t>(adapter.send(SCI_GETSELECTIONEND))
        };
        auto selected = searchCache_.selectedMatch;
        if (selected && results.matches[*selected] != selection) {
            selected.reset();
        }
        const auto result = SearchEngine::navigate(results.matches, backwards ? selection.start : selection.end,
                                                   backwards, options.wrapAround, selected);
        if (result.found) {
            searchCache_.selectedMatch = result.matchIndex - 1;
            adapter.send(SCI_SETSEL, result.startPos, result.endPos);
            adapter.send(SCI_SCROLLCARET);
        }
        searchBar_.setStatusText(result.statusText);
    }
    queueSearchHighlights();
}

void MainWindow::applySearchReplacement(ReplacementResult result, SearchAction action, MatchSpan selection,
                                        const SearchOptions& options) {
    if (result.status == MatchStatus::Error) {
        searchBar_.setStatusText(result.error);
        return;
    }
    if (result.status != MatchStatus::Matched) {
        if (action == SearchAction::ReplaceCurrent && result.status == MatchStatus::NoMatch) {
            startSearch(options, SearchAction::Next);
        } else {
            searchBar_.setStatusText("No matches to replace");
        }
        return;
    }
    auto* editor = activeEditor();
    auto& adapter = editor->adapter();
    if (action == SearchAction::ReplaceCurrent &&
        (selection.start != static_cast<size_t>(adapter.send(SCI_GETSELECTIONSTART)) ||
         selection.end != static_cast<size_t>(adapter.send(SCI_GETSELECTIONEND)))) {
        searchBar_.setStatusText("Selection changed. Replacement cancelled.");
        return;
    }

    clearSearchHighlights();
    applyingSearchReplacement_ = true;
    if (action == SearchAction::ReplaceAll) {
        editor->replaceDocumentText(result.text);
    } else {
        adapter.send(SCI_SETTARGETSTART, selection.start);
        adapter.send(SCI_SETTARGETEND, selection.end);
        adapter.send(SCI_REPLACETARGET, result.text.size(), reinterpret_cast<sptr_t>(result.text.c_str()));
        adapter.send(SCI_SETSEL, selection.start, selection.start + result.text.size());
        if (selection.empty() && !result.text.empty()) {
            const auto afterInsertion = selection.start + result.text.size();
            adapter.setCurrentPos(adapter.send(SCI_POSITIONAFTER, afterInsertion));
        }
    }
    applyingSearchReplacement_ = false;
    if (action == SearchAction::ReplaceCurrent) {
        startSearch(options, SearchAction::Next);
    } else {
        searchBar_.setStatusText("Replaced " + std::to_string(result.count) + " occurrences");
    }
}

void MainWindow::queueSearchHighlights() {
    if (!searchBar_.isVisible() || highlightedDocumentId_ == searchCache_.documentId) {
        return;
    }
    clearSearchHighlights();
    highlightedDocumentId_ = searchCache_.documentId;
    highlightOffset_ = 0;
    searchHighlightId_ = g_idle_add(+[](gpointer data) -> gboolean {
        auto* self = static_cast<MainWindow*>(data);
        auto* editor = self->activeEditor();
        if (!editor || !self->searchCache_.results) {
            self->searchHighlightId_ = 0;
            return G_SOURCE_REMOVE;
        }
        const auto& matches = self->searchCache_.results->matches;
        const auto limit = std::min(matches.size(), size_t{10000});
        const auto end = std::min(limit, self->highlightOffset_ + 256);
        editor->adapter().send(SCI_SETINDICATORCURRENT, 8);
        for (; self->highlightOffset_ < end; ++self->highlightOffset_) {
            const auto& match = matches[self->highlightOffset_];
            if (!match.empty()) {
                editor->adapter().send(SCI_INDICATORFILLRANGE, match.start, match.length());
            }
        }
        if (self->highlightOffset_ == limit) {
            self->searchHighlightId_ = 0;
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }, this);
}

void MainWindow::setupMenuBar() {
    MenuBar::Callbacks cbs;
    cbs.onNewTab = [this]() { newTab(); };
    cbs.onOpenFile = [this]() { openFileDialog(); };
    cbs.onSaveFile = [this]() { saveActiveDocument(); };
    cbs.onSaveFileAs = [this]() { saveActiveDocumentAs(); };
    cbs.onOpenRecentFile = [this](const std::string& path) { openFile(path); };
    cbs.onClearRecentFiles = [this]() {
        if (settings_.recentFiles().empty()) {
            return;
        }
        settings_.clearRecentFiles();
        menuBar_->updateRecentFiles({});
        scheduleSettingsSave();
    };
    cbs.onCloseTab = [this]() { closeActiveTab(); };
    cbs.onReopenTab = [this]() { reopenClosedTab(); };
    cbs.onQuit = [this]() { gtk_window_close(GTK_WINDOW(window_)); };

    cbs.onUndo = [this]() { undo(); };
    cbs.onRedo = [this]() { redo(); };
    cbs.onCut = [this]() { cut(); };
    cbs.onCopy = [this]() { copy(); };
    cbs.onPaste = [this]() { paste(); };
    cbs.onSelectAll = [this]() { selectAll(); };
    cbs.onDuplicateLine = [this]() { duplicateLine(); };
    cbs.onDeleteLine = [this]() { deleteLine(); };
    cbs.onMoveLineUp = [this]() { moveLineUp(); };
    cbs.onMoveLineDown = [this]() { moveLineDown(); };

    cbs.onFind = [this]() { showFindBar(false); };
    cbs.onReplace = [this]() { showFindBar(true); };
    cbs.onFindNext = [this]() { findNextOrPrev(searchBar_.currentOptions(), false); };
    cbs.onFindPrev = [this]() { findNextOrPrev(searchBar_.currentOptions(), true); };
    cbs.onGoToLine = [this]() { goToLineDialog(); };
    cbs.onToggleBookmark = [this]() { toggleBookmark(); };
    cbs.onNextBookmark = [this]() { nextBookmark(); };
    cbs.onPrevBookmark = [this]() { prevBookmark(); };
    cbs.onClearAllBookmarks = [this]() { clearAllBookmarks(); };

    cbs.onToggleWordWrap = [this]() { toggleWordWrap(); };
    cbs.onToggleLineNumbers = [this]() { toggleLineNumbers(); };
    cbs.onToggleRuledLines = [this]() { toggleRuledLines(); };
    cbs.onZoomIn = [this]() { zoomIn(); };
    cbs.onZoomOut = [this]() { zoomOut(); };
    cbs.onResetZoom = [this]() { resetZoom(); };
    cbs.onToggleTheme = [this]() { toggleTheme(); };

    cbs.onSelectLanguage = [this](const std::string& lang) { setLanguage(lang); };
    cbs.onAbout = [this]() { showAboutDialog(); };

    menuBar_ = std::make_unique<MenuBar>(lexerManager_.availableLanguages(), std::move(cbs));
    menuBar_->updateRecentFiles(settings_.recentFiles());
}

void MainWindow::undo() {
    if (auto* ed = activeEditor()) ed->undo();
}

void MainWindow::redo() {
    if (auto* ed = activeEditor()) ed->redo();
}

void MainWindow::cut() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_CUT);
}

void MainWindow::copy() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_COPY);
}

void MainWindow::paste() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_PASTE);
}

void MainWindow::selectAll() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_SELECTALL);
}

void MainWindow::duplicateLine() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_LINEDUPLICATE);
}

void MainWindow::deleteLine() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_LINEDELETE);
}

void MainWindow::moveLineUp() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_MOVESELECTEDLINESUP);
}

void MainWindow::moveLineDown() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_MOVESELECTEDLINESDOWN);
}

void MainWindow::toggleWordWrap() {
    settings_.setWordWrap(!settings_.wordWrap());
    scheduleSettingsSave();
    for (auto& [id, ed] : editors_) {
        ed->adapter().setWordWrap(settings_.wordWrap());
    }
}

void MainWindow::toggleLineNumbers() {
    settings_.setShowLineNumbers(!settings_.showLineNumbers());
    scheduleSettingsSave();
    for (auto& [id, ed] : editors_) {
        ed->adapter().setLineNumbers(settings_.showLineNumbers());
    }
}

void MainWindow::toggleRuledLines() {
    settings_.setRuledLines(!settings_.ruledLines());
    scheduleSettingsSave();
    for (auto& [id, ed] : editors_) {
        ed->adapter().setRuledLines(settings_.ruledLines());
    }
}

void MainWindow::zoomIn() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_ZOOMIN);
}

void MainWindow::zoomOut() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_ZOOMOUT);
}

void MainWindow::resetZoom() {
    if (auto* ed = activeEditor()) ed->adapter().send(SCI_SETZOOM, 0);
}

void MainWindow::toggleTheme() {
    settings_.setTheme(settings_.isDarkTheme() ? "light" : "dark");
    scheduleSettingsSave();
    for (auto& [id, ed] : editors_) {
        Document* doc = docManager_.findById(id);
        const std::string lang = doc ? doc->language() : "Plain Text";
        lexerManager_.applyLanguage(ed->adapter(), lang, settings_.isDarkTheme());
    }
}

void MainWindow::setLanguage(const std::string& lang) {
    if (Document* doc = activeDocument()) {
        doc->setLanguage(lang);
    }
    if (auto* ed = activeEditor()) {
        lexerManager_.applyLanguage(ed->adapter(), lang, settings_.isDarkTheme());
        statusBar_.updateLanguage(lang);
    }
}

void MainWindow::goToLineDialog() {
    auto* ed = activeEditor();
    if (!ed) return;
    const std::string docId = activeDocument()->id();

    const sptr_t lineCount = ed->adapter().send(SCI_GETLINECOUNT);
    GtkWidget* dialog = gtk_dialog_new_with_buttons(
        "Go to Line",
        GTK_WINDOW(window_),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Go", GTK_RESPONSE_OK,
        nullptr
    );

    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget* hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(hbox), 12);
    gtk_box_pack_start(GTK_BOX(hbox), gtk_label_new("Line number:"), FALSE, FALSE, 0);

    const sptr_t curLine = ed->adapter().send(SCI_LINEFROMPOSITION, ed->adapter().getCurrentPos()) + 1;
    GtkWidget* spin = gtk_spin_button_new_with_range(1, std::max<double>(1, lineCount), 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), curLine);
    gtk_box_pack_start(GTK_BOX(hbox), spin, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(content), hbox);
    gtk_widget_show_all(dialog);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        const int target = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
        const auto found = editors_.find(docId);
        if (found != editors_.end() && activeDocument() && activeDocument()->id() == docId) {
            found->second->adapter().send(SCI_GOTOLINE, target - 1);
            found->second->adapter().send(SCI_SCROLLCARET);
        }
    }
    gtk_widget_destroy(dialog);
}

void MainWindow::showAboutDialog() {
    GtkWidget* about = gtk_about_dialog_new();
    gtk_about_dialog_set_program_name(GTK_ABOUT_DIALOG(about), "NotepadX");
    gtk_about_dialog_set_version(GTK_ABOUT_DIALOG(about), "0.1.0");
    gtk_about_dialog_set_comments(GTK_ABOUT_DIALOG(about), "Fast, distraction-free Notepad++ alternative for Linux");
    gtk_about_dialog_set_license_type(GTK_ABOUT_DIALOG(about), GTK_LICENSE_GPL_3_0);
    gtk_about_dialog_set_copyright(GTK_ABOUT_DIALOG(about), "© 2026 NotepadX Authors");
    gtk_dialog_run(GTK_DIALOG(about));
    gtk_widget_destroy(about);
}

void MainWindow::updateStatusBar() {
    auto* ed = activeEditor();
    if (!ed) return;

    const sptr_t pos = ed->adapter().getCurrentPos();
    const sptr_t line = ed->adapter().send(SCI_LINEFROMPOSITION, pos);
    const sptr_t lineStart = ed->adapter().send(SCI_POSITIONFROMLINE, line);
    const sptr_t col = pos - lineStart + 1;
    const sptr_t selStart = ed->adapter().send(SCI_GETSELECTIONSTART);
    const sptr_t selEnd = ed->adapter().send(SCI_GETSELECTIONEND);
    const size_t len = ed->adapter().getLength();
    const sptr_t lineCount = ed->adapter().send(SCI_GETLINECOUNT);

    statusBar_.updateCursor(static_cast<size_t>(line + 1), static_cast<size_t>(col));
    statusBar_.updateSelection(static_cast<size_t>(selEnd - selStart));
    statusBar_.updateDocStats(static_cast<size_t>(lineCount), len);
    statusBar_.updateEol(ed->config().eolMode);

    Document* doc = activeDocument();
    if (doc) {
        statusBar_.updateLanguage(doc->language());
        statusBar_.updateEncoding(doc->encoding());
    } else {
        statusBar_.updateEncoding("UTF-8");
    }
}

void MainWindow::toggleBookmark(int targetLine) {
    auto* ed = activeEditor();
    if (!ed) return;

    const sptr_t line = (targetLine >= 0) ? targetLine
        : ed->adapter().send(SCI_LINEFROMPOSITION, ed->adapter().getCurrentPos());
    const sptr_t state = ed->adapter().send(SCI_MARKERGET, line);
    constexpr int kMarkerMask = (1 << 1);

    if (state & kMarkerMask) {
        ed->adapter().send(SCI_MARKERDELETE, line, 1);
    } else {
        ed->adapter().send(SCI_MARKERADD, line, 1);
    }
}

void MainWindow::nextBookmark() {
    auto* ed = activeEditor();
    if (!ed) return;

    constexpr int kMarkerMask = (1 << 1);
    const sptr_t curLine = ed->adapter().send(SCI_LINEFROMPOSITION, ed->adapter().getCurrentPos());
    sptr_t nextLine = ed->adapter().send(SCI_MARKERNEXT, curLine + 1, kMarkerMask);
    if (nextLine == -1) {
        nextLine = ed->adapter().send(SCI_MARKERNEXT, 0, kMarkerMask);
    }

    if (nextLine != -1) {
        ed->adapter().send(SCI_GOTOLINE, nextLine);
        ed->adapter().send(SCI_SCROLLCARET);
    }
}

void MainWindow::prevBookmark() {
    auto* ed = activeEditor();
    if (!ed) return;

    constexpr int kMarkerMask = (1 << 1);
    const sptr_t curLine = ed->adapter().send(SCI_LINEFROMPOSITION, ed->adapter().getCurrentPos());
    sptr_t prevLine = (curLine > 0) ? ed->adapter().send(SCI_MARKERPREVIOUS, curLine - 1, kMarkerMask) : -1;
    if (prevLine == -1) {
        const sptr_t totalLines = ed->adapter().send(SCI_GETLINECOUNT);
        prevLine = ed->adapter().send(SCI_MARKERPREVIOUS, totalLines, kMarkerMask);
    }

    if (prevLine != -1) {
        ed->adapter().send(SCI_GOTOLINE, prevLine);
        ed->adapter().send(SCI_SCROLLCARET);
    }
}

void MainWindow::clearAllBookmarks() {
    if (auto* ed = activeEditor()) {
        ed->adapter().send(SCI_MARKERDELETEALL, 1);
    }
}

gboolean MainWindow::onDeleteEvent([[maybe_unused]] GtkWidget* widget,
                                  [[maybe_unused]] GdkEvent* event,
                                  gpointer userData) {
    auto* self = static_cast<MainWindow*>(userData);
    if (!self) {
        return FALSE;
    }
    if (self->closingWindow_) {
        return TRUE;
    }
    self->closingWindow_ = true;
    self->cancelSearch();
    gtk_widget_set_sensitive(self->window_, FALSE);
    self->waitingForDocumentSaves_ = true;
    self->prepareToCloseWindow();
    return TRUE;
}

void MainWindow::show() {
    gtk_widget_show_all(window_);
}

void MainWindow::present() {
    if (window_) {
        gtk_window_present(GTK_WINDOW(window_));
    }
}

} // namespace notepadx
