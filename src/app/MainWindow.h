#pragma once

#include <gtk/gtk.h>
#include "config/Settings.h"
#include "document/DocumentManager.h"
#include "document/DocumentStore.h"
#include "editor/Editor.h"
#include "editor/EditorConfig.h"
#include "platform/BackgroundTask.h"
#include "platform/FileWatcher.h"
#include "search/Search.h"
#include "session/Autosave.h"
#include "session/RecentlyClosed.h"
#include "session/SessionManager.h"
#include "syntax/LexerManager.h"
#include "ui/MenuBar.h"
#include "ui/SearchBar.h"
#include "ui/StatusBar.h"
#include "ui/TabBar.h"

#include <memory>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace notepadx {

struct LoadedTextFile;
struct ClosedTabArchive;
struct SessionRestore;
struct SessionSave;

struct FileOpenTiming {
    double pathMs{0};
    double readMs{0};
    double decodeMs{0};
    double installMs{0};
    TextInstallTiming textInstall;
};

class MainWindow {
public:
    explicit MainWindow(GtkApplication* app, const std::filesystem::path& profile = {});
    ~MainWindow();

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    MainWindow(MainWindow&&) = delete;
    MainWindow& operator=(MainWindow&&) = delete;

    [[nodiscard]] GtkWidget* window() const noexcept { return window_; }
    [[nodiscard]] bool acceptsOpenRequests() const noexcept { return window_ && !closingWindow_; }
    [[nodiscard]] Editor* activeEditor() const;
    [[nodiscard]] Document* activeDocument() const;
    [[nodiscard]] std::pair<int, size_t> documentStats() const;
    void beginFileOpenTiming() { fileOpenTiming_ = FileOpenTiming{}; }
    [[nodiscard]] FileOpenTiming fileOpenTiming() const { return fileOpenTiming_.value_or(FileOpenTiming{}); }

    Document* newTab();
    Document* openDocument(std::unique_ptr<Document> doc, std::string_view content,
                           std::optional<FileVersion> fileVersion = std::nullopt, bool activate = true,
                           int position = -1, TextInstallTiming* timing = nullptr);
    void openFile(std::string filePath, std::function<void(bool)> onComplete = {});
    bool openFileDialog();

    bool saveActiveDocument();
    bool saveActiveDocumentAs();
    bool saveDocument(Document* doc, const std::string& targetPath, std::function<void(bool)> onComplete = {});

    bool closeTab(int pageIndex);
    bool closeActiveTab();
    void nextTab();
    void prevTab();
    void switchToTab(int index);
    void closeOtherTabs(int keepIndex);
    void closeAllTabs();
    bool reopenClosedTab();

    void showFindBar(bool replaceMode = false);
    void hideFindBar();
    void findNextOrPrev(const SearchOptions& opt, bool backward);
    void highlightMatches(const SearchOptions& opt);
    void replaceCurrent(const SearchOptions& opt);
    void replaceAllMatches(const SearchOptions& opt);
    void clearSearchHighlights();

    void undo();
    void redo();
    void cut();
    void copy();
    void paste();
    void selectAll();
    void duplicateLine();
    void deleteLine();
    void moveLineUp();
    void moveLineDown();

    void toggleWordWrap();
    void toggleLineNumbers();
    void toggleRuledLines();
    void zoomIn();
    void zoomOut();
    void resetZoom();
    void toggleTheme();
    void setLanguage(const std::string& lang);
    void goToLineDialog();
    void showAboutDialog();
    void updateStatusBar();
    void toggleBookmark(int line = -1);
    void nextBookmark();
    void prevBookmark();
    void clearAllBookmarks();

    void restoreSession();
    void whenSessionRestored(std::function<void()> callback);

    void show();
    void present();

private:
    enum class SearchAction { Highlight, Next, Previous, ReplaceCurrent, ReplaceAll };
    struct SearchCache {
        std::string documentId;
        uint64_t revision{0};
        SearchOptions options;
        std::shared_ptr<const std::string> text;
        std::optional<SearchMatches> results;
        std::optional<size_t> selectedMatch;
    };
    struct FileSave {
        std::string id;
        std::string oldPath;
        std::string targetPath;
        std::string encoding;
        std::optional<std::string> text;
        uint64_t revision;
        std::optional<FileVersion> expected;
        std::function<void(bool)> onComplete;
        bool unchanged{false};
    };

