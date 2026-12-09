#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wifi_maintenance_write_policy.h"
#include "wifi_maintenance_interface_policy.h"
#include "maintenance_write_routes.h"

namespace WifiMaintenanceHttpPreflight {

constexpr size_t kMaxHeaderBytes = 2048;
constexpr size_t kMaxMultipartBoundaryBytes = 70u;

enum class BodyEncoding : uint8_t {
    Other = 0,
    UrlEncoded,
    MultipartFormData,
};

// Fixed-size metadata copied from the admission pass. The WebServer parser
// must not be trusted to reconstruct either value through heap-backed String
// operations before the project-owned raw-body handler runs.
struct BodyInfo {
    size_t contentLength = 0;
    BodyEncoding encoding = BodyEncoding::Other;
    char multipartBoundary[kMaxMultipartBoundaryBytes + 1u]{};
    size_t multipartBoundaryLength = 0;
};

enum class Decision : uint8_t {
    NeedMoreHeaders,
    AllowFrameworkParsing,
    AllowBodyParsing,
    RejectForbidden,
    RejectRateLimited,
    RejectLengthRequired,
    RejectTooLarge,
    RejectMultipart,
    RejectBadRequest,
    RejectHeadersTooLarge,
};

inline char asciiLower(const char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline bool equalsIgnoreCase(const char* begin, const char* end, const char* expected) {
    if (!begin || !end || !expected) {
        return false;
    }
    while (begin < end && *expected != '\0') {
        if (asciiLower(*begin++) != asciiLower(*expected++)) {
            return false;
        }
    }
    return begin == end && *expected == '\0';
}

inline bool startsWithIgnoreCase(const char* begin, const char* end, const char* expected) {
    if (!begin || !end || !expected) {
        return false;
    }
    while (*expected != '\0') {
        if (begin == end || asciiLower(*begin++) != asciiLower(*expected++)) {
            return false;
        }
    }
    return true;
}

inline bool isBoundaryTokenByte(const char value) {
    return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') ||
           (value >= 'a' && value <= 'z') || value == '\'' || value == '(' || value == ')' ||
           value == '+' || value == '_' || value == ',' || value == '-' || value == '.' ||
           value == '/' || value == ':' || value == '=' || value == '?';
}

inline bool parseMultipartFormDataBoundary(const char* begin, const char* end,
                                           const char*& boundaryBegin, const char*& boundaryEnd) {
    constexpr char kMediaType[] = "multipart/form-data";
    constexpr char kBoundary[] = "boundary=";
    if (!startsWithIgnoreCase(begin, end, kMediaType)) {
        return false;
    }
    const char* cursor = begin + sizeof(kMediaType) - 1;
    while (cursor < end && (*cursor == ' ' || *cursor == '\t')) {
        ++cursor;
    }
    if (cursor == end || *cursor++ != ';') {
        return false;
    }
    while (cursor < end && (*cursor == ' ' || *cursor == '\t')) {
        ++cursor;
    }
    if (!startsWithIgnoreCase(cursor, end, kBoundary)) {
        return false;
    }
    cursor += sizeof(kBoundary) - 1;
    if (cursor == end) return false;
    if (*cursor == '"') {
        boundaryBegin = ++cursor;
        while (cursor < end && *cursor != '"') {
            if (!isBoundaryTokenByte(*cursor)) return false;
            ++cursor;
        }
        if (cursor == end || cursor == boundaryBegin || ++cursor != end) return false;
        boundaryEnd = cursor - 1;
    } else {
        boundaryBegin = cursor;
        while (cursor < end && isBoundaryTokenByte(*cursor)) ++cursor;
        boundaryEnd = cursor;
        if (boundaryBegin == boundaryEnd || cursor != end) return false;
    }
    return static_cast<size_t>(boundaryEnd - boundaryBegin) <= kMaxMultipartBoundaryBytes;
}

inline void trim(const char*& begin, const char*& end) {
    while (begin < end && (*begin == ' ' || *begin == '\t')) {
        ++begin;
    }
    while (end > begin && (end[-1] == ' ' || end[-1] == '\t')) {
        --end;
    }
}

inline const char* findBytes(const char* data, const size_t length, const char* needle, const size_t needleLength) {
    if (!data || !needle || needleLength == 0 || length < needleLength) {
        return nullptr;
    }
    for (size_t offset = 0; offset <= length - needleLength; ++offset) {
        size_t i = 0;
        while (i < needleLength && data[offset + i] == needle[i]) {
            ++i;
        }
        if (i == needleLength) {
            return data + offset;
        }
    }
    return nullptr;
}

inline bool isBodyMethod(const char* begin, const char* end) {
    return equalsIgnoreCase(begin, end, "POST") || equalsIgnoreCase(begin, end, "PUT") ||
           equalsIgnoreCase(begin, end, "PATCH") || equalsIgnoreCase(begin, end, "DELETE");
}

inline bool matchesHostAddress(const char* begin, const char* end, uint32_t ip) {
    if (!ip) return false;
    char address[16];
    const int length = snprintf(address, sizeof(address), "%u.%u.%u.%u",
                                unsigned(ip & 255), unsigned((ip >> 8) & 255),
                                unsigned((ip >> 16) & 255), unsigned(ip >> 24));
    return end - begin == length && memcmp(begin, address, length) == 0;
}

// Called only after preflight admits a complete header block.
inline bool allowsRequestHost(const char* headers, size_t size, bool write,
                              uint32_t localIp, uint32_t apIp, uint32_t staIp) {
    if (!WifiMaintenanceInterfacePolicy::allows(localIp, apIp, staIp)) return false;
    if (!write && localIp == apIp) return true; // captive portal probes
    const char* limit = findBytes(headers, size, "\r\n\r\n", 4);
    if (!limit) return false;
    const char* line = findBytes(headers, size_t(limit + 2 - headers), "\r\n", 2);
    if (!line) return false;
    bool found = false;
    for (line += 2; line < limit; ) {
        const char* end = findBytes(line, size_t(limit + 2 - line), "\r\n", 2);
        if (!end || *line == ' ' || *line == '\t') return false;
        const char* colon = findBytes(line, size_t(end - line), ":", 1);
        if (!colon || colon == line || colon[-1] == ' ' || colon[-1] == '\t') return false;
        if (equalsIgnoreCase(line, colon, "Host")) {
            const char* value = colon + 1;
            const char* last = end;
            trim(value, last);
            if (last - value >= 3 && memcmp(last - 3, ":80", 3) == 0) last -= 3;
            if (found || !(matchesHostAddress(value, last, apIp) || matchesHostAddress(value, last, staIp)))
                return false;
            found = true;
        }
        line = end + 2;
    }
    return found;
}

inline Decision applyWriteAdmission(const Decision decision, const bool admitted) {
    return decision == Decision::AllowBodyParsing && !admitted ? Decision::RejectRateLimited : decision;
}

inline Decision evaluate(const char* data, const size_t length, const bool maintenanceBootMode,
                         BodyInfo* const bodyInfo = nullptr) {
    if (bodyInfo) *bodyInfo = BodyInfo{};
    const char* const headersEnd = findBytes(data, length, "\r\n\r\n", 4);
    if (!headersEnd) {
        return length >= kMaxHeaderBytes ? Decision::RejectHeadersTooLarge : Decision::NeedMoreHeaders;
    }

    const char* const requestLineEnd = findBytes(data, static_cast<size_t>(headersEnd - data), "\r\n", 2);
    if (!requestLineEnd) {
        return Decision::RejectBadRequest;
    }
    const char* const methodEnd = findBytes(data, static_cast<size_t>(requestLineEnd - data), " ", 1);
    if (!methodEnd || methodEnd == data) {
        return Decision::RejectBadRequest;
    }
    if (!isBodyMethod(data, methodEnd)) {
        return Decision::AllowFrameworkParsing;
    }
    const char* const targetBegin = methodEnd + 1;
    const char* const targetEnd = findBytes(
        targetBegin, static_cast<size_t>(requestLineEnd - targetBegin), " ", 1);
    if (!targetEnd || targetEnd == targetBegin) {
        return Decision::RejectBadRequest;
    }
    const char* targetPathEnd = targetEnd;
    for (const char* cursor = targetBegin; cursor < targetEnd; ++cursor) {
        if (*cursor == '?') {
            targetPathEnd = cursor;
            break;
        }
    }
    const MaintenanceWriteRoutes::Route* route = MaintenanceWriteRoutes::find(targetBegin, targetPathEnd);
    const bool exactFormPath = route && route->bodyOnlyForm;
    const size_t bodyLimit = route ? route->maxBytes : MaintenanceWriteRoutes::kOrdinaryBodyBytes;
    // Exact form routes take all mutation parameters from the byte-preserved
    // body. Reject a query component so framework argument allocation cannot
    // silently drop a query-only optional field while the body still commits.
    if (targetPathEnd != targetEnd && exactFormPath) {
        return Decision::RejectBadRequest;
    }
    if (!maintenanceBootMode) {
        return Decision::RejectForbidden;
    }

    bool foundContentLength = false;
    bool foundRequestShape = false;
    bool foundContentType = false;
    size_t contentLength = 0;
    const char* contentTypeBegin = nullptr;
    const char* contentTypeEnd = nullptr;

    const char* line = requestLineEnd + 2;
    while (line < headersEnd) {
        // Include the first CRLF of the terminating CRLFCRLF so the final
        // header line has an in-range delimiter.
        const char* const lineEnd = findBytes(line, static_cast<size_t>((headersEnd + 2) - line), "\r\n", 2);
        if (!lineEnd) {
            return Decision::RejectBadRequest;
        }
        const char* const colon = findBytes(line, static_cast<size_t>(lineEnd - line), ":", 1);
        if (!colon) {
            return Decision::RejectBadRequest;
        }
        const char* nameBegin = line;
        const char* nameEnd = colon;
        const char* valueBegin = colon + 1;
        const char* valueEnd = lineEnd;
        trim(nameBegin, nameEnd);
        trim(valueBegin, valueEnd);

        if (equalsIgnoreCase(nameBegin, nameEnd, "Content-Length")) {
            if (foundContentLength || valueBegin == valueEnd) {
                return Decision::RejectBadRequest;
            }
            foundContentLength = true;
            for (const char* digit = valueBegin; digit < valueEnd; ++digit) {
                if (*digit < '0' || *digit > '9') {
                    return Decision::RejectBadRequest;
                }
                const size_t next = contentLength * 10u + static_cast<size_t>(*digit - '0');
                if (next < contentLength || next > bodyLimit) {
                    return Decision::RejectTooLarge;
                }
                contentLength = next;
            }
        } else if (equalsIgnoreCase(nameBegin, nameEnd, WifiMaintenanceWritePolicy::kRequestShapeHeader)) {
            if (foundRequestShape ||
                !equalsIgnoreCase(valueBegin, valueEnd, WifiMaintenanceWritePolicy::kRequestShapeValue)) {
                return Decision::RejectForbidden;
            }
            foundRequestShape = true;
        } else if (equalsIgnoreCase(nameBegin, nameEnd, "Content-Type")) {
            if (foundContentType) {
                return Decision::RejectBadRequest;
            }
            foundContentType = true;
            contentTypeBegin = valueBegin;
            contentTypeEnd = valueEnd;
        } else if (equalsIgnoreCase(nameBegin, nameEnd, "Transfer-Encoding")) {
            return Decision::RejectBadRequest;
        }
        line = lineEnd + 2;
    }

    if (!foundRequestShape) {
        return Decision::RejectForbidden;
    }
    if (!foundContentLength) {
        return Decision::RejectLengthRequired;
    }
    if (foundContentType && startsWithIgnoreCase(contentTypeBegin, contentTypeEnd, "multipart/")) {
        // Older installed or cached UIs use multipart for string-only forms.
        // Bound that compatibility path tightly because
        // pinned WebServer grows String form fields while parsing multipart.
        const char* boundaryBegin = nullptr;
        const char* boundaryEnd = nullptr;
        if (!equalsIgnoreCase(data, methodEnd, "POST") || (targetPathEnd != targetEnd || !route || !route->legacyMultipart) ||
            !parseMultipartFormDataBoundary(contentTypeBegin, contentTypeEnd, boundaryBegin, boundaryEnd)) {
            return Decision::RejectMultipart;
        }
        if (contentLength > MaintenanceWriteRoutes::kOrdinaryBodyBytes) {
            return Decision::RejectTooLarge;
        }
        if (bodyInfo && exactFormPath) {
            bodyInfo->encoding = BodyEncoding::MultipartFormData;
            bodyInfo->multipartBoundaryLength = static_cast<size_t>(boundaryEnd - boundaryBegin);
            for (size_t i = 0; i < bodyInfo->multipartBoundaryLength; ++i)
                bodyInfo->multipartBoundary[i] = boundaryBegin[i];
            bodyInfo->multipartBoundary[bodyInfo->multipartBoundaryLength] = '\0';
        }
    } else if (bodyInfo && exactFormPath) {
        bodyInfo->encoding = BodyEncoding::UrlEncoded;
    }
    if (bodyInfo) bodyInfo->contentLength = contentLength;
    return Decision::AllowBodyParsing;
}

} // namespace WifiMaintenanceHttpPreflight
