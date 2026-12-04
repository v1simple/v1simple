#pragma once

#include "Arduino.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

enum PreferenceType : uint8_t {
    PT_INVALID = 0,
    PT_I8,
    PT_U8,
    PT_I16,
    PT_U16,
    PT_I32,
    PT_U32,
    PT_I64,
    PT_U64,
    PT_STR,
    PT_BLOB,
    PT_BOOL,
};

namespace mock_preferences {

struct Entry {
    PreferenceType type = PT_INVALID;
    std::variant<int64_t, uint64_t, std::string, std::vector<uint8_t>, bool> value = int64_t{0};
};

using NamespaceStore = std::unordered_map<std::string, Entry>;
using Store = std::unordered_map<std::string, NamespaceStore>;

inline Store& store() {
    static Store g_store;
    return g_store;
}

// Called after a successful durable put so lifecycle tests can model a reset
// between the owner's writes without changing production control flow.
inline std::function<void(const char*)>& afterWrite() {
    static std::function<void(const char*)> g_observer;
    return g_observer;
}

// Erase and blob transitions are separate durability boundaries from scalar
// puts. Observers run after the retained store changes, before owner cleanup.
inline std::function<void(const char*, const char*, const char*)>& afterMutation() {
    static std::function<void(const char*, const char*, const char*)> observer;
    return observer;
}
inline std::string& failClearNamespace() {
    static std::string name;
    return name;
}

inline size_t& failedClearCalls() {
    static size_t count = 0;
    return count;
}

inline bool& failWrites() {
    static bool g_failWrites = false;
    return g_failWrites;
}

inline std::string& failWriteKey() {
    static std::string g_failWriteKey;
    return g_failWriteKey;
}

inline std::string& failBeginNamespace() {
    static std::string g_failBeginNamespace;
    return g_failBeginNamespace;
}

inline std::unordered_map<std::string, size_t>& failReadOnlyBeginCounts() {
    static std::unordered_map<std::string, size_t> counts;
    return counts;
}

inline void set_fail_read_only_begin_for_namespace(const char* name, size_t count) {
    if (name) failReadOnlyBeginCounts()[name] = count;
}

// Both Preferences and checked NVS opens share the same bounded storage fault.
inline bool readOnlyBeginFails(const char* name) {
    const auto it = failReadOnlyBeginCounts().find(name ? name : "");
    if (it == failReadOnlyBeginCounts().end() || it->second == 0) return false;
    --it->second;
    return true;
}

// A fault on the correctly typed NVS scalar read. Pinned Preferences::getType
// probes each type: every other type mismatches, so this error becomes PT_INVALID
// and isKey() reports false. Checked NVS readers receive the same error instead.
struct ScalarReadFault {
    PreferenceType type = PT_INVALID;
    int error = 0;
    size_t remaining = 0;
};
inline std::unordered_map<std::string, ScalarReadFault>& scalarReadFaults() {
    static std::unordered_map<std::string, ScalarReadFault> faults;
    return faults;
}
inline void set_scalar_read_fault(const char* ns, const char* key, PreferenceType type,
                                  int error, size_t count = 1) {
    scalarReadFaults()[std::string(ns) + '\x1f' + key] = {type, error, count};
}
inline int scalarReadError(const char* ns, const char* key, PreferenceType type) {
    const auto it = scalarReadFaults().find(std::string(ns) + '\x1f' + (key ? key : ""));
    if (it == scalarReadFaults().end() || !it->second.remaining || it->second.type != type) return 0;
    --it->second.remaining;
    return it->second.error;
}

inline bool& requireExistingNamespaceForRead() {
    static bool g_requireExistingNamespaceForRead = false;
    return g_requireExistingNamespaceForRead;
}

inline std::string& failStringReadKey() {
    static std::string g_failStringReadKey;
    return g_failStringReadKey;
}

inline std::unordered_map<std::string, size_t>& failWriteCountdowns() {
    static std::unordered_map<std::string, size_t> g_failWriteCountdowns;
    return g_failWriteCountdowns;
}

inline bool writesFailForKey(const char* key) {
    if (failWrites() || (key && !failWriteKey().empty() && failWriteKey() == key)) return true;
    if (!key) return false;
    const auto it = failWriteCountdowns().find(key);
    if (it == failWriteCountdowns().end() || --it->second != 0) return false;
    failWriteCountdowns().erase(it);
    return true;
}

// Total-entry quota across all namespaces (0 = unlimited). Models the shared
// NVS partition filling up: writes of NEW keys fail once the store holds
// `limit` entries; in-place updates of existing keys still succeed. Lets
// suites exercise the firmware's partial-fill guards (e.g. the nvsValid
// written-last sentinel) instead of only the blanket failWrites() switch.
inline size_t& entryLimit() {
    static size_t g_entryLimit = 0;
    return g_entryLimit;
}

inline std::unordered_map<std::string, size_t>& missingStringReadCounts() {
    static std::unordered_map<std::string, size_t> g_counts;
    return g_counts;
}

inline std::unordered_map<std::string, size_t>& stringReadCounts() {
    static std::unordered_map<std::string, size_t> g_counts;
    return g_counts;
}

inline std::unordered_map<std::string, size_t>& missingRemoveCounts() {
    static std::unordered_map<std::string, size_t> g_counts;
    return g_counts;
}

inline std::unordered_map<std::string, size_t>& readOnlyBeginCounts() {
    static std::unordered_map<std::string, size_t> g_counts;
    return g_counts;
}

inline void reset() {
    store().clear();
    afterWrite() = {};
    afterMutation() = {};
    failClearNamespace().clear();
    failedClearCalls() = 0;
    failWrites() = false;
    failWriteKey().clear();
    failBeginNamespace().clear();
    failReadOnlyBeginCounts().clear();
    scalarReadFaults().clear();
    requireExistingNamespaceForRead() = false;
    failStringReadKey().clear();
    failWriteCountdowns().clear();
    entryLimit() = 0;
    missingStringReadCounts().clear();
    stringReadCounts().clear();
    missingRemoveCounts().clear();
    readOnlyBeginCounts().clear();
}

inline void set_fail_writes(bool enabled) {
    failWrites() = enabled;
}

inline void set_fail_writes_for_key(const char* key) {
    failWriteKey() = key ? key : "";
}

// One-shot fault counting string/scalar puts and removals of this key from here.
inline void set_fail_write_for_key_on_call(const char* key, size_t call) {
    if (!key) return;
    if (call == 0) failWriteCountdowns().erase(key);
    else failWriteCountdowns()[key] = call;
}

inline void set_fail_begin_for_namespace(const char* name) {
    failBeginNamespace() = name ? name : "";
}

inline void set_require_existing_namespace_for_read(bool enabled) {
    requireExistingNamespaceForRead() = enabled;
}

inline void set_fail_string_read_for_key(const char* key) {
    failStringReadKey() = key ? key : "";
}

inline void set_entry_limit(size_t limit) {
    entryLimit() = limit;
}

inline size_t missingStringReadCount(const char* key) {
    const auto it = missingStringReadCounts().find(key ? key : "");
    return it == missingStringReadCounts().end() ? 0 : it->second;
}

inline size_t stringReadCount(const char* key) {
    const auto it = stringReadCounts().find(key ? key : "");
    return it == stringReadCounts().end() ? 0 : it->second;
}

inline size_t missingRemoveCount(const char* key) {
    const auto it = missingRemoveCounts().find(key ? key : "");
    return it == missingRemoveCounts().end() ? 0 : it->second;
}

inline size_t readOnlyBeginCount(const char* name) {
    const auto it = readOnlyBeginCounts().find(name ? name : "");
    return it == readOnlyBeginCounts().end() ? 0 : it->second;
}

inline NamespaceStore& ensureNamespace(const std::string& name) {
    return store()[name];
}

inline const NamespaceStore* findNamespace(const std::string& name) {
    const auto it = store().find(name);
    return it == store().end() ? nullptr : &it->second;
}

inline const Entry* find(const std::string& ns, const std::string& key) {
    const NamespaceStore* nsStore = findNamespace(ns);
    if (!nsStore) {
        return nullptr;
    }
    const auto it = nsStore->find(key);
    return it == nsStore->end() ? nullptr : &it->second;
}

inline bool namespaceHasKey(const char* ns, const char* key) {
    if (!ns || !key) {
        return false;
    }
    return find(ns, key) != nullptr;
}

inline size_t totalEntryCount() {
    size_t count = 0;
    for (const auto& ns : store()) {
        count += ns.second.size();
    }
    return count;
}

inline bool wouldExceedEntryLimit(const std::string& ns, const char* key) {
    const size_t limit = entryLimit();
    if (limit == 0 || !key) {
        return false;
    }
    if (find(ns, key) != nullptr) {
        return false;  // in-place update of an existing key
    }
    return totalEntryCount() >= limit;
}

inline String getString(const char* ns, const char* key, const char* defaultValue = "") {
    if (key && !failStringReadKey().empty() && failStringReadKey() == key) {
        return String(defaultValue ? defaultValue : "");
    }
    const Entry* entry = (ns && key) ? find(ns, key) : nullptr;
    if (!entry || entry->type != PT_STR) {
        return String(defaultValue ? defaultValue : "");
    }
    return String(std::get<std::string>(entry->value).c_str());
}

inline int64_t getSigned(const char* ns, const char* key, int64_t defaultValue = 0) {
    const Entry* entry = (ns && key) ? find(ns, key) : nullptr;
    if (!entry) {
        return defaultValue;
    }
    switch (entry->type) {
        case PT_I8:
        case PT_I16:
        case PT_I32:
        case PT_I64:
            return std::get<int64_t>(entry->value);
        case PT_U8:
        case PT_U16:
        case PT_U32:
        case PT_U64:
            return static_cast<int64_t>(std::get<uint64_t>(entry->value));
        case PT_BOOL:
            return std::get<bool>(entry->value) ? 1 : 0;
        default:
            return defaultValue;
    }
}

inline uint64_t getUnsigned(const char* ns, const char* key, uint64_t defaultValue = 0) {
    const Entry* entry = (ns && key) ? find(ns, key) : nullptr;
    if (!entry) {
        return defaultValue;
    }
    switch (entry->type) {
        case PT_I8:
        case PT_I16:
        case PT_I32:
        case PT_I64:
            return static_cast<uint64_t>(std::max<int64_t>(0, std::get<int64_t>(entry->value)));
        case PT_U8:
        case PT_U16:
        case PT_U32:
        case PT_U64:
            return std::get<uint64_t>(entry->value);
        case PT_BOOL:
            return std::get<bool>(entry->value) ? 1u : 0u;
        default:
            return defaultValue;
    }
}

inline std::vector<uint8_t> getBlob(const char* ns, const char* key) {
    const Entry* entry = (ns && key) ? find(ns, key) : nullptr;
    if (!entry || entry->type != PT_BLOB) {
        return {};
    }
    return std::get<std::vector<uint8_t>>(entry->value);
}

}  // namespace mock_preferences

