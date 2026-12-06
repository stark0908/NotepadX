#pragma once

#include <gtk/gtk.h>
#include "document/Document.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace notepadx {

class TabBar {
public:
    using TabChangedCallback = std::function<void(int pageIndex, Document* doc)>;
    using TabCloseCallback = std::function<void(int pageIndex, Document* doc)>;
    using TabCloseOthersCallback = std::function<void(int keepPageIndex)>;
    using TabCloseAllCallback = std::function<void()>;
    using NewTabCallback = std::function<void()>;

    TabBar();
    ~TabBar();

    TabBar(const TabBar&) = delete;
    TabBar& operator=(const TabBar&) = delete;

    [[nodiscard]] GtkWidget* widget() const noexcept { return notebook_; }

    void addTab(Document* doc, GtkWidget* pageWidget, bool activate = true, int position = -1);
    void removeTab(int pageIndex);
    void updateTabTitle(int pageIndex, const std::string& overrideTitle = {}, const std::string& tooltip = {});

    [[nodiscard]] int activeIndex() const;
    void setActiveIndex(int pageIndex);
    [[nodiscard]] int count() const;
    [[nodiscard]] Document* documentAt(int pageIndex) const;
    [[nodiscard]] GtkWidget* pageAt(int pageIndex) const;
    [[nodiscard]] int pageIndexOf(GtkWidget* pageWidget) const;
    [[nodiscard]] int indexOfDocument(const Document* doc) const;

    void setTabChangedCallback(TabChangedCallback cb);
    void setTabCloseCallback(TabCloseCallback cb);
    void setTabCloseOthersCallback(TabCloseOthersCallback cb);
    void setTabCloseAllCallback(TabCloseAllCallback cb);
    void setNewTabCallback(NewTabCallback cb);

private:
    struct TabData {
        Document* doc{nullptr};
        GtkWidget* labelWidget{nullptr};
        GtkWidget* closeBtn{nullptr};
        GtkWidget* tabBox{nullptr};
        std::string title;
        std::string tooltip;
    };

    GtkWidget* createTabHeader(Document* doc, TabData& data);
    void showContextMenu(GdkEventButton* event, int pageIndex);
    void showTabListMenu(GtkWidget* anchorBtn);
    void updateIndices(size_t start, size_t end);
    [[nodiscard]] int indexOfId(const char* id) const;

    static void onSwitchPage(GtkNotebook* notebook, GtkWidget* page, guint pageNum, gpointer userData);
    static gboolean onTabButtonPress(GtkWidget* widget, GdkEventButton* event, gpointer userData);
    static gboolean onNotebookScroll(GtkWidget* widget, GdkEventScroll* event, gpointer userData);

    GtkWidget* notebook_{nullptr};
    std::vector<TabData> tabs_;
    std::unordered_map<std::string, size_t> indices_;
    GtkWidget* contextMenu_{nullptr};
    std::string contextTabId_;
    GtkWidget* tabListMenu_{nullptr};
    bool tabListDirty_{true};
    std::unordered_map<std::string, GtkWidget*> tabListItems_;
    std::string tabListActiveId_;

    TabChangedCallback tabChangedCb_{nullptr};
    TabCloseCallback tabCloseCb_{nullptr};
    TabCloseOthersCallback tabCloseOthersCb_{nullptr};
    TabCloseAllCallback tabCloseAllCb_{nullptr};
    NewTabCallback newTabCb_{nullptr};
    bool suppressSwitchSignal_{false};
    double scrollAccumulator_{0.0};
    uint32_t lastScrollTime_{0};
};

} // namespace notepadx
