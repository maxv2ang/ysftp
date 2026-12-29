#include "ysftp/util/platform.h"

#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#include <sys/utime.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <system_error>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"

namespace ysftp {

namespace {

absl::Status StatusFromOpenErrno(absl::string_view utf8_path, int err) {
    if (err == ENOENT || err == ENOTDIR) {
        return absl::NotFoundError(
            absl::StrCat("Cannot open file ", utf8_path, ": ", FormatErrno(err)));
    }
    if (err == EACCES || err == EPERM) {
        return absl::PermissionDeniedError(
            absl::StrCat("Cannot open file ", utf8_path, ": ", FormatErrno(err)));
    }
    if (err == EISDIR) {
        return absl::InvalidArgumentError(
            absl::StrCat("Path is a directory, not a regular file: ", utf8_path));
    }
    return absl::InternalError(
        absl::StrCat("Cannot open file ", utf8_path, ": ", FormatErrno(err)));
}

}  // namespace

std::filesystem::path PathFromUtf8(absl::string_view utf8_path) {
    if (utf8_path.empty()) {
        return {};
    }
    return std::filesystem::u8path(utf8_path.data(), utf8_path.data() + utf8_path.size());
}

std::string PathToUtf8(const std::filesystem::path& path) {
    return path.u8string();
}

void RemoveLocalFileNoexcept(absl::string_view utf8_path) noexcept {
    try {
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(utf8_path), ec);
    } catch (...) {  // NOLINT(bugprone-empty-catch): noexcept cleanup path.
    }
}

std::string FormatErrno(int err_num) {
    return err_num != 0 ? std::generic_category().message(err_num) : "I/O error";
}

std::FILE* OpenLocalFile(absl::string_view utf8_path, const char* mode) {
    if (utf8_path.empty() || mode == nullptr) {
        errno = EINVAL;
        return nullptr;
    }
#ifdef _WIN32
    const std::filesystem::path fs_path = PathFromUtf8(utf8_path);
    std::wstring wmode;
    for (const char* p = mode; *p != '\0'; ++p) {
        wmode.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
    }
    return ::_wfopen(fs_path.c_str(), wmode.c_str());
#else
    const std::string path_str(utf8_path);
    return std::fopen(path_str.c_str(), mode);
#endif
}

absl::StatusOr<std::string> ReadLocalFileToString(absl::string_view utf8_path) {
    errno = 0;
    std::FILE* fp = OpenLocalFile(utf8_path, "rb");
    if (fp == nullptr) {
        return StatusFromOpenErrno(utf8_path, errno);
    }
    absl::Cleanup close_fp = [fp] { (void)std::fclose(fp); };

    std::string content;
    constexpr std::size_t kChunkSize = std::size_t{64} * 1024;
    std::vector<char> buf(kChunkSize);
    for (;;) {
        errno = 0;
        const std::size_t n = std::fread(buf.data(), 1, kChunkSize, fp);
        if (n > 0) {
            content.append(buf.data(), n);
        }
        if (n < kChunkSize) {
            if (std::ferror(fp) != 0) {
                const int err = errno;
                if (err == EISDIR) {
                    return absl::InvalidArgumentError(
                        absl::StrCat("Path is a directory, not a regular file: ", utf8_path));
                }
                return absl::InternalError(
                    absl::StrCat("Error reading file ", utf8_path, ": ", FormatErrno(err)));
            }
            break;
        }
    }
    return content;
}

#ifdef _WIN32

