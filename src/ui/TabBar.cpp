#include "ui/TabBar.h"

#include <algorithm>

namespace notepadx {

TabBar::TabBar()
    : notebook_(gtk_notebook_new()) {
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(notebook_), TRUE);
    gtk_notebook_set_show_border(GTK_NOTEBOOK(notebook_), FALSE);

    gtk_widget_add_events(notebook_, GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
    g_signal_connect(notebook_, "scroll-event", G_CALLBACK(onNotebookScroll), this);

    // Overflow "All Tabs" dropdown menu button at the right end of the tab bar
    GtkWidget* actionBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_margin_start(actionBox, 6);
    gtk_widget_set_margin_end(actionBox, 8);
    gtk_widget_set_margin_top(actionBox, 2);
    gtk_widget_set_margin_bottom(actionBox, 2);

    GtkWidget* listBtn = gtk_button_new();
    GtkWidget* listImg = gtk_image_new_from_icon_name("pan-down-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_image(GTK_BUTTON(listBtn), listImg);
    gtk_button_set_relief(GTK_BUTTON(listBtn), GTK_RELIEF_NONE);
    gtk_widget_set_focus_on_click(listBtn, FALSE);
    gtk_widget_set_size_request(listBtn, 24, 24);
    gtk_widget_set_valign(listBtn, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(listBtn, "List All Open Tabs");
    g_signal_connect(listBtn, "clicked", G_CALLBACK(+[](GtkButton* btn, gpointer userData) {
        auto* self = static_cast<TabBar*>(userData);
        self->showTabListMenu(GTK_WIDGET(btn));
    }), this);
    gtk_box_pack_start(GTK_BOX(actionBox), listBtn, FALSE, FALSE, 0);
    gtk_widget_show_all(actionBox);
    gtk_notebook_set_action_widget(GTK_NOTEBOOK(notebook_), actionBox, GTK_PACK_END);

    g_signal_connect(notebook_, "switch-page", G_CALLBACK(onSwitchPage), this);
    g_signal_connect(notebook_, "page-reordered", G_CALLBACK(+[](GtkNotebook*, GtkWidget* page, guint newIndex, gpointer userData) {
        auto* self = static_cast<TabBar*>(userData);
        const auto* doc = static_cast<const Document*>(g_object_get_data(G_OBJECT(page), "tab-doc"));
        const int oldIndex = self->indexOfDocument(doc);
        if (oldIndex < 0 || static_cast<guint>(oldIndex) == newIndex || newIndex >= self->tabs_.size()) {
            return;
        }
        const auto from = static_cast<size_t>(oldIndex);
        const auto to = static_cast<size_t>(newIndex);
        const auto start = std::min(from, to);
        const auto end = std::max(from, to) + 1;
        std::rotate(self->tabs_.begin() + start, self->tabs_.begin() + (from < to ? from + 1 : from),
                    self->tabs_.begin() + end);
        self->updateIndices(start, end);
        self->tabListDirty_ = true;
    }), this);
}

TabBar::~TabBar() {
    for (auto* menu : {contextMenu_, tabListMenu_}) {
        if (menu) {
            gtk_widget_destroy(menu);
            g_object_unref(menu);
        }
    }
}

void TabBar::updateIndices(size_t start, size_t end) {
    for (size_t i = start; i < end; ++i) {
        indices_[tabs_[i].doc->id()] = i;
    }
}

GtkWidget* TabBar::createTabHeader(Document* doc, TabData& data) {
    GtkWidget* eventBox = gtk_event_box_new();
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(eventBox), FALSE);

    GtkWidget* hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_add(GTK_CONTAINER(eventBox), hbox);

    data.title = doc->displayName();
    GtkWidget* label = gtk_label_new(data.title.c_str());
    gtk_box_pack_start(GTK_BOX(hbox), label, TRUE, TRUE, 0);

    GtkWidget* closeImg = gtk_image_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    GtkWidget* closeBtn = gtk_button_new();
    gtk_button_set_image(GTK_BUTTON(closeBtn), closeImg);
    gtk_button_set_relief(GTK_BUTTON(closeBtn), GTK_RELIEF_NONE);
    gtk_widget_set_focus_on_click(closeBtn, FALSE);
    gtk_widget_set_tooltip_text(closeBtn, "Close Tab (Ctrl+W)");
    gtk_box_pack_start(GTK_BOX(hbox), closeBtn, FALSE, FALSE, 0);

    data.doc = doc;
    data.labelWidget = label;
    data.closeBtn = closeBtn;
    data.tabBox = eventBox;

    if (!doc->filePath().empty()) {
        data.tooltip = doc->filePath();
        gtk_widget_set_tooltip_text(eventBox, data.tooltip.c_str());
    }
    g_object_set_data(G_OBJECT(eventBox), "tab-doc", doc);

    g_object_set_data(G_OBJECT(closeBtn), "tab-bar", this);
    g_object_set_data(G_OBJECT(closeBtn), "tab-doc", doc);

    g_signal_connect(closeBtn, "clicked", G_CALLBACK(+[](GtkButton* btn, gpointer /*userData*/) {
        auto* self = static_cast<TabBar*>(g_object_get_data(G_OBJECT(btn), "tab-bar"));
        auto* targetDoc = static_cast<Document*>(g_object_get_data(G_OBJECT(btn), "tab-doc"));
        if (self && targetDoc && self->tabCloseCb_) {
            const int idx = self->indexOfDocument(targetDoc);
            if (idx >= 0) {
                self->tabCloseCb_(idx, targetDoc);
            }
        }
    }), nullptr);

    gtk_widget_add_events(eventBox, GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
    g_signal_connect(eventBox, "scroll-event", G_CALLBACK(onNotebookScroll), this);
    g_signal_connect(eventBox, "button-press-event", G_CALLBACK(onTabButtonPress), this);

    gtk_widget_show_all(eventBox);
    return eventBox;
}

int TabBar::pageIndexOf(GtkWidget* pageWidget) const {
    return gtk_notebook_page_num(GTK_NOTEBOOK(notebook_), pageWidget);
}

void TabBar::addTab(Document* doc, GtkWidget* pageWidget, bool activate, int position) {
    TabData data;
    GtkWidget* header = createTabHeader(doc, data);
    const auto index = position < 0 ? tabs_.size() : std::min(static_cast<size_t>(position), tabs_.size());
    tabs_.insert(tabs_.begin() + index, std::move(data));
    updateIndices(index, tabs_.size());
    g_object_set_data(G_OBJECT(pageWidget), "tab-doc", doc);
    tabListDirty_ = true;

    suppressSwitchSignal_ = true;
    const int newIdx = gtk_notebook_insert_page(GTK_NOTEBOOK(notebook_), pageWidget, header, static_cast<int>(index));
    gtk_notebook_set_tab_reorderable(GTK_NOTEBOOK(notebook_), pageWidget, TRUE);
    gtk_widget_show_all(pageWidget);
    if (activate) {
        gtk_notebook_set_current_page(GTK_NOTEBOOK(notebook_), newIdx);
    }
    suppressSwitchSignal_ = false;

    if (activate && tabChangedCb_) {
        tabChangedCb_(newIdx, doc);
    }
}

void TabBar::removeTab(int pageIndex) {
    if (pageIndex < 0 || static_cast<size_t>(pageIndex) >= tabs_.size()) {
        return;
    }

    indices_.erase(tabs_[static_cast<size_t>(pageIndex)].doc->id());
    tabs_.erase(tabs_.begin() + pageIndex);
    updateIndices(static_cast<size_t>(pageIndex), tabs_.size());
    tabListDirty_ = true;
    gtk_notebook_remove_page(GTK_NOTEBOOK(notebook_), pageIndex);
}

void TabBar::updateTabTitle(int pageIndex, const std::string& overrideTitle, const std::string& tooltip) {
    if (pageIndex < 0 || static_cast<size_t>(pageIndex) >= tabs_.size()) {
        return;
    }
    auto& tab = tabs_[static_cast<size_t>(pageIndex)];
    Document* doc = tab.doc;
    if (!doc || !tab.labelWidget) {
        return;
    }
    const std::string text = !overrideTitle.empty() ? overrideTitle : doc->displayName();
    if (tab.title != text) {
        tab.title = text;
        gtk_label_set_text(GTK_LABEL(tab.labelWidget), tab.title.c_str());
        tabListDirty_ = true;
    }
    const std::string tip = !tooltip.empty() ? tooltip : (doc->filePath().empty() ? text : doc->filePath());
    if (tab.tooltip != tip) {
        tab.tooltip = tip;
        gtk_widget_set_tooltip_text(tab.tabBox, tab.tooltip.c_str());
        tabListDirty_ = true;
    }
}

int TabBar::activeIndex() const {
    return gtk_notebook_get_current_page(GTK_NOTEBOOK(notebook_));
}

void TabBar::setActiveIndex(int pageIndex) {
    gtk_notebook_set_current_page(GTK_NOTEBOOK(notebook_), pageIndex);
}

int TabBar::count() const {
    return gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook_));
}

Document* TabBar::documentAt(int pageIndex) const {
    if (pageIndex < 0 || static_cast<size_t>(pageIndex) >= tabs_.size()) {
        return nullptr;
    }
    return tabs_[static_cast<size_t>(pageIndex)].doc;
}

GtkWidget* TabBar::pageAt(int pageIndex) const {
    return gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_), pageIndex);
}

