#include "document/DocumentManager.h"

#include <algorithm>
#include <charconv>
#include <filesystem>

namespace notepadx {
namespace {

int untitledSlot(const Document& doc) {
    constexpr std::string_view prefix = "Untitled ";
    std::string_view title = doc.title();
    if (!doc.isUnnamed() || !title.starts_with(prefix)) {
        return 0;
    }
    title.remove_prefix(prefix.size());
    int slot = 0;
    const auto parsed = std::from_chars(title.data(), title.data() + title.size(), slot);
    return parsed.ec == std::errc{} && parsed.ptr == title.data() + title.size() ? slot : 0;
}

} // namespace

std::unique_ptr<Document> DocumentManager::createUntitledDocument() {
    auto doc = std::make_unique<Document>();
    doc->setTitle("Untitled " + std::to_string(nextUntitledSlot_));
    return doc;
}

Document* DocumentManager::createUntitled() {
    return addDocument(createUntitledDocument());
}

Document* DocumentManager::addDocument(std::unique_ptr<Document> doc) {
    if (!doc || byId_.contains(doc->id()) || (!doc->isUnnamed() && byPath_.contains(doc->filePath()))) {
        return nullptr;
    }
    Document* ptr = doc.get();
    documents_.push_back(std::move(doc));
    byId_.emplace(ptr->id(), ptr);
    indexName(*ptr);
    activeDocument_ = ptr;
    return ptr;
}

Document* DocumentManager::findById(std::string_view id) const {
    const auto found = byId_.find(id);
    return found == byId_.end() ? nullptr : found->second;
}

Document* DocumentManager::findByPath(std::string_view path) const {
    const auto found = byPath_.find(path);
    return found == byPath_.end() ? nullptr : found->second;
}

std::unique_ptr<Document> DocumentManager::removeDocument(std::string_view id) {
    auto it = std::find_if(documents_.begin(), documents_.end(),
                           [&id](const auto& d) { return d->id() == id; });
    if (it == documents_.end()) {
        return nullptr;
    }

    std::unique_ptr<Document> removed = std::move(*it);
    documents_.erase(it);
    unindexName(*removed);
    byId_.erase(removed->id());

    if (activeDocument_ == removed.get()) {
        activeDocument_ = documents_.empty() ? nullptr : documents_.back().get();
    }
    return removed;
}

bool DocumentManager::setActiveDocument(std::string_view id) {
    Document* doc = findById(id);
    if (doc) {
        activeDocument_ = doc;
        return true;
    }
    return false;
}

int DocumentManager::indexOf(std::string_view id) const {
    for (size_t i = 0; i < documents_.size(); ++i) {
        if (documents_[i]->id() == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

Document* DocumentManager::at(size_t index) const {
    if (index < documents_.size()) {
        return documents_[index].get();
    }
    return nullptr;
}

void DocumentManager::indexName(Document& doc) {
    byTitle_[doc.title()].insert(&doc);
    if (!doc.isUnnamed()) {
        byPath_[doc.filePath()] = &doc;
    } else if (const int slot = untitledSlot(doc); slot > 0) {
        ++usedUntitledSlots_[slot];
        while (usedUntitledSlots_.contains(nextUntitledSlot_)) {
            ++nextUntitledSlot_;
        }
    }
}

void DocumentManager::unindexName(Document& doc) {
    const auto title = byTitle_.find(doc.title());
    title->second.erase(&doc);
    if (title->second.empty()) {
        byTitle_.erase(title);
    }
    if (!doc.isUnnamed()) {
        byPath_.erase(doc.filePath());
    } else if (const int slot = untitledSlot(doc); slot > 0) {
        const auto used = usedUntitledSlots_.find(slot);
        if (--used->second == 0) {
            usedUntitledSlots_.erase(used);
            nextUntitledSlot_ = std::min(nextUntitledSlot_, slot);
        }
    }
}

void DocumentManager::setDocumentPath(Document& doc, const std::string& path) {
    if (doc.filePath() != path) {
        unindexName(doc);
        doc.setFilePath(path);
        indexName(doc);
    }
}

const std::unordered_set<Document*>& DocumentManager::documentsWithTitle(std::string_view title) const {
    static const std::unordered_set<Document*> empty;
    const auto found = byTitle_.find(title);
    return found == byTitle_.end() ? empty : found->second;
}

std::string DocumentManager::displayName(const Document* doc) const {
    if (!doc) {
        return {};
    }
    std::string base = doc->title().empty() ? "Untitled" : doc->title();
    if (!doc->isUnnamed() && documentsWithTitle(doc->title()).size() > 1) {
        const auto parentName = std::filesystem::path(doc->filePath()).parent_path().filename().string();
        if (!parentName.empty()) {
            base += " (" + parentName + ")";
        }
    }
    return doc->isModified() ? "• " + base : base;
}

} // namespace notepadx
