#include "wifi_static_path_guard.h"

#include <cstddef>
#include <cstring>

namespace WifiStaticPathGuard {

namespace {

bool startsWith(const char* path, const char* prefix) {
    return path != nullptr && std::strncmp(path, prefix, std::strlen(prefix)) == 0;
}

bool endsWith(const char* path, const char* suffix) {
    if (path == nullptr || suffix == nullptr) {
        return false;
    }

    const size_t pathLen = std::strlen(path);
    const size_t suffixLen = std::strlen(suffix);
    return pathLen >= suffixLen && std::strncmp(path + pathLen - suffixLen, suffix, suffixLen) == 0;
}

bool hasNestedPathAfterPrefix(const char* path, const char* prefix) {
    const char* rest = path + std::strlen(prefix);
    return std::strchr(rest, '/') != nullptr;
}

bool isAllowedSingleFileAsset(const char* path, const char* prefix, const char* suffix) {
    return startsWith(path, prefix) && !hasNestedPathAfterPrefix(path, prefix) && endsWith(path, suffix);
}

} // namespace

bool isSafe(const char* path) {
    if (path == nullptr || path[0] != '/') {
        return false;
    }

    const char* segmentStart = path + 1;
    for (const char* cursor = path + 1;; ++cursor) {
        const char ch = *cursor;
        if (ch == '\\') {
            return false;
        }

        if (ch == '/' || ch == '\0') {
            const size_t segmentLen = static_cast<size_t>(cursor - segmentStart);
            if (segmentLen == 2 && segmentStart[0] == '.' && segmentStart[1] == '.') {
                return false;
            }
            if (ch == '\0') {
                break;
            }
            segmentStart = cursor + 1;
        }
    }

    return true;
}

std::optional<StaticFile> resolve(const char* uri) {
    if (!isSafe(uri)) return std::nullopt;

    static constexpr struct Page {
        const char* alias;
        const char* html;
    } pages[] = {
#define WEB_PRODUCT_PAGE(stem, alias, html) {alias, html},
#include "web_product_pages.def"
#undef WEB_PRODUCT_PAGE
    };
    for (const Page& page : pages) {
        if (std::strcmp(uri, page.alias) == 0 || std::strcmp(uri, page.html) == 0) {
            return StaticFile{page.html, "text/html"};
        }
    }

    if (std::strcmp(uri, "/_app/env.js") == 0 || std::strcmp(uri, "/_app/version.json") == 0 ||
        startsWith(uri, "/_app/immutable/")) {
        if (endsWith(uri, ".js")) return StaticFile{uri, "application/javascript"};
        if (endsWith(uri, ".css")) return StaticFile{uri, "text/css"};
        if (endsWith(uri, ".json")) return StaticFile{uri, "application/json"};
        return StaticFile{uri, "application/octet-stream"};
    }
    if (isAllowedSingleFileAsset(uri, "/branding/", ".png")) return StaticFile{uri, "image/png"};
    if (isAllowedSingleFileAsset(uri, "/audio/", ".mul")) return StaticFile{uri, "application/octet-stream", true};
    return std::nullopt;
}

} // namespace WifiStaticPathGuard