int TabBar::indexOfDocument(const Document* doc) const {
    return doc ? indexOfId(doc->id().c_str()) : -1;
}

int TabBar::indexOfId(const char* id) const {
    if (!id) {
        return -1;
    }
    const auto found = indices_.find(id);
    return found == indices_.end() ? -1 : static_cast<int>(found->second);
}

void TabBar::setTabChangedCallback(TabChangedCallback cb) {
    tabChangedCb_ = std::move(cb);
}

void TabBar::setTabCloseCallback(TabCloseCallback cb) {
    tabCloseCb_ = std::move(cb);
}

void TabBar::setTabCloseOthersCallback(TabCloseOthersCallback cb) {
    tabCloseOthersCb_ = std::move(cb);
}

void TabBar::setTabCloseAllCallback(TabCloseAllCallback cb) {
    tabCloseAllCb_ = std::move(cb);
}

void TabBar::setNewTabCallback(NewTabCallback cb) {
    newTabCb_ = std::move(cb);
}

void TabBar::onSwitchPage([[maybe_unused]] GtkNotebook* notebook,
                         GtkWidget* page,
                         guint pageNum,
                         gpointer userData) {
    auto* self = static_cast<TabBar*>(userData);
    if (!self || self->suppressSwitchSignal_) {
        return;
    }
    if (self->tabChangedCb_) {
        auto* doc = static_cast<Document*>(g_object_get_data(G_OBJECT(page), "tab-doc"));
        self->tabChangedCb_(static_cast<int>(pageNum), doc);
    }
}

