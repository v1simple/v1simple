#pragma once

#include <optional>

namespace WifiStaticPathGuard {

bool isSafe(const char* path);

struct StaticFile {
    const char* path;
    const char* contentType;
    bool audio = false;
};

// Non-page paths borrow the request URI for the duration of the response.
std::optional<StaticFile> resolve(const char* uri);

} // namespace WifiStaticPathGuard