class Preferences {
public:
    Preferences() = default;

    bool begin(const char* name, bool readOnly = false, const char* /*partition_label*/ = nullptr) {
        if (readOnly && name) {
            ++mock_preferences::readOnlyBeginCounts()[name];
        }
        if (!name || name[0] == '\0' ||
            (readOnly && mock_preferences::readOnlyBeginFails(name)) ||
            (!mock_preferences::failBeginNamespace().empty() &&
             mock_preferences::failBeginNamespace() == name) ||
            (readOnly && mock_preferences::requireExistingNamespaceForRead() &&
             mock_preferences::findNamespace(name) == nullptr)) {
            started_ = false;
            namespaceName_.clear();
            return false;
        }
        namespaceName_ = name;
        readOnly_ = readOnly;
        started_ = true;
        mock_preferences::ensureNamespace(namespaceName_);
        return true;
    }

    void end() {
        started_ = false;
        readOnly_ = false;
        namespaceName_.clear();
    }

    bool clear() {
        if (!started_ || readOnly_) {
            return false;
        }
        if (mock_preferences::failClearNamespace() == namespaceName_) {
            ++mock_preferences::failedClearCalls();
            return false;
        }
        mock_preferences::ensureNamespace(namespaceName_).clear();
        if (mock_preferences::afterMutation()) mock_preferences::afterMutation()("clear", namespaceName_.c_str(), "");
        return true;
    }

