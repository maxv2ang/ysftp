#pragma once

#include <libssh2_sftp.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ysftp/ssh/ssh_session.h"

namespace ysftp {

struct FileAttributes {
    std::uint64_t size = 0;
    std::uint32_t permissions = 0;
    std::uint64_t mtime = 0;
    bool has_size = false;
    bool has_permissions = false;
    bool has_mtime = false;
    bool is_dir = false;
    bool is_regular = false;
    bool is_symlink = false;
};

struct DirEntry {
    std::string name;
    FileAttributes attrs;
};

// RAII wrapper for an open SFTP file handle. Must not outlive its SftpClient / SshSession.
class SftpHandle {
public:
    SftpHandle() = default;
    ~SftpHandle();

    SftpHandle(const SftpHandle&) = delete;
    SftpHandle& operator=(const SftpHandle&) = delete;

    SftpHandle(SftpHandle&& other) noexcept;
    SftpHandle& operator=(SftpHandle&& other) noexcept;

    // Reads up to buffer.size() bytes; returns 0 on EOF.
    absl::StatusOr<std::size_t> Read(absl::Span<char> buffer);

    // Writes up to data.size() bytes; returns number of bytes acknowledged by libssh2.
    absl::StatusOr<std::size_t> Write(absl::Span<const char> data);

    void Seek(std::uint64_t offset);

    absl::StatusOr<FileAttributes> Fstat();

    // Sets modification (and access) time on the open remote file handle via fsetstat.
    absl::Status SetModTime(std::uint64_t mtime);

    absl::Status Close();

private:
    friend class SftpClient;

    SftpHandle(SshSession* session, LIBSSH2_SFTP* sftp, LIBSSH2_SFTP_HANDLE* handle);
    absl::Status CloseWithTimeout(absl::Duration timeout);

    SshSession* session_ = nullptr;
    LIBSSH2_SFTP* sftp_ = nullptr;
    LIBSSH2_SFTP_HANDLE* handle_ = nullptr;
};

// RAII wrapper for a libssh2 SFTP subsystem. Must not outlive the owning SshSession.
class SftpClient {
public:
    static absl::StatusOr<SftpClient> Open(SshSession* session);

    SftpClient() = default;
    ~SftpClient();

    SftpClient(const SftpClient&) = delete;
    SftpClient& operator=(const SftpClient&) = delete;

    SftpClient(SftpClient&& other) noexcept;
    SftpClient& operator=(SftpClient&& other) noexcept;

    absl::StatusOr<std::string> RealPath(absl::string_view path);
    absl::StatusOr<FileAttributes> Stat(absl::string_view path);
    absl::StatusOr<FileAttributes> Lstat(absl::string_view path);

    absl::StatusOr<SftpHandle> OpenFile(absl::string_view path, unsigned long flags, long mode);

    absl::Status Mkdir(absl::string_view path, long mode = defaults::kDefaultRemoteDirMode);
    absl::Status EnsureDir(absl::string_view path, long mode = defaults::kDefaultRemoteDirMode);
    absl::StatusOr<std::vector<DirEntry>> ListDir(absl::string_view path);
    absl::Status Unlink(absl::string_view path);
    absl::Status Rename(absl::string_view src, absl::string_view dst);

    void Close();

private:
    SftpClient(SshSession* session, LIBSSH2_SFTP* sftp);

    SshSession* session_ = nullptr;
    LIBSSH2_SFTP* sftp_ = nullptr;
    absl::flat_hash_set<std::string> known_dirs_;
};

}  // namespace ysftp
