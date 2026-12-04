#pragma once

#include "Arduino.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <limits>
#include <string>
#include <system_error>
#include <vector>
#include "ff.h"

#ifndef FILE_READ
#define FILE_READ "r"
#endif

#ifndef FILE_WRITE
#define FILE_WRITE "w"
#endif

#ifndef FILE_APPEND
#define FILE_APPEND "a"
#endif

namespace fs {
class FS;
enum class MockNameSemantics { Host, ByteSensitive, FatFs };
struct MockFileWrite {
    std::filesystem::path path;
    size_t requestedBytes;
};
}

namespace mock_fs_detail {

inline constexpr size_t kUnlimitedWriteBudget = std::numeric_limits<size_t>::max();
inline size_t g_new_file_write_budget = kUnlimitedWriteBudget;
inline std::vector<fs::MockFileWrite>* g_file_writes = nullptr;
inline std::string g_fail_next_read_path;
inline std::string g_fail_read_full_path;
inline std::string g_read_budget_full_path;
inline size_t g_read_budget_remaining = std::numeric_limits<size_t>::max();
inline std::string g_zero_size_full_path;
inline std::string g_fail_directory_entry_open;
inline std::string g_fail_next_remove_path;
inline std::string g_fail_next_remove_full_path;
inline std::string g_reset_after_remove_path;
// Target one participant without imposing a short-write budget on its peer.
inline std::string g_fail_write_full_path;
inline size_t g_failed_write_calls = 0;
inline std::function<void(const char*, const std::string&)> g_after_file_operation;
inline bool g_require_existing_write_parent = false;
inline bool g_exists_uses_read_open = false;

// Opt-in filesystem semantics must not depend on the CI host's case rules.
// Hex components retain exact bytes even on case-insensitive APFS.
inline std::string encodeName(const std::string& name) {
    const char* hex = "0123456789abcdef";
    std::string encoded = "~";
    for (unsigned char byte : name) {
        encoded += hex[byte >> 4];
        encoded += hex[byte & 15];
    }
    return encoded;
}

inline std::string decodeName(const std::string& name) {
    if (name.empty() || name[0] != '~' || name.size() % 2 == 0) return name;
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' :
                                        c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    std::string decoded;
    for (size_t index = 1; index < name.size(); index += 2) {
        const int high = digit(name[index]);
        const int low = digit(name[index + 1]);
        if (high < 0 || low < 0) return name;
        decoded += static_cast<char>((high << 4) | low);
    }
    return decoded;
}

inline std::vector<uint32_t> fatFsName(const std::string& name) {
    std::vector<uint32_t> folded;
    for (size_t index = 0; index < name.size();) {
        uint32_t point = static_cast<unsigned char>(name[index++]);
        unsigned remaining = 0;
        if (point >= 0xf0u) { point &= 7u; remaining = 3; }
        else if (point >= 0xe0u) { point &= 15u; remaining = 2; }
        else if (point >= 0xc0u) { point &= 31u; remaining = 1; }
        while (remaining > 0 && index < name.size()) {
            --remaining;
            point = (point << 6u) | (static_cast<unsigned char>(name[index++]) & 63u);
        }
        folded.push_back(ff_wtoupper(point));
    }
    return folded;
}

}  // namespace mock_fs_detail

enum SeekMode {
    SeekSet = 0,
    SeekCur = 1,
    SeekEnd = 2,
};

class File {
public:
    File() = default;

    explicit operator bool() const {
        return state_ && (state_->directory || state_->stream.is_open());
    }

    bool isDirectory() const {
        return state_ && state_->directory;
    }

    const char* name() const {
        return state_ ? state_->name.c_str() : "";
    }

    size_t size() const {
        if (!state_ || state_->directory) {
            return 0;
        }
        if (state_->path.string() == mock_fs_detail::g_zero_size_full_path) return 0;
        std::error_code ec;
        return std::filesystem::exists(state_->path, ec)
                   ? static_cast<size_t>(std::filesystem::file_size(state_->path, ec))
                   : 0u;
    }

