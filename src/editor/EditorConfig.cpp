#include "editor/EditorConfig.h"

#include <pango/pangocairo.h>
#include <array>
#include <string_view>

namespace notepadx {

std::string EditorConfig::detectBestFont() {
    static const std::string bestFont = []() -> std::string {
        constexpr std::array<std::string_view, 4> preferredFonts = {
            "JetBrains Mono",
            "Fira Code",
            "Source Code Pro",
            "Monospace"
        };

        PangoFontMap* fontMap = pango_cairo_font_map_get_default();
        if (!fontMap) {
            return "Monospace";
        }

        PangoFontFamily** families = nullptr;
        int nFamilies = 0;
        pango_font_map_list_families(fontMap, &families, &nFamilies);

        size_t preferred = preferredFonts.size() - 1;
        for (int i = 0; i < nFamilies && preferred != 0; ++i) {
            const char* name = pango_font_family_get_name(families[i]);
            for (size_t j = 0; name && j < preferred; ++j) {
                if (preferredFonts[j] == name) {
                    preferred = j;
                    break;
                }
            }
        }
        g_free(families);
        return std::string(preferredFonts[preferred]);
    }();
    return bestFont;
}

EditorConfig EditorConfig::createDefault() {
    EditorConfig config;
    config.fontName = detectBestFont();
    return config;
}

} // namespace notepadx
