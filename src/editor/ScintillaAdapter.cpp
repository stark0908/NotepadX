#include "editor/ScintillaAdapter.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace notepadx {

ScintillaAdapter::ScintillaAdapter()
    : widget_(scintilla_new()) {
    g_signal_connect(widget_, SCINTILLA_NOTIFY, G_CALLBACK(onNotification), this);
    g_signal_connect(widget_, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer userData) {
        auto* self = static_cast<ScintillaAdapter*>(userData);
        self->widget_ = nullptr;
        self->textArea_ = nullptr;
        self->ruledLinesHandler_ = 0;
    }), this);
    gtk_container_forall(GTK_CONTAINER(widget_), +[](GtkWidget* child, gpointer userData) {
        if (GTK_IS_DRAWING_AREA(child)) {
            static_cast<ScintillaAdapter*>(userData)->textArea_ = child;
        }
    }, this);

    send(SCI_SETCODEPAGE, SC_CP_UTF8);
    send(SCI_SETMARGINTYPEN, 0, SC_MARGIN_NUMBER);
    send(SCI_SETMARGINWIDTHN, 0, 0);
    send(SCI_SETMARGINSENSITIVEN, 0, 1);
    send(SCI_SETMARGINTYPEN, 1, SC_MARGIN_SYMBOL);
    send(SCI_SETMARGINMASKN, 1, 1 << 1);
    send(SCI_SETMARGINWIDTHN, 1, 0);
    send(SCI_SETMARGINWIDTHN, 2, 0);
    send(SCI_MARKERDEFINE, 1, SC_MARK_BACKGROUND);
    send(SCI_MARKERSETBACK, 1, 0x00A0FF);
    send(SCI_MARKERSETALPHA, 1, 60);
    send(SCI_SETTABWIDTH, 4);
    send(SCI_SETUSETABS, 0);
    send(SCI_SETTABINDENTS, 1);
    send(SCI_SETBACKSPACEUNINDENTS, 1);
    send(SCI_SETCARETPERIOD, 500);
    send(SCI_SETCARETWIDTH, 2);
    send(SCI_SETLAYOUTCACHE, SC_CACHE_PAGE);
    send(SCI_SETMODEVENTMASK, SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT | SC_PERFORMED_USER | SC_PERFORMED_UNDO | SC_PERFORMED_REDO);
}

ScintillaAdapter::~ScintillaAdapter() {
    if (widget_) {
        setRuledLines(false);
        g_signal_handlers_disconnect_by_data(widget_, this);
        if (g_object_is_floating(widget_)) {
            g_object_ref_sink(widget_);
            g_object_unref(widget_);
        }
        widget_ = nullptr;
    }
}

sptr_t ScintillaAdapter::send(unsigned int msg, uptr_t wParam, sptr_t lParam) const {
    return scintilla_send_message(SCINTILLA(widget_), msg, wParam, lParam);
}

void ScintillaAdapter::setText(std::string_view text, TextInstallTiming* timing) {
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::duration<double, std::milli>;
    const auto started = timing ? Clock::now() : Clock::time_point{};
    send(SCI_CLEARALL);
    double insertion = 0;
    if (!text.empty()) {
        const auto beforeInsertion = timing ? Clock::now() : Clock::time_point{};
        send(SCI_APPENDTEXT, static_cast<uptr_t>(text.size()), reinterpret_cast<sptr_t>(text.data()));
        if (timing) {
            insertion = Milliseconds(Clock::now() - beforeInsertion).count();
        }
    }
    send(SCI_EMPTYUNDOBUFFER);
    send(SCI_SETSAVEPOINT);
    if (getCurrentPos() != 0 || send(SCI_GETANCHOR) != 0) {
        send(SCI_SETEMPTYSELECTION, 0);
    }
    if (getFirstVisibleLine() != 0) {
        send(SCI_SETFIRSTVISIBLELINE, 0);
    }
    if (send(SCI_GETXOFFSET) != 0) {
        send(SCI_SETXOFFSET, 0);
    }
    updateLineNumberWidth();
    if (timing) {
        timing->insertionMs += insertion;
        timing->otherMessagesMs += Milliseconds(Clock::now() - started).count() - insertion;
    }
}

