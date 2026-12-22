#include "config/Settings.h"
#include "platform/FileIO.h"

#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>

namespace notepadx {

Settings::Settings() {
    config_.fontName.clear();
}

const EditorConfig& Settings::editorConfig() const {
    if (config_.fontName.empty()) {
        config_.fontName = EditorConfig::detectBestFont();
    }
    return config_;
}

std::filesystem::path Settings::defaultSettingsFile() {
    const char* xdgConfig = std::getenv("XDG_CONFIG_HOME");
    std::filesystem::path basePath;
    if (xdgConfig && *xdgConfig) {
        basePath = std::filesystem::path(xdgConfig) / "NotepadX";
    } else {
        const char* home = std::getenv("HOME");
        if (home && *home) {
            basePath = std::filesystem::path(home) / ".config" / "NotepadX";
        } else {
            basePath = std::filesystem::current_path() / ".notepadx";
        }
    }
    return basePath / "settings.json";
}

bool Settings::addRecentFile(const std::string& path) {
    if (path.empty() || (!recentFiles_.empty() && recentFiles_.front() == path)) {
        return false;
    }
    // Remove if already present (to move to front)
    auto it = std::remove(recentFiles_.begin(), recentFiles_.end(), path);
    recentFiles_.erase(it, recentFiles_.end());
    recentFiles_.insert(recentFiles_.begin(), path);
    if (recentFiles_.size() > 10) {
        recentFiles_.resize(10);
    }
    return true;
}

bool Settings::saveToFile(const std::filesystem::path& filePath) const {
    nlohmann::json j = {
        {"fontName", fontName()},
        {"fontSizePt", config_.fontSizePt},
        {"tabWidth", config_.tabWidth},
        {"useTabs", config_.useTabs},
        {"showLineNumbers", config_.showLineNumbers},
        {"wordWrap", config_.wordWrap},
        {"ruledLines", config_.ruledLines},
        {"eolMode", config_.eolMode},
        {"theme", theme_},
        {"recentFiles", recentFiles_}
    };

    std::error_code ec;
    std::filesystem::create_directories(filePath.parent_path(), ec);

    try {
        return writeFileAtomically(filePath, j.dump(2));
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

bool Settings::loadFromFile(const std::filesystem::path& filePath) {
    std::ifstream in(filePath);
    if (!in.is_open()) {
        return false;
    }

    try {
        nlohmann::json j;
        in >> j;

        config_.fontName = j.value("fontName", config_.fontName);
        config_.fontSizePt = j.value("fontSizePt", config_.fontSizePt);
        config_.tabWidth = j.value("tabWidth", config_.tabWidth);
        config_.useTabs = j.value("useTabs", config_.useTabs);
        config_.showLineNumbers = j.value("showLineNumbers", config_.showLineNumbers);
        config_.wordWrap = j.value("wordWrap", config_.wordWrap);
        config_.ruledLines = j.value("ruledLines", config_.ruledLines);
        config_.eolMode = j.value("eolMode", config_.eolMode);
        theme_ = j.value("theme", theme_);
        if (j.contains("recentFiles") && j["recentFiles"].is_array()) {
            recentFiles_ = j["recentFiles"].get<std::vector<std::string>>();
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace notepadx