    size_t write(const uint8_t* data, size_t length) {
        if (!state_ || state_->directory || !state_->writable || !state_->stream.is_open()) {
            return 0;
        }
        if (state_->path.string() == mock_fs_detail::g_fail_write_full_path) {
            ++mock_fs_detail::g_failed_write_calls;
            return 0;
        }
        if (mock_fs_detail::g_file_writes) {
            mock_fs_detail::g_file_writes->push_back({state_->path, length});
        }
        size_t bytesToWrite = length;
        if (state_->writeBudgetRemaining != mock_fs_detail::kUnlimitedWriteBudget) {
            if (state_->writeBudgetRemaining == 0) {
                return 0;
            }
            bytesToWrite = std::min(bytesToWrite, state_->writeBudgetRemaining);
        }
        state_->stream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(bytesToWrite));
        if (!state_->stream.good()) {
            return 0;
        }
        if (state_->writeBudgetRemaining != mock_fs_detail::kUnlimitedWriteBudget) {
            state_->writeBudgetRemaining -= bytesToWrite;
        }
        if (mock_fs_detail::g_after_file_operation) {
            // The host model retains completed writes; this is not a physical
            // controller/cache power-loss model. Flush before the reset hook.
            state_->stream.flush();
            mock_fs_detail::g_after_file_operation("write", state_->path.string());
        }
        return bytesToWrite;
    }

    size_t write(uint8_t byte) {
        return write(&byte, 1);
    }

    bool setBufferSize(size_t size) {
        return size > 0 && state_ && !state_->directory && state_->stream.is_open();
    }

    size_t read(uint8_t* buffer, size_t length) {
        if (!state_ || state_->directory || !state_->readable || !state_->stream.is_open()) {
            return 0;
        }
        if (state_->path.string() == mock_fs_detail::g_read_budget_full_path) {
            length = std::min(length, mock_fs_detail::g_read_budget_remaining);
            mock_fs_detail::g_read_budget_remaining -= length;
        }
        state_->stream.read(reinterpret_cast<char*>(buffer), static_cast<std::streamsize>(length));
        return static_cast<size_t>(state_->stream.gcount());
    }

    int read() {
        uint8_t byte = 0;
        return read(&byte, 1) == 1 ? static_cast<int>(byte) : -1;
    }

    int peek() {
        if (!state_ || state_->directory || !state_->readable || !state_->stream.is_open()) {
            return -1;
        }
        return state_->stream.peek();
    }

    int available() {
        if (!state_ || state_->directory || !state_->readable || !state_->stream.is_open()) {
            return 0;
        }
        // Arduino File::available() uses the same cached size as size().
        if (state_->path.string() == mock_fs_detail::g_zero_size_full_path) {
            return static_cast<int>(size() - position());
        }
        const std::streampos current = state_->stream.tellg();
        if (current < 0) {
            return 0;
        }
        state_->stream.seekg(0, std::ios::end);
        const std::streampos end = state_->stream.tellg();
        state_->stream.seekg(current);
        if (end < current) {
            return 0;
        }
        return static_cast<int>(end - current);
    }

    String readStringUntil(char terminator) {
        String result;
        while (available() > 0) {
            const int next = read();
            if (next < 0 || next == terminator) {
                break;
            }
            result += static_cast<char>(next);
        }
        return result;
    }

    bool seek(uint32_t pos, SeekMode mode = SeekSet) {
        if (!state_ || state_->directory || !state_->stream.is_open()) {
            return false;
        }

        std::ios_base::seekdir dir = std::ios::beg;
        if (mode == SeekCur) {
            dir = std::ios::cur;
        } else if (mode == SeekEnd) {
            dir = std::ios::end;
        }

        if (state_->readable) {
            state_->stream.seekg(static_cast<std::streamoff>(pos), dir);
        }
        if (state_->writable) {
            state_->stream.seekp(static_cast<std::streamoff>(pos), dir);
        }
        return state_->stream.good();
    }

    size_t position() const {
        if (!state_ || state_->directory || !state_->stream.is_open()) {
            return static_cast<size_t>(-1);
        }
        const std::streampos pos = state_->writable ? state_->stream.tellp() : state_->stream.tellg();
        return pos < 0 ? static_cast<size_t>(-1) : static_cast<size_t>(pos);
    }

    void flush() {
        if (state_ && !state_->directory && state_->stream.is_open()) {
            state_->stream.flush();
            if (state_->writable && mock_fs_detail::g_after_file_operation)
                mock_fs_detail::g_after_file_operation("flush", state_->path.string());
        }
    }

    size_t print(const char* str) {
        if (!str) return 0;
        const size_t len = std::strlen(str);
        return write(reinterpret_cast<const uint8_t*>(str), len);
    }

    size_t println(const char* str = "") {
        size_t n = print(str);
        n += print("\n");
        return n;
    }

    template<typename... Args>
    size_t printf(const char* fmt, Args... args) {
        char buf[256];
        int n = std::snprintf(buf, sizeof(buf), fmt, args...);
        if (n <= 0) return 0;
        return write(reinterpret_cast<const uint8_t*>(buf),
                     static_cast<size_t>(std::min(n, static_cast<int>(sizeof(buf) - 1))));
    }

    void close() {
        if (state_ && !state_->directory && state_->stream.is_open()) {
            state_->stream.close();
            if (state_->writable && mock_fs_detail::g_after_file_operation)
                mock_fs_detail::g_after_file_operation("close", state_->path.string());
        }
    }

    File openNextFile() {
        if (!state_ || !state_->directory || state_->dirIndex >= state_->dirEntries.size()) {
            return File();
        }
        const std::filesystem::path next = state_->dirEntries[state_->dirIndex++];
        // Arduino's openNextFile advances readdir before opening the child.
        // A failed child open is indistinguishable from EOF through that API.
        const std::string name = state_->encodedNames ? mock_fs_detail::decodeName(next.filename().string())
                                                     : next.filename().string();
        if (name == mock_fs_detail::g_fail_directory_entry_open) {
            mock_fs_detail::g_fail_directory_entry_open.clear();
            return File();
        }
        return openPath(next, FILE_READ, state_->encodedNames);
    }