gboolean TabBar::onTabButtonPress(GtkWidget* widget, GdkEventButton* event, gpointer userData) {
    auto* self = static_cast<TabBar*>(userData);
    if (!self || !event || (event->button != 2 && event->button != 3)) {
        return FALSE;
    }

    auto* doc = static_cast<Document*>(g_object_get_data(G_OBJECT(widget), "tab-doc"));
    const int clickedIndex = self->indexOfDocument(doc);
    if (clickedIndex < 0) {
        return FALSE;
    }

    if (event->button == 2) { // Middle click -> Close Tab
        if (self->tabCloseCb_) {
            self->tabCloseCb_(clickedIndex, self->tabs_[static_cast<size_t>(clickedIndex)].doc);
        }
        return TRUE;
    }

    if (event->button == 3) { // Right click -> Context Menu
        self->showContextMenu(event, clickedIndex);
        return TRUE;
    }

    return FALSE;
}

void TabBar::showContextMenu(GdkEventButton* event, int pageIndex) {
    const auto* document = documentAt(pageIndex);
    if (!document) {
        return;
    }
    contextTabId_ = document->id();
    if (!contextMenu_) {
        contextMenu_ = gtk_menu_new();
        g_object_ref_sink(contextMenu_);
        gtk_menu_attach_to_widget(GTK_MENU(contextMenu_), notebook_, nullptr);

        auto* close = gtk_menu_item_new_with_label("Close Tab");
        g_signal_connect(close, "activate", G_CALLBACK(+[](GtkMenuItem*, gpointer data) {
            auto* self = static_cast<TabBar*>(data);
            const int index = self->indexOfId(self->contextTabId_.c_str());
            if (index >= 0 && self->tabCloseCb_) {
                self->tabCloseCb_(index, self->documentAt(index));
            }
        }), this);
        gtk_menu_shell_append(GTK_MENU_SHELL(contextMenu_), close);

        auto* closeOthers = gtk_menu_item_new_with_label("Close Other Tabs");
        g_signal_connect(closeOthers, "activate", G_CALLBACK(+[](GtkMenuItem*, gpointer data) {
            auto* self = static_cast<TabBar*>(data);
            const int index = self->indexOfId(self->contextTabId_.c_str());
            if (index >= 0 && self->tabCloseOthersCb_) {
                self->tabCloseOthersCb_(index);
            }
        }), this);
        gtk_menu_shell_append(GTK_MENU_SHELL(contextMenu_), closeOthers);

        auto* closeAll = gtk_menu_item_new_with_label("Close All Tabs");
        g_signal_connect(closeAll, "activate", G_CALLBACK(+[](GtkMenuItem*, gpointer data) {
            auto* self = static_cast<TabBar*>(data);
            if (self->tabCloseAllCb_) {
                self->tabCloseAllCb_();
            }
        }), this);
        gtk_menu_shell_append(GTK_MENU_SHELL(contextMenu_), closeAll);
        gtk_widget_show_all(contextMenu_);
    }
    gtk_menu_popup_at_pointer(GTK_MENU(contextMenu_), reinterpret_cast<const GdkEvent*>(event));
}