void InitConsole() {
    (void)::SetConsoleOutputCP(CP_UTF8);
    (void)::SetConsoleCP(CP_UTF8);

    const DWORD handles[] = {STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (DWORD std_id : handles) {
        HANDLE h = ::GetStdHandle(std_id);
        if (h == nullptr || h == INVALID_HANDLE_VALUE) {
            continue;
        }
        DWORD mode = 0;
        if (::GetConsoleMode(h, &mode) != 0) {
            (void)::SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
}

bool IsStderrTty() {
    return ::_isatty(::_fileno(stderr)) != 0;
}

std::string GetHomeDirectory() {
    if (const wchar_t* home = ::_wgetenv(L"HOME"); home != nullptr && home[0] != L'\0') {
        return PathToUtf8(std::filesystem::path(home));
    }
    if (const wchar_t* profile = ::_wgetenv(L"USERPROFILE");
        profile != nullptr && profile[0] != L'\0') {
        return PathToUtf8(std::filesystem::path(profile));
    }
    const wchar_t* drive = ::_wgetenv(L"HOMEDRIVE");
    const wchar_t* path = ::_wgetenv(L"HOMEPATH");
    if (drive != nullptr && path != nullptr && drive[0] != L'\0' && path[0] != L'\0') {
        std::wstring combined(drive);
        combined.append(path);
        return PathToUtf8(std::filesystem::path(combined));
    }
    return "";
}

absl::StatusOr<LocalStatInfo> StatLocalPath(absl::string_view utf8_path) {
    // Windows CRT _wstat64 returns ENOENT on non-root directory paths with trailing slashes.
    absl::string_view trimmed = utf8_path;
    while (trimmed.size() > 1 && (trimmed.back() == '/' || trimmed.back() == '\\')) {
        if (trimmed.size() == 3 && trimmed[1] == ':') {
            break;
        }
        trimmed.remove_suffix(1);
    }
    const std::filesystem::path fs_path = PathFromUtf8(trimmed);
    struct __stat64 st{};
    if (::_wstat64(fs_path.c_str(), &st) != 0) {
        const int err = errno;
        if (err == ENOENT || err == ENOTDIR) {
            return LocalStatInfo{};
        }
        if (err == EACCES) {
            return absl::PermissionDeniedError(
                absl::StrCat("Cannot access local path ", utf8_path, ": ", FormatErrno(err)));
        }
        return absl::InternalError(
            absl::StrCat("Cannot stat local path ", utf8_path, ": ", FormatErrno(err)));
    }

    LocalStatInfo info;
    info.exists = true;
    info.is_dir = (st.st_mode & _S_IFDIR) != 0;
    info.is_regular = (st.st_mode & _S_IFREG) != 0;
    info.size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
    info.mtime = st.st_mtime > 0 ? static_cast<std::uint64_t>(st.st_mtime) : 0;
    info.permissions = static_cast<std::uint32_t>(st.st_mode & 0777);
    return info;
}

absl::Status AtomicReplaceLocalFile(absl::string_view src_utf8, absl::string_view dst_utf8) {
    const std::filesystem::path src_path = PathFromUtf8(src_utf8);
    const std::filesystem::path dst_path = PathFromUtf8(dst_utf8);
    if (::MoveFileExW(src_path.c_str(), dst_path.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        const DWORD err = ::GetLastError();
        return absl::InternalError(absl::StrCat("Failed renaming ", src_utf8, " -> ", dst_utf8,
                                                " (Win32 error ", err, ")"));
    }
    return absl::OkStatus();
}

absl::Status SetLocalModTime(absl::string_view utf8_path, std::uint64_t mtime_sec) {
    const std::filesystem::path fs_path = PathFromUtf8(utf8_path);
    struct __utimbuf64 times{};
    times.actime = static_cast<__time64_t>(mtime_sec);
    times.modtime = static_cast<__time64_t>(mtime_sec);
    if (::_wutime64(fs_path.c_str(), &times) != 0) {
        return absl::InternalError(FormatErrno(errno));
    }
    return absl::OkStatus();
}

absl::Status SetLocalPermissions(absl::string_view /*utf8_path*/, std::uint32_t /*permissions*/) {
    return absl::OkStatus();
}

#else

void InitConsole() {}

bool IsStderrTty() {
    return ::isatty(STDERR_FILENO) != 0;
}

std::string GetHomeDirectory() {
    const char* home = std::getenv("HOME");
    return (home != nullptr && home[0] != '\0') ? std::string(home) : "";
}

absl::StatusOr<LocalStatInfo> StatLocalPath(absl::string_view utf8_path) {
    const std::string path_str(utf8_path);
    struct stat st{};
    if (::stat(path_str.c_str(), &st) != 0) {
        const int err = errno;
        if (err == ENOENT || err == ENOTDIR) {
            return LocalStatInfo{};
        }
        if (err == EACCES) {
            return absl::PermissionDeniedError(
                absl::StrCat("Cannot access local path ", utf8_path, ": ", FormatErrno(err)));
        }
        return absl::InternalError(
            absl::StrCat("Cannot stat local path ", utf8_path, ": ", FormatErrno(err)));
    }

    LocalStatInfo info;
    info.exists = true;
    info.is_dir = S_ISDIR(st.st_mode);
    info.is_regular = S_ISREG(st.st_mode);
    info.size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
    info.mtime = st.st_mtime > 0 ? static_cast<std::uint64_t>(st.st_mtime) : 0;
    info.permissions = static_cast<std::uint32_t>(st.st_mode & 0777);
    return info;
}

absl::Status AtomicReplaceLocalFile(absl::string_view src_utf8, absl::string_view dst_utf8) {
    std::error_code ec;
    std::filesystem::rename(PathFromUtf8(src_utf8), PathFromUtf8(dst_utf8), ec);
    if (ec) {
        return absl::InternalError(
            absl::StrCat("Failed renaming ", src_utf8, " -> ", dst_utf8, ": ", ec.message()));
    }
    return absl::OkStatus();
}

absl::Status SetLocalModTime(absl::string_view utf8_path, std::uint64_t mtime_sec) {
    const std::string path_str(utf8_path);
    struct timespec times[2];
    times[0].tv_sec = static_cast<std::time_t>(mtime_sec);
    times[0].tv_nsec = 0;
    times[1].tv_sec = static_cast<std::time_t>(mtime_sec);
    times[1].tv_nsec = 0;
    if (::utimensat(AT_FDCWD, path_str.c_str(), times, 0) != 0) {
        return absl::InternalError(FormatErrno(errno));
    }
    return absl::OkStatus();
}

absl::Status SetLocalPermissions(absl::string_view utf8_path, std::uint32_t permissions) {
    const mode_t mode = static_cast<mode_t>(permissions & 0777U);
    if (mode == 0) {
        return absl::OkStatus();
    }
    const std::string path_str(utf8_path);
    if (::chmod(path_str.c_str(), mode) != 0) {
        return absl::InternalError(FormatErrno(errno));
    }
    return absl::OkStatus();
}

#endif

}  // namespace ysftp