std::string ScintillaAdapter::getText() const {
    const auto len = static_cast<size_t>(send(SCI_GETLENGTH));
    if (len == 0) {
        return {};
    }
    std::string buffer(len + 1, '\0');
    send(SCI_GETTEXT, len + 1, reinterpret_cast<sptr_t>(buffer.data()));
    buffer.resize(len);
    return buffer;
}

size_t ScintillaAdapter::getLength() const {
    return static_cast<size_t>(send(SCI_GETLENGTH));
}

void ScintillaAdapter::setLineNumbers(bool show) {
    lineNumbersVisible_ = show;
    cachedDigits_ = -1;
    if (!show) {
        send(SCI_SETMARGINWIDTHN, 0, 0);
        return;
    }
    updateLineNumberWidth();
}

void ScintillaAdapter::updateLineNumberWidth() {
    if (!lineNumbersVisible_) {
        return;
    }
    const sptr_t lines = send(SCI_GETLINECOUNT);
    int digits = 1;
    sptr_t count = lines;
    while (count >= 10) {
        count /= 10;
        ++digits;
    }
    digits = std::max(digits, 2);

    if (digits == cachedDigits_) {
        return;
    }
    cachedDigits_ = digits;

    const std::string sample(static_cast<size_t>(digits), '9');

    const sptr_t pixelWidth = send(SCI_TEXTWIDTH, STYLE_LINENUMBER, reinterpret_cast<sptr_t>(sample.c_str()));
    send(SCI_SETMARGINWIDTHN, 0, pixelWidth + 4);
}

void ScintillaAdapter::setWordWrap(bool enable) {
    send(SCI_SETWRAPMODE, enable ? SC_WRAP_WORD : SC_WRAP_NONE);
}

void ScintillaAdapter::setRuledLines(bool show) {
    if (!textArea_ || show == (ruledLinesHandler_ != 0)) {
        return;
    }
    if (show) {
        // Runs after Scintilla has painted the text, so no vendored code needs patching.
        ruledLinesHandler_ = g_signal_connect_after(textArea_, "draw", G_CALLBACK(onDrawRuledLines), this);
    } else {
        g_signal_handler_disconnect(textArea_, ruledLinesHandler_);
        ruledLinesHandler_ = 0;
    }
    gtk_widget_queue_draw(textArea_);
}

gboolean ScintillaAdapter::onDrawRuledLines(GtkWidget* /*widget*/, cairo_t* cr, gpointer userData) {
    // Faint enough to guide the eye without competing with the text.
    constexpr double kRuleOpacity = 0.06;

    const auto* self = static_cast<const ScintillaAdapter*>(userData);
    GdkRectangle clip;
    if (!self->widget_ || !gdk_cairo_get_clip_rectangle(cr, &clip)) {
        return FALSE;
    }
    const sptr_t rowHeight = self->send(SCI_TEXTHEIGHT);
    if (rowHeight <= 0) {
        return FALSE;
    }

    // Keep the gutter clean: rules start where the text does.
    sptr_t textLeft = self->send(SCI_GETMARGINLEFT);
    const sptr_t margins = self->send(SCI_GETMARGINS);
    for (sptr_t i = 0; i < margins; ++i) {
        textLeft += self->send(SCI_GETMARGINWIDTHN, static_cast<uptr_t>(i));
    }
    const sptr_t left = std::max<sptr_t>(textLeft, clip.x);
    const sptr_t right = clip.x + clip.width;
    if (left >= right) {
        return FALSE;
    }

    // One rule per displayed row (wrapped rows included), carried on down the empty page like notebook paper.
    const sptr_t firstRow = std::max<sptr_t>(clip.y, 0) / rowHeight;
    const sptr_t endRow = (clip.y + clip.height + rowHeight - 1) / rowHeight;
    for (sptr_t row = firstRow; row < endRow; ++row) {
        cairo_rectangle(cr, static_cast<double>(left), static_cast<double>((row + 1) * rowHeight - 1),
                        static_cast<double>(right - left), 1.0);
    }

    // Derived from the text colour, so rules follow the light and dark themes.
    const sptr_t fore = self->send(SCI_STYLEGETFORE, STYLE_DEFAULT);
    cairo_set_source_rgba(cr, (fore & 0xFF) / 255.0, ((fore >> 8) & 0xFF) / 255.0,
                          ((fore >> 16) & 0xFF) / 255.0, kRuleOpacity);
    cairo_fill(cr);
    return FALSE;
}

