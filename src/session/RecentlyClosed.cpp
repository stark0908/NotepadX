#include "session/RecentlyClosed.h"
#include "document/Document.h"
#include "platform/FileIO.h"

#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>

namespace notepadx {
namespace {

std::filesystem::path bodyDirectory(const std::filesystem::path& index) {
    return index.parent_path() / "closed-documents";
}

} // namespace

RecentlyClosed::RecentlyClosed(size_t maxEntries)
    : maxEntries_(maxEntries) {
}

void RecentlyClosed::push(ClosedTabEntry entry) {
    if (entry.closedTimestamp == 0) {
        entry.closedTimestamp = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    entries_.push_front(std::move(entry));
    while (entries_.size() > maxEntries_) {
        entries_.pop_back();
    }
}

bool RecentlyClosed::archive(ClosedTabEntry entry, const std::filesystem::path& filePath) {
    if (maxEntries_ == 0) {
        return false;
    }

    std::optional<ClosedTabEntry> evicted;
    if (entries_.size() == maxEntries_) {
        evicted.emplace(std::move(entries_.back()));
        entries_.pop_back();
    }
    push(std::move(entry));
    if (saveToFile(filePath)) {
        if (evicted) removeBody(*evicted);
        return true;
    }

    entries_.pop_front();
    if (evicted) {
        entries_.push_back(std::move(*evicted));
    }
    return false;
}

std::optional<ClosedTabEntry> RecentlyClosed::latest() const {
    if (entries_.empty()) {
        return std::nullopt;
    }
    ClosedTabEntry entry = entries_.front();
    if (!entry.bodyFile.empty()) {
        auto content = readFileBytes(bodyDirectory(historyPath_) / entry.bodyFile);
        if (!content) {
            return std::nullopt;
        }
        entry.content = std::move(*content);
    }
    return entry;
}

std::optional<ClosedTabEntry> RecentlyClosed::popLatest() {
    auto entry = latest();
    if (entry) {
        entries_.pop_front();
    }
    return entry;
}

bool RecentlyClosed::remove(const std::string& id, const std::filesystem::path& filePath) {
    const auto found = std::find_if(entries_.begin(), entries_.end(), [&](const ClosedTabEntry& entry) {
        return entry.id == id;
    });
    if (found == entries_.end()) {
        return true;
    }
    auto entry = std::move(*found);
    const auto next = entries_.erase(found);
    if (saveToFile(filePath)) {
        removeBody(entry);
        return true;
    }
    entries_.insert(next, std::move(entry));
    return false;
}

void RecentlyClosed::removeBody(const ClosedTabEntry& entry) const {
    if (!entry.bodyFile.empty()) {
        std::error_code error;
        std::filesystem::remove(bodyDirectory(historyPath_) / entry.bodyFile, error);
    }
}

bool RecentlyClosed::saveToFile(const std::filesystem::path& filePath) {
    std::error_code error;
    const auto bodies = bodyDirectory(filePath);
    std::filesystem::create_directories(bodies, error);
    if (error) {
        return false;
    }

    std::vector<std::pair<ClosedTabEntry*, std::string>> newBodies;
    auto discardNewBodies = [&] {
        for (const auto& [entry, body] : newBodies) {
            std::filesystem::remove(bodies / body, error);
        }
    };
    nlohmann::json jArray = nlohmann::json::array();
    try {
        for (auto& entry : entries_) {
            auto body = entry.bodyFile;
            if (body.empty() || historyPath_ != filePath) {
                const auto previous = !body.empty() ? readFileBytes(bodyDirectory(historyPath_) / body)
                                                    : std::optional<std::string>{};
                if (!body.empty() && !previous) {
                    discardNewBodies();
                    return false;
                }
                body = Document::generateUuid();
                newBodies.emplace_back(&entry, body);
                if (!writeFileAtomically(bodies / body, previous ? *previous : entry.content)) {
                    discardNewBodies();
                    return false;
                }
            }
            jArray.push_back({
                {"id", entry.id},
                {"title", entry.title},
                {"filePath", entry.filePath},
                {"cursorPosition", entry.cursorPosition},
                {"scrollLine", entry.scrollLine},
                {"body", body},
                {"closedTimestamp", entry.closedTimestamp}
            });
        }
        if (!writeFileAtomically(filePath, jArray.dump(2))) {
            discardNewBodies();
            return false;
        }
    } catch (const nlohmann::json::exception&) {
        discardNewBodies();
        return false;
    }
    historyPath_ = filePath;
    for (auto& [entry, body] : newBodies) {
        entry->bodyFile = std::move(body);
        entry->content = std::string{};
    }
    return true;
}

bool RecentlyClosed::loadFromFile(const std::filesystem::path& filePath) {
    entries_.clear();
    historyPath_ = filePath;
    std::ifstream in(filePath);
    if (!in.is_open()) {
        return false;
    }

    try {
        nlohmann::json j;
        in >> j;
        if (!j.is_array()) {
            return false;
        }

        for (const auto& item : j) {
            ClosedTabEntry e;
            e.id = item.value("id", "");
            e.title = item.value("title", "Untitled");
            e.filePath = item.value("filePath", "");
            e.cursorPosition = item.value("cursorPosition", int64_t{0});
            e.scrollLine = item.value("scrollLine", int64_t{0});
            e.content = item.value("content", "");
            e.closedTimestamp = item.value("closedTimestamp", int64_t{0});
            e.bodyFile = item.value("body", "");
            const std::filesystem::path body(e.bodyFile);
            if (!body.empty() && (body != body.filename() || body == "." || body == "..")) {
                entries_.clear();
                return false;
            }

            if (!e.id.empty()) {
                entries_.push_back(std::move(e));
                if (entries_.size() >= maxEntries_) {
                    break;
                }
            }
        }
        return true;
    } catch (...) {
        entries_.clear();
        return false;
    }
}

} // namespace notepadx
