#include "document/DocumentStore.h"
#include "platform/FileIO.h"

#include <cstdlib>

namespace notepadx {
namespace {

bool validStorageId(std::string_view id) {
    return !id.empty() && id != "." && id != ".." && id.find('/') == std::string_view::npos &&
           id.find('\0') == std::string_view::npos;
}

bool isDocumentUuid(std::string_view id) {
    if (id.size() != 36) {
        return false;
    }
    for (size_t i = 0; i < id.size(); ++i) {
        const char ch = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-') return false;
        } else if (!((ch >= 'a' && ch <= 'f') || (ch >= '0' && ch <= '9'))) {
            return false;
        }
    }
    return true;
}

} // namespace

std::filesystem::path DocumentStore::defaultStorageDir() {
    const char* xdgData = std::getenv("XDG_DATA_HOME");
    std::filesystem::path basePath;
    if (xdgData && *xdgData) {
        basePath = std::filesystem::path(xdgData) / "NotepadX";
    } else {
        const char* home = std::getenv("HOME");
        if (home && *home) {
            basePath = std::filesystem::path(home) / ".local" / "share" / "NotepadX";
        } else {
            basePath = std::filesystem::current_path() / ".notepadx";
        }
    }
    return basePath / "documents";
}

DocumentStore::DocumentStore(std::filesystem::path storageDir)
    : storageDir_(std::move(storageDir)) {
}

std::filesystem::path DocumentStore::documentPath(const std::string& id) const {
    return storageDir_ / id;
}

void DocumentStore::ensureDirectoryExists() const {
    std::error_code ec;
    std::filesystem::create_directories(storageDir_, ec);
}

bool DocumentStore::saveDocumentContent(const std::string& id, std::string_view content) const {
    if (!validStorageId(id)) {
        return false;
    }
    ensureDirectoryExists();

    return writeFileAtomically(documentPath(id), content);
}

std::optional<std::string> DocumentStore::loadDocumentContent(const std::string& id) const {
    return validStorageId(id) ? readFileBytes(documentPath(id)) : std::nullopt;
}

bool DocumentStore::hasDocumentContent(const std::string& id) const {
    std::error_code ec;
    return validStorageId(id) && std::filesystem::is_regular_file(documentPath(id), ec);
}

bool DocumentStore::deleteDocumentContent(const std::string& id) const {
    std::error_code ec;
    return validStorageId(id) && std::filesystem::remove(documentPath(id), ec);
}

std::vector<std::string> DocumentStore::recoveryIds() const {
    std::vector<std::string> ids;
    std::error_code error;
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator entry(storageDir_, error); !error && entry != end; entry.increment(error)) {
        auto id = entry->path().filename().string();
        std::error_code typeError;
        if (isDocumentUuid(id) && entry->symlink_status(typeError).type() == std::filesystem::file_type::regular) {
            ids.push_back(std::move(id));
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

} // namespace notepadx
