#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace ysftp {

struct LocalStatInfo {
    bool exists = false;
    bool is_dir = false;
    bool is_regular = false;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;  // Unix epoch seconds
    std::uint32_t permissions = 0;
};

// Configures console UTF-8 output and ANSI escape processing where required (Windows).
void InitConsole();

// Returns true if stderr is attached to an interactive terminal.
bool IsStderrTty();

// Returns the current user's home directory, or empty string if unavailable.
std::string GetHomeDirectory();

// Converts between UTF-8 strings and std::filesystem::path consistently across OSes.
std::filesystem::path PathFromUtf8(absl::string_view utf8_path);
std::string PathToUtf8(const std::filesystem::path& path);

// Stats a local path in a single 64-bit OS call. Returns exists=false when the path does not
// exist, or an error status on permission/I/O failures.
absl::StatusOr<LocalStatInfo> StatLocalPath(absl::string_view utf8_path);

// Atomically replaces dst with src, overwriting dst if it already exists on all platforms.
absl::Status AtomicReplaceLocalFile(absl::string_view src_utf8, absl::string_view dst_utf8);

// Best-effort removal of a local file without throwing (safe in noexcept cleanup paths).
void RemoveLocalFileNoexcept(absl::string_view utf8_path) noexcept;

// Preserves local file modification time (Unix epoch seconds).
absl::Status SetLocalModTime(absl::string_view utf8_path, std::uint64_t mtime_sec);

// Preserves POSIX permission bits (no-op on Windows).
absl::Status SetLocalPermissions(absl::string_view utf8_path, std::uint32_t permissions);

// Formats a non-zero errno message in a thread-safe manner, falling back to "I/O error" when 0.
std::string FormatErrno(int err_num);

// Opens a local UTF-8 path via C stdio (_wfopen on Windows, fopen on POSIX).
// Returns nullptr and preserves errno on failure.
std::FILE* OpenLocalFile(absl::string_view utf8_path, const char* mode);

// Reads an entire local UTF-8 regular file into memory, reporting open/directory/read errors.
absl::StatusOr<std::string> ReadLocalFileToString(absl::string_view utf8_path);

}  // namespace ysftp