private:
    struct State {
        std::filesystem::path path;
        std::fstream stream;
        bool readable = false;
        bool writable = false;
        bool directory = false;
        bool encodedNames = false;
        std::string name;
        std::vector<std::filesystem::path> dirEntries;
        size_t dirIndex = 0;
        size_t writeBudgetRemaining = mock_fs_detail::kUnlimitedWriteBudget;
    };

    explicit File(std::shared_ptr<State> state) : state_(std::move(state)) {}

    static File openPath(const std::filesystem::path& path, const char* mode, bool encodedNames = false) {
        std::error_code ec;
        auto state = std::make_shared<State>();
        state->path = path;
        state->encodedNames = encodedNames;
        state->name = encodedNames ? mock_fs_detail::decodeName(path.filename().string())
                                  : path.filename().string();

        if (std::filesystem::is_directory(path, ec)) {
            state->directory = true;
            for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
                state->dirEntries.push_back(entry.path());
            }
            std::sort(state->dirEntries.begin(), state->dirEntries.end());
            return File(state);
        }

        const std::string openMode = mode ? std::string(mode) : std::string(FILE_READ);
        const bool append = openMode.find('a') != std::string::npos;
        const bool truncate = openMode.find('w') != std::string::npos;
        const bool update = openMode.find('+') != std::string::npos;
        state->readable = (openMode.find('r') != std::string::npos) || update;
        state->writable = append || truncate || update;
        if (state->writable) {
            state->writeBudgetRemaining = mock_fs_detail::g_new_file_write_budget;
        }

        std::ios::openmode iosMode = std::ios::binary;
        if (state->readable) {
            iosMode |= std::ios::in;
        }
        if (state->writable) {
            iosMode |= std::ios::out;
        }
        if (truncate) {
            iosMode |= std::ios::trunc;
        }
        if (append) {
            iosMode |= std::ios::app;
        }

        if (state->writable && mock_fs_detail::g_require_existing_write_parent &&
            !std::filesystem::is_directory(path.parent_path(), ec)) {
            return File();
        }
        if (!mock_fs_detail::g_require_existing_write_parent) {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        state->stream.open(path, iosMode);
        if (!state->stream.is_open()) {
            return File();
        }
        return File(state);
    }

    std::shared_ptr<State> state_;

    friend class fs::FS;
};