gboolean TabBar::onNotebookScroll(GtkWidget* /*widget*/, GdkEventScroll* event, gpointer userData) {
    auto* self = static_cast<TabBar*>(userData);
    if (!self || self->count() <= 1) {
        return FALSE;
    }

    const uint32_t now = event->time;
    // Debounce rapid continuous events: require at least 80 ms between tab switches
    if (now != 0 && self->lastScrollTime_ != 0 && (now - self->lastScrollTime_) < 80) {
        return TRUE;
    }

    int delta = 0;
    if (event->direction == GDK_SCROLL_UP || event->direction == GDK_SCROLL_LEFT) {
        delta = -1;
    } else if (event->direction == GDK_SCROLL_DOWN || event->direction == GDK_SCROLL_RIGHT) {
        delta = 1;
    } else if (event->direction == GDK_SCROLL_SMOOTH) {
        double dx = 0.0, dy = 0.0;
        gdk_event_get_scroll_deltas(reinterpret_cast<GdkEvent*>(event), &dx, &dy);
        self->scrollAccumulator_ += (dy + dx);
        if (self->scrollAccumulator_ <= -0.8) {
            delta = -1;
            self->scrollAccumulator_ = 0.0;
        } else if (self->scrollAccumulator_ >= 0.8) {
            delta = 1;
            self->scrollAccumulator_ = 0.0;
        }
    }

    if (delta != 0) {
        self->lastScrollTime_ = now;
        const int current = self->activeIndex();
        const int total = self->count();
        const int next = (current + delta + total) % total;
        self->setActiveIndex(next);
        return TRUE;
    }
    return FALSE;
}

void TabBar::showTabListMenu(GtkWidget* anchorBtn) {
    if (tabs_.empty()) {
        return;
    }
    if (!tabListMenu_) {
        tabListMenu_ = gtk_menu_new();
        g_object_ref_sink(tabListMenu_);
        gtk_menu_attach_to_widget(GTK_MENU(tabListMenu_), anchorBtn, nullptr);
    }
    if (tabListDirty_) {
        auto* children = gtk_container_get_children(GTK_CONTAINER(tabListMenu_));
        g_list_free_full(children, +[](gpointer widget) { gtk_widget_destroy(GTK_WIDGET(widget)); });
        tabListItems_.clear();
        tabListActiveId_.clear();
        for (const auto& tab : tabs_) {
            auto* item = gtk_menu_item_new_with_label(tab.title.c_str());
            gtk_widget_set_tooltip_text(item, tab.tooltip.c_str());
            g_object_set_data_full(G_OBJECT(item), "tab-id", g_strdup(tab.doc->id().c_str()), g_free);
            g_signal_connect(item, "activate", G_CALLBACK(+[](GtkMenuItem* menuItem, gpointer data) {
                auto* self = static_cast<TabBar*>(data);
                const auto* id = static_cast<const char*>(g_object_get_data(G_OBJECT(menuItem), "tab-id"));
                const int index = self->indexOfId(id);
                if (index >= 0) {
                    self->setActiveIndex(index);
                }
            }), this);
            gtk_menu_shell_append(GTK_MENU_SHELL(tabListMenu_), item);
            tabListItems_.emplace(tab.doc->id(), item);
        }
        gtk_widget_show_all(tabListMenu_);
        tabListDirty_ = false;
    }
    const int active = activeIndex();
    const auto* document = documentAt(active);
    if (document && document->id() != tabListActiveId_) {
        const int previous = indexOfId(tabListActiveId_.c_str());
        if (previous >= 0) {
            gtk_menu_item_set_label(GTK_MENU_ITEM(tabListItems_.at(tabListActiveId_)), tabs_[previous].title.c_str());
        }
        tabListActiveId_ = document->id();
        const std::string label = "✓ " + tabs_[active].title;
        gtk_menu_item_set_label(GTK_MENU_ITEM(tabListItems_.at(tabListActiveId_)), label.c_str());
    }
    gtk_menu_popup_at_widget(GTK_MENU(tabListMenu_), anchorBtn, GDK_GRAVITY_SOUTH_EAST, GDK_GRAVITY_NORTH_EAST, nullptr);
}

} // namespace notepadx