    bool remove(const char* key) {
        if (!started_ || readOnly_ || !key || mock_preferences::writesFailForKey(key)) {
            return false;
        }
        const bool removed = mock_preferences::ensureNamespace(namespaceName_).erase(key) > 0;
        if (!removed) {
            ++mock_preferences::missingRemoveCounts()[key];
        }
        if (removed && mock_preferences::afterMutation())
            mock_preferences::afterMutation()("remove", namespaceName_.c_str(), key);
        return removed;
    }

    bool isKey(const char* key) const {
        if (!started_ || !key) {
            return false;
        }
        return getType(key) != PT_INVALID;
    }

    PreferenceType getType(const char* key) const {
        const mock_preferences::Entry* entry =
            (started_ && key) ? mock_preferences::find(namespaceName_, key) : nullptr;
        if (!entry) return PT_INVALID;
        const PreferenceType type = entry->type == PT_BOOL ? PT_U8 : entry->type;
        if (mock_preferences::scalarReadError(namespaceName_.c_str(), key, type)) return PT_INVALID;
        return entry->type;
    }

    bool getBool(const char* key, bool defaultValue = false) const {
        const mock_preferences::Entry* entry =
            (started_ && key) ? mock_preferences::find(namespaceName_, key) : nullptr;
        if (!entry) {
            return defaultValue;
        }
        if (entry->type == PT_BOOL) {
            return std::get<bool>(entry->value);
        }
        if (entry->type == PT_STR || entry->type == PT_BLOB) {
            return defaultValue;
        }
        return mock_preferences::getUnsigned(namespaceName_.c_str(), key, defaultValue ? 1u : 0u) != 0;
    }