namespace fs {

struct MockRenameState {
    size_t renameCalls = 0;
    size_t failOnCall = 0;
    size_t failOnCallAlso = 0;
    size_t resetAfterCall = 0;
    std::string resetAfterTarget;
    void (*afterRename)(const char* from, const char* to) = nullptr;
};

// A reset occurs after the rename persisted, so the caller cannot execute its
// ordinary returned-error rollback. Fresh owners then consume the real layout.
struct SimulatedReset {};

inline MockRenameState g_mock_fs_rename_state{};

inline void mock_reset_fs_rename_state() {
    g_mock_fs_rename_state = MockRenameState{};
}

inline void mock_fail_next_rename() {
    g_mock_fs_rename_state.failOnCall = g_mock_fs_rename_state.renameCalls + 1;
}

inline void mock_fail_rename_on_call(size_t callNumber) {
    g_mock_fs_rename_state.failOnCall = callNumber;
}

inline void mock_fail_rename_on_calls(size_t first, size_t second) {
    g_mock_fs_rename_state.failOnCall = first;
    g_mock_fs_rename_state.failOnCallAlso = second;
}

inline void mock_reset_after_rename_on_call(size_t callNumber) {
    g_mock_fs_rename_state.resetAfterCall = callNumber;
}

inline void mock_reset_after_rename_to(const char* fullPath) {
    g_mock_fs_rename_state.resetAfterTarget = fullPath ? fullPath : "";
}

inline void mock_reset_fs_write_budget() {
    mock_fs_detail::g_new_file_write_budget = mock_fs_detail::kUnlimitedWriteBudget;
}

inline void mock_capture_file_writes(std::vector<MockFileWrite>* writes) {
    mock_fs_detail::g_file_writes = writes;
}

inline void mock_set_fs_write_budget(size_t bytes) {
    mock_fs_detail::g_new_file_write_budget = bytes;
}

inline void mock_fail_next_read_open(const char* path) {
    mock_fs_detail::g_fail_next_read_path = path ? path : "";
}

// Keep the fault active across existence probes and repeated recovery reads,
// and distinguish the same virtual path on SD from its LittleFS mirror.
inline void mock_fail_read_opens_for_full_path(const char* path) {
    mock_fs_detail::g_fail_read_full_path = path ? path : "";
}

// Stop or shorten a read independently of the file's readable metadata.
inline void mock_set_read_budget_for_full_path(const char* path, size_t bytes) {
    mock_fs_detail::g_read_budget_full_path = path ? path : "";
    mock_fs_detail::g_read_budget_remaining = bytes;
}

inline void mock_fail_next_directory_entry_open(const char* filename) {
    mock_fs_detail::g_fail_directory_entry_open = filename ? filename : "";
}

inline void mock_reset_fs_open_state() {
    mock_fs_detail::g_file_writes = nullptr;
    mock_fs_detail::g_fail_write_full_path.clear();
    mock_fs_detail::g_failed_write_calls = 0;
    mock_fs_detail::g_after_file_operation = {};
    mock_fs_detail::g_fail_next_read_path.clear();
    mock_fs_detail::g_fail_read_full_path.clear();
    mock_fs_detail::g_read_budget_full_path.clear();
    mock_fs_detail::g_read_budget_remaining = std::numeric_limits<size_t>::max();
    mock_fs_detail::g_zero_size_full_path.clear();
    mock_fs_detail::g_fail_directory_entry_open.clear();
    mock_fs_detail::g_require_existing_write_parent = false;
    mock_fs_detail::g_exists_uses_read_open = false;
}

// The target VFS can open a read handle but leave its cached size at zero if
// fstat fails. A separate stat probe can still report the actual metadata.
inline void mock_zero_file_size_for_full_path(const char* path) {
    mock_fs_detail::g_zero_size_full_path = path ? path : "";
}

inline void mock_exists_uses_read_open(bool enabled) {
    mock_fs_detail::g_exists_uses_read_open = enabled;
}

inline void mock_require_existing_write_parent(bool enabled) {
    mock_fs_detail::g_require_existing_write_parent = enabled;
}

inline void mock_fail_next_remove(const char* path) {
    mock_fs_detail::g_fail_next_remove_path = path ? path : "";
}

inline void mock_fail_next_remove_for_full_path(const char* path) {
    mock_fs_detail::g_fail_next_remove_full_path = path ? path : "";
}

inline void mock_reset_fs_remove_state() {
    mock_fs_detail::g_fail_next_remove_full_path.clear();
    mock_fs_detail::g_fail_next_remove_path.clear();
    mock_fs_detail::g_reset_after_remove_path.clear();
}

inline void mock_reset_after_remove(const char* path) {
    mock_fs_detail::g_reset_after_remove_path = path ? path : "";
}

class FS {
public:
    FS()
        : root_(std::filesystem::temp_directory_path() / "codex_fs_mock") {
        std::error_code ec;
        std::filesystem::create_directories(root_, ec);
    }

    explicit FS(const std::filesystem::path& root, MockNameSemantics semantics = MockNameSemantics::Host)
        : root_(root), nameSemantics_(semantics) {
        std::error_code ec;
        std::filesystem::create_directories(root_, ec);
    }

    const char* mountpoint() { return root_.c_str(); }

    bool mockEncodedNames() const { return nameSemantics_ != MockNameSemantics::Host; }
    std::filesystem::path mockResolve(const char* path) const { return resolve(path); }
    std::string mockDirectoryName(const char* name) const {
        return mockEncodedNames() ? mock_fs_detail::decodeName(name) : std::string(name);
    }

    File open(const char* path, const char* mode = FILE_READ, bool /*create*/ = false) {
        if (path && mode && std::string(mode) == FILE_READ &&
            resolve(path).string() == mock_fs_detail::g_fail_read_full_path) {
            return File();
        }
        if (path && mode && std::string(mode) == FILE_READ &&
            mock_fs_detail::g_fail_next_read_path == path) {
            mock_fs_detail::g_fail_next_read_path.clear();
            return File();
        }
        return File::openPath(resolve(path), mode, mockEncodedNames());
    }