    void setupMenuBar();
    void setupShortcuts();
    void setupDragAndDrop();
    void setupSearch();
    void startNextOpen();
    void loadOpenPath(std::string path, std::function<void(bool)> onComplete, FileOpenTiming timing, bool measure);
    void completeOpen(const std::function<void(bool)>& onComplete, bool opened);
    void restoreNextTab(const std::shared_ptr<SessionRestore>& restore);
    Document* installOpenedFile(const std::string& path, const LoadedTextFile& loaded);
    void confirmFileSave(const std::shared_ptr<FileSave>& request);
    void completeFileSave(const std::shared_ptr<FileSave>& request, std::optional<FileVersion> installed,
                          const char* error = nullptr);
    void startSearch(const SearchOptions& options, SearchAction action);
    void showSearchResults(SearchAction action, const SearchOptions& options);
    void applySearchReplacement(ReplacementResult result, SearchAction action, MatchSpan selection,
                                const SearchOptions& options);
    void cancelSearch();
    void scheduleSearchRefresh();
    void queueSearchHighlights();
    void setupAppIcon();
    void updateWindowTitle();
    void updateTabTitle(const Document& doc);
    void updateTitleGroupIfSize(std::string_view title, size_t size);
    void setDocumentPath(Document& doc, const std::string& path);
    void noteRecentFile(const std::string& path);
    void scheduleSettingsSave();
    void flushSettings(std::function<void(bool)> onComplete = {});
    bool queueDocumentCheckpoint(const std::string& docId);
    void startNextCheckpoint();
    void removeDocumentCheckpoint(const std::string& docId);
    void saveCurrentSession(std::function<void(bool)> onComplete);
    void saveNextSessionDraft(const std::shared_ptr<SessionSave>& session);
    void prepareToCloseWindow();
    void promptToCloseWindowDocuments(std::shared_ptr<std::deque<std::string>> ids);
    void continueWindowClose();
    void cancelWindowClose();
    void promptToSaveIfModified(Document* doc, std::function<void(bool)> onComplete);
    void requestCloseTab(int pageIndex, std::function<void(bool)> onComplete);
    void archiveClosedTab(const std::string& docId, std::function<void(bool)> onComplete);
    bool removeClosedTab(const std::string& docId);
    void closeTabsInOrder(std::shared_ptr<std::deque<std::string>> ids, std::string keepId = {});
    void showFileError(const char* message, const std::string& details, GtkMessageType type = GTK_MESSAGE_ERROR);
    void watchDocument(const Document& doc, std::optional<FileVersion> version);
    void onExternalFileChanged(const std::string& path, std::optional<FileVersion> version);
    void reloadDocument(const std::string& id, const std::string& path, uint64_t revision);

    static gboolean onKeyPress(GtkWidget* widget, GdkEventKey* event, gpointer userData);
    static gboolean onDeleteEvent(GtkWidget* widget, GdkEvent* event, gpointer userData);
    static void onDragDataReceived(GtkWidget* widget, GdkDragContext* context,
                                  gint x, gint y, GtkSelectionData* data,
                                  guint info, guint time, gpointer userData);

    GtkWidget* window_{nullptr};
    GtkWidget* mainBox_{nullptr};

    std::filesystem::path settingsPath_;
    std::filesystem::path sessionPath_;
    std::filesystem::path historyPath_;
    Settings settings_;
    bool settingsDirty_{false};
    uint64_t settingsRevision_{0};
    guint settingsTimeoutId_{0};
    guint iconIdleId_{0};
    std::unique_ptr<MenuBar> menuBar_;
    TabBar tabBar_;
    SearchBar searchBar_;
    StatusBar statusBar_;
    SearchEngine searchEngine_;
    DocumentManager docManager_;
    std::string activeTabId_;
    DocumentStore docStore_;
    std::shared_ptr<ClosedTabArchive> recentlyClosed_;
    Autosave autosave_;
    guint autosaveTimeoutId_{0};
    bool closingWindow_{false};
    bool waitingForDocumentSaves_{false};
    bool waitingToSaveSession_{false};
    FileWatcher fileWatcher_;
    LexerManager lexerManager_;
    std::unordered_map<std::string, std::unique_ptr<Editor>> editors_;
    std::unordered_map<std::string, uint64_t> checkpointedRevisions_;
    std::unordered_set<std::string> checkpointWrites_;
    std::deque<std::string> pendingCheckpoints_;
    std::unordered_set<std::string> pendingCheckpointIds_;
    std::unordered_map<std::string, std::optional<FileVersion>> documentFileVersions_;
    std::unordered_set<std::string> deferredWatchChecks_;
    std::unordered_set<std::string> reloadPrompts_;
    std::unordered_set<std::string> savingDocuments_;
    std::unordered_map<std::string, std::string> savingTargets_;
    std::unordered_set<std::string> closingTabs_;
    std::vector<SessionTab> unrestoredTabs_;
    bool restoringSession_{false};
    bool reopeningClosedTab_{false};
    std::vector<std::function<void()>> restoreCallbacks_;
    struct OpenRequest {
        std::string path;
        std::function<void(bool)> onComplete;
    };
    std::deque<OpenRequest> pendingOpens_;
    bool openInFlight_{false};
    std::optional<FileOpenTiming> fileOpenTiming_;
    SearchCache searchCache_;
    SearchAction pendingSearchAction_{SearchAction::Highlight};
    uint64_t searchGeneration_{0};
    bool searchRunning_{false};
    bool applyingSearchReplacement_{false};
    guint searchRefreshId_{0};
    guint searchHighlightId_{0};
    std::string highlightedDocumentId_;
    size_t highlightOffset_{0};
    std::shared_ptr<int> searchLifetime_{std::make_shared<int>(0)};
    GtkDispatcher dispatcher_;
    SerialBackgroundQueue fileReader_;
    SerialBackgroundQueue persistenceWriter_;
    LatestBackgroundTask searchWorker_;
};

} // namespace notepadx