    int8_t getChar(const char* key, int8_t defaultValue = 0) const {
        return static_cast<int8_t>(mock_preferences::getSigned(namespaceName_.c_str(), key, defaultValue));
    }

    uint8_t getUChar(const char* key, uint8_t defaultValue = 0) const {
        if (mock_preferences::scalarReadError(namespaceName_.c_str(), key, PT_U8)) return defaultValue;
        return static_cast<uint8_t>(mock_preferences::getUnsigned(namespaceName_.c_str(), key, defaultValue));
    }

    int16_t getShort(const char* key, int16_t defaultValue = 0) const {
        return static_cast<int16_t>(mock_preferences::getSigned(namespaceName_.c_str(), key, defaultValue));
    }

    uint16_t getUShort(const char* key, uint16_t defaultValue = 0) const {
        return static_cast<uint16_t>(mock_preferences::getUnsigned(namespaceName_.c_str(), key, defaultValue));
    }

    int32_t getInt(const char* key, int32_t defaultValue = 0) const {
        return static_cast<int32_t>(mock_preferences::getSigned(namespaceName_.c_str(), key, defaultValue));
    }

    uint32_t getUInt(const char* key, uint32_t defaultValue = 0) const {
        if (mock_preferences::scalarReadError(namespaceName_.c_str(), key, PT_U32)) return defaultValue;
        return static_cast<uint32_t>(mock_preferences::getUnsigned(namespaceName_.c_str(), key, defaultValue));
    }

    long getLong(const char* key, long defaultValue = 0) const {
        return static_cast<long>(mock_preferences::getSigned(namespaceName_.c_str(), key, defaultValue));
    }

    unsigned long getULong(const char* key, unsigned long defaultValue = 0) const {
        return static_cast<unsigned long>(
            mock_preferences::getUnsigned(namespaceName_.c_str(), key, defaultValue));
    }

    int64_t getLong64(const char* key, int64_t defaultValue = 0) const {
        return mock_preferences::getSigned(namespaceName_.c_str(), key, defaultValue);
    }

    String getString(const char* key, const String& defaultValue = String()) const {
        if (started_ && key) {
            ++mock_preferences::stringReadCounts()[key];
        }
        if (started_ && key && !mock_preferences::namespaceHasKey(namespaceName_.c_str(), key)) {
            ++mock_preferences::missingStringReadCounts()[key];
        }
        return mock_preferences::getString(namespaceName_.c_str(), key, defaultValue.c_str());
    }