    File open(const String& path, const char* mode = FILE_READ, bool create = false) {
        return open(path.c_str(), mode, create);
    }

    bool exists(const char* path) {
        if (mock_fs_detail::g_exists_uses_read_open) {
            File file = open(path, FILE_READ);
            const bool present = static_cast<bool>(file);
            file.close();
            return present;
        }
        std::error_code ec;
        return std::filesystem::exists(resolve(path), ec);
    }

    bool exists(const String& path) {
        return exists(path.c_str());
    }

    bool remove(const char* path) {
        if (path && resolve(path).string() == mock_fs_detail::g_fail_next_remove_full_path) {
            mock_fs_detail::g_fail_next_remove_full_path.clear();
            if (mock_fs_detail::g_after_file_operation)
                mock_fs_detail::g_after_file_operation("remove_failed", resolve(path).string());
            return false;
        }
        if (path && mock_fs_detail::g_fail_next_remove_path == path) {
            mock_fs_detail::g_fail_next_remove_path.clear();
            return false;
        }
        std::error_code ec;
        const bool removed = std::filesystem::remove_all(resolve(path), ec) > 0;
        if (removed && path && mock_fs_detail::g_reset_after_remove_path == path) {
            mock_fs_detail::g_reset_after_remove_path.clear();
            throw SimulatedReset{};
        }
        return removed;
    }

    bool remove(const String& path) {
        return remove(path.c_str());
    }

    bool rename(const char* from, const char* to) {
        g_mock_fs_rename_state.renameCalls++;
        if (g_mock_fs_rename_state.failOnCall != 0 &&
            g_mock_fs_rename_state.renameCalls == g_mock_fs_rename_state.failOnCall) {
            g_mock_fs_rename_state.failOnCall = 0;
            return false;
        }
        if (g_mock_fs_rename_state.failOnCallAlso != 0 &&
            g_mock_fs_rename_state.renameCalls == g_mock_fs_rename_state.failOnCallAlso) {
            g_mock_fs_rename_state.failOnCallAlso = 0;
            return false;
        }
        std::error_code ec;
        const std::filesystem::path target = resolve(to);
        std::filesystem::create_directories(target.parent_path(), ec);
        std::filesystem::rename(resolve(from), target, ec);
        if (!ec && g_mock_fs_rename_state.afterRename) {
            g_mock_fs_rename_state.afterRename(from, to);
        }
        if (!ec && ((g_mock_fs_rename_state.resetAfterCall != 0 &&
                     g_mock_fs_rename_state.renameCalls == g_mock_fs_rename_state.resetAfterCall) ||
                    target.string() == g_mock_fs_rename_state.resetAfterTarget)) {
            g_mock_fs_rename_state.resetAfterCall = 0;
            g_mock_fs_rename_state.resetAfterTarget.clear();
            throw SimulatedReset{};
        }
        return !ec;
    }

    bool rename(const String& from, const String& to) {
        return rename(from.c_str(), to.c_str());
    }

    bool mkdir(const char* path) {
        std::error_code ec;
        return std::filesystem::create_directories(resolve(path), ec) || !ec;
    }

    bool mkdir(const String& path) {
        return mkdir(path.c_str());
    }

private:
    std::filesystem::path resolve(const char* path) const {
        if (!path || path[0] == '\0') {
            return root_;
        }
        std::filesystem::path relative(path);
        if (relative.is_absolute()) {
            relative = relative.relative_path();
        }
        if (!mockEncodedNames()) return root_ / relative;
        std::filesystem::path result = root_;
        for (const auto& component : relative) {
            const std::string name = component.string();
            if (name == "." || name == "..") { result /= component; continue; }
            std::filesystem::path selected = mock_fs_detail::encodeName(name);
            if (nameSemantics_ == MockNameSemantics::FatFs) {
                std::error_code error;
                const auto key = mock_fs_detail::fatFsName(name);
                for (const auto& entry : std::filesystem::directory_iterator(result, error)) {
                    if (mock_fs_detail::fatFsName(mock_fs_detail::decodeName(entry.path().filename().string())) == key) {
                        selected = entry.path().filename();
                        break;
                    }
                }
            }
            result /= selected;
        }
        return result;
    }

    std::filesystem::path root_;
    MockNameSemantics nameSemantics_ = MockNameSemantics::Host;
};

}  // namespace fs