void ScintillaAdapter::setTabWidth(int spaces) {
    send(SCI_SETTABWIDTH, spaces);
}

void ScintillaAdapter::setUseTabs(bool useTabs) {
    send(SCI_SETUSETABS, useTabs ? 1 : 0);
}

void ScintillaAdapter::setFont(const std::string& fontName, int sizePt) {
    send(SCI_STYLESETFONT, STYLE_DEFAULT, reinterpret_cast<sptr_t>(fontName.c_str()));
    send(SCI_STYLESETSIZE, STYLE_DEFAULT, sizePt);
    send(SCI_STYLESETFONT, STYLE_LINENUMBER, reinterpret_cast<sptr_t>(fontName.c_str()));
    send(SCI_STYLESETSIZE, STYLE_LINENUMBER, sizePt);
    cachedDigits_ = -1;
    updateLineNumberWidth();
}

void ScintillaAdapter::setEolMode(int eolMode) {
    send(SCI_SETEOLMODE, eolMode);
}

void ScintillaAdapter::undo() {
    send(SCI_UNDO);
}

void ScintillaAdapter::redo() {
    send(SCI_REDO);
}

bool ScintillaAdapter::canUndo() const {
    return send(SCI_CANUNDO) != 0;
}

bool ScintillaAdapter::canRedo() const {
    return send(SCI_CANREDO) != 0;
}

sptr_t ScintillaAdapter::getCurrentPos() const {
    return send(SCI_GETCURRENTPOS);
}

void ScintillaAdapter::setCurrentPos(sptr_t pos) {
    send(SCI_SETCURRENTPOS, pos);
    send(SCI_SETANCHOR, pos);
    send(SCI_SCROLLCARET);
}

sptr_t ScintillaAdapter::getFirstVisibleLine() const {
    return send(SCI_GETFIRSTVISIBLELINE);
}

void ScintillaAdapter::setFirstVisibleLine(sptr_t line) {
    const sptr_t current = send(SCI_GETFIRSTVISIBLELINE);
    send(SCI_LINESCROLL, 0, line - current);
}

void ScintillaAdapter::setNotificationCallback(NotificationCallback cb) {
    notificationCb_ = std::move(cb);
}

void ScintillaAdapter::onNotification([[maybe_unused]] GtkWidget* widget,
                                     [[maybe_unused]] gint id,
                                     SCNotification* scn,
                                     gpointer userData) {
    auto* self = static_cast<ScintillaAdapter*>(userData);
    if (!self || !scn) {
        return;
    }

    if (scn->nmhdr.code == SCN_MODIFIED) {
        if (scn->modificationType & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT)) {
            self->updateLineNumberWidth();
        }
    } else if (scn->nmhdr.code == SCN_ZOOM) {
        // Same digit count, but the digits themselves changed size.
        self->cachedDigits_ = -1;
        self->updateLineNumberWidth();
    }

    if (self->notificationCb_) {
        self->notificationCb_(scn);
    }
}

} // namespace notepadx
