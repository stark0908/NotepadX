#pragma once

#include <gtk/gtk.h>
#include <Scintilla.h>
#include <ScintillaWidget.h>

#include <functional>
#include <string>
#include <string_view>

namespace notepadx {

struct TextInstallTiming {
    double insertionMs{0};
    double otherMessagesMs{0};
};

class ScintillaAdapter {
public:
    using NotificationCallback = std::function<void(const SCNotification*)>;

    ScintillaAdapter();
    ~ScintillaAdapter();

    ScintillaAdapter(const ScintillaAdapter&) = delete;
    ScintillaAdapter& operator=(const ScintillaAdapter&) = delete;

    ScintillaAdapter(ScintillaAdapter&&) = delete;
    ScintillaAdapter& operator=(ScintillaAdapter&&) = delete;

    [[nodiscard]] GtkWidget* widget() const noexcept { return widget_; }

    sptr_t send(unsigned int msg, uptr_t wParam = 0, sptr_t lParam = 0) const;

    void setText(std::string_view text, TextInstallTiming* timing = nullptr);
    [[nodiscard]] std::string getText() const;
    [[nodiscard]] size_t getLength() const;

    void setLineNumbers(bool show);
    void updateLineNumberWidth();
    void setWordWrap(bool enable);
    void setRuledLines(bool show);
    void setTabWidth(int spaces);
    void setUseTabs(bool useTabs);
    void setFont(const std::string& fontName, int sizePt);
    void setEolMode(int eolMode);

    void undo();
    void redo();
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;

    [[nodiscard]] sptr_t getCurrentPos() const;
    void setCurrentPos(sptr_t pos);
    [[nodiscard]] sptr_t getFirstVisibleLine() const;
    void setFirstVisibleLine(sptr_t line);

    void setNotificationCallback(NotificationCallback cb);

private:
    static gboolean onDrawRuledLines(GtkWidget* widget, cairo_t* cr, gpointer userData);
    static void onNotification(GtkWidget* widget, gint id, SCNotification* scn, gpointer userData);

    GtkWidget* widget_{nullptr};
    GtkWidget* textArea_{nullptr}; // Scintilla's internal drawing area, owned by widget_
    gulong ruledLinesHandler_{0};
    NotificationCallback notificationCb_{nullptr};
    bool lineNumbersVisible_{false};
    int cachedDigits_{-1};
};

} // namespace notepadx
