#pragma once

#include "document/Document.h"

#include <memory>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace notepadx {

class DocumentManager {
public:
    DocumentManager() = default;
    ~DocumentManager() = default;

    DocumentManager(const DocumentManager&) = delete;
    DocumentManager& operator=(const DocumentManager&) = delete;

    DocumentManager(DocumentManager&&) noexcept = default;
    DocumentManager& operator=(DocumentManager&&) noexcept = default;

    Document* createUntitled();
    std::unique_ptr<Document> createUntitledDocument();
    Document* addDocument(std::unique_ptr<Document> doc);
    void setDocumentPath(Document& doc, const std::string& path);

    [[nodiscard]] Document* findById(std::string_view id) const;
    [[nodiscard]] Document* findByPath(std::string_view path) const;

    std::unique_ptr<Document> removeDocument(std::string_view id);

    [[nodiscard]] size_t count() const noexcept { return documents_.size(); }
    [[nodiscard]] bool empty() const noexcept { return documents_.empty(); }

    [[nodiscard]] const std::vector<std::unique_ptr<Document>>& documents() const noexcept {
        return documents_;
    }

    [[nodiscard]] Document* activeDocument() const noexcept { return activeDocument_; }
    void setActiveDocument(Document* doc) noexcept { activeDocument_ = doc; }
    bool setActiveDocument(std::string_view id);

    [[nodiscard]] int indexOf(std::string_view id) const;
    [[nodiscard]] Document* at(size_t index) const;

    [[nodiscard]] std::string displayName(const Document* doc) const;
    [[nodiscard]] const std::unordered_set<Document*>& documentsWithTitle(std::string_view title) const;

private:
    struct StringHash {
        using is_transparent = void;
        size_t operator()(std::string_view text) const noexcept { return std::hash<std::string_view>{}(text); }
    };
    template<typename Value>
    using DocumentIndex = std::unordered_map<std::string, Value, StringHash, std::equal_to<>>;

    void indexName(Document& doc);
    void unindexName(Document& doc);

    std::vector<std::unique_ptr<Document>> documents_;
    DocumentIndex<Document*> byId_;
    DocumentIndex<Document*> byPath_;
    DocumentIndex<std::unordered_set<Document*>> byTitle_;
    std::unordered_map<int, size_t> usedUntitledSlots_;
    Document* activeDocument_{nullptr};
    int nextUntitledSlot_{1};
};

} // namespace notepadx