    size_t getStringLength(const char* key) const {
        if (!started_ || !key) return 0;
        const mock_preferences::Entry* entry = mock_preferences::find(namespaceName_, key);
        if (!entry || entry->type != PT_STR) return 0;
        return std::get<std::string>(entry->value).size() + 1u;
    }

    size_t getBytes(const char* key, void* buffer, size_t maxLen) const {
        if (!started_ || !key || !buffer) {
            return 0;
        }
        const std::vector<uint8_t> blob = mock_preferences::getBlob(namespaceName_.c_str(), key);
        const size_t copyLen = std::min(maxLen, blob.size());
        if (copyLen > 0) {
            std::memcpy(buffer, blob.data(), copyLen);
        }
        return copyLen;
    }

    size_t putBool(const char* key, bool value) {
        return storeScalar(key, PT_BOOL, value, 1);
    }

    size_t putChar(const char* key, int8_t value) {
        return storeScalar(key, PT_I8, static_cast<int64_t>(value), sizeof(value));
    }

    size_t putUChar(const char* key, uint8_t value) {
        return storeScalar(key, PT_U8, static_cast<uint64_t>(value), sizeof(value));
    }

    size_t putShort(const char* key, int16_t value) {
        return storeScalar(key, PT_I16, static_cast<int64_t>(value), sizeof(value));
    }

    size_t putUShort(const char* key, uint16_t value) {
        return storeScalar(key, PT_U16, static_cast<uint64_t>(value), sizeof(value));
    }

    size_t putInt(const char* key, int32_t value) {
        return storeScalar(key, PT_I32, static_cast<int64_t>(value), sizeof(value));
    }

    size_t putUInt(const char* key, uint32_t value) {
        return storeScalar(key, PT_U32, static_cast<uint64_t>(value), sizeof(value));
    }

    size_t putLong(const char* key, long value) {
        return storeScalar(key, PT_I32, static_cast<int64_t>(value), sizeof(value));
    }

    size_t putULong(const char* key, unsigned long value) {
        return storeScalar(key, PT_U32, static_cast<uint64_t>(value), sizeof(value));
    }

    size_t putLong64(const char* key, int64_t value) {
        return storeScalar(key, PT_I64, value, sizeof(value));
    }

    size_t putString(const char* key, const String& value) {
        return putString(key, value.c_str());
    }

    size_t putString(const char* key, const char* value) {
        if (!started_ || readOnly_ || !key || !value || mock_preferences::writesFailForKey(key) ||
            mock_preferences::wouldExceedEntryLimit(namespaceName_, key)) {
            return 0;
        }
        mock_preferences::Entry entry;
        entry.type = PT_STR;
        entry.value = std::string(value);
        mock_preferences::ensureNamespace(namespaceName_)[key] = std::move(entry);
        if (mock_preferences::afterWrite()) mock_preferences::afterWrite()(key);
        return std::strlen(value);
    }

    size_t putBytes(const char* key, const void* value, size_t len) {
        if (!started_ || readOnly_ || !key || (!value && len > 0) ||
            mock_preferences::writesFailForKey(key) ||
            mock_preferences::wouldExceedEntryLimit(namespaceName_, key)) {
            return 0;
        }
        mock_preferences::Entry entry;
        entry.type = PT_BLOB;
        const uint8_t* bytes = static_cast<const uint8_t*>(value);
        entry.value = std::vector<uint8_t>(bytes, bytes + len);
        mock_preferences::ensureNamespace(namespaceName_)[key] = std::move(entry);
        if (mock_preferences::afterMutation())
            mock_preferences::afterMutation()("blob", namespaceName_.c_str(), key);
        return len;
    }

private:
    template <typename Value>
    size_t storeScalar(const char* key, PreferenceType type, Value value, size_t writtenBytes) {
        if (!started_ || readOnly_ || !key || mock_preferences::writesFailForKey(key) ||
            mock_preferences::wouldExceedEntryLimit(namespaceName_, key)) {
            return 0;
        }
        mock_preferences::Entry entry;
        entry.type = type;
        entry.value = value;
        mock_preferences::ensureNamespace(namespaceName_)[key] = std::move(entry);
        if (mock_preferences::afterWrite()) mock_preferences::afterWrite()(key);
        return writtenBytes;
    }

    bool started_ = false;
    bool readOnly_ = false;
    std::string namespaceName_;
};
