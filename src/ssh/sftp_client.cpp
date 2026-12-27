#include "ysftp/ssh/sftp_client.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "ysftp/ssh/libssh2_error.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

FileAttributes ConvertAttributes(const LIBSSH2_SFTP_ATTRIBUTES& raw) {
    FileAttributes out;
    if ((raw.flags & LIBSSH2_SFTP_ATTR_SIZE) != 0) {
        out.has_size = true;
        out.size = raw.filesize;
    }
    if ((raw.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) != 0) {
        out.has_permissions = true;
        out.permissions = static_cast<std::uint32_t>(raw.permissions);
        out.is_dir = LIBSSH2_SFTP_S_ISDIR(raw.permissions);
        out.is_regular = LIBSSH2_SFTP_S_ISREG(raw.permissions);
        out.is_symlink = LIBSSH2_SFTP_S_ISLNK(raw.permissions);
    }
    if ((raw.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) != 0) {
        out.has_mtime = true;
        out.mtime = static_cast<std::uint64_t>(raw.mtime);
    }
    return out;
}

}  // namespace

// ============================================================================
// SftpHandle
// ============================================================================

SftpHandle::SftpHandle(SshSession* session, LIBSSH2_SFTP* sftp, LIBSSH2_SFTP_HANDLE* handle)
    : session_(session), sftp_(sftp), handle_(handle) {}

SftpHandle::~SftpHandle() {
    CloseWithTimeout(absl::Seconds(2)).IgnoreError();
}

SftpHandle::SftpHandle(SftpHandle&& other) noexcept
    : session_(other.session_), sftp_(other.sftp_), handle_(other.handle_) {
    other.session_ = nullptr;
    other.sftp_ = nullptr;
    other.handle_ = nullptr;
}

SftpHandle& SftpHandle::operator=(SftpHandle&& other) noexcept {
    if (this != &other) {
        CloseWithTimeout(absl::Seconds(2)).IgnoreError();
        session_ = other.session_;
        sftp_ = other.sftp_;
        handle_ = other.handle_;
        other.session_ = nullptr;
        other.sftp_ = nullptr;
        other.handle_ = nullptr;
    }
    return *this;
}

absl::StatusOr<std::size_t> SftpHandle::Read(absl::Span<char> buffer) {
    if (handle_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP handle is closed");
    }
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const ssize_t rc = libssh2_sftp_read(handle_, buffer.data(), buffer.size());
        if (rc >= 0) {
            return static_cast<std::size_t>(rc);
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP read timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), "SFTP read failed");
    }
}

absl::StatusOr<std::size_t> SftpHandle::Write(absl::Span<const char> data) {
    if (handle_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP handle is closed");
    }
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const ssize_t rc = libssh2_sftp_write(handle_, data.data(), data.size());
        if (rc >= 0) {
            return static_cast<std::size_t>(rc);
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP write timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), "SFTP write failed");
    }
}

void SftpHandle::Seek(std::uint64_t offset) {
    if (handle_ != nullptr) {
        libssh2_sftp_seek64(handle_, offset);
    }
}

absl::StatusOr<FileAttributes> SftpHandle::Fstat() {
    if (handle_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP handle is closed");
    }
    LIBSSH2_SFTP_ATTRIBUTES raw{};
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc = libssh2_sftp_fstat(handle_, &raw);
        if (rc == 0) {
            return ConvertAttributes(raw);
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP fstat timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), "SFTP fstat failed");
    }
}

absl::Status SftpHandle::SetModTime(std::uint64_t mtime) {
    if (handle_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP handle is closed");
    }
    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    attrs.flags = LIBSSH2_SFTP_ATTR_ACMODTIME;
    attrs.atime = static_cast<unsigned long>(mtime);
    attrs.mtime = static_cast<unsigned long>(mtime);

    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc = libssh2_sftp_fsetstat(handle_, &attrs);
        if (rc == 0) {
            return absl::OkStatus();
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP fsetstat timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), "SFTP fsetstat failed");
    }
}

absl::Status SftpHandle::Close() {
    const absl::Duration timeout =
        session_ != nullptr ? session_->io_timeout() : defaults::kIoTimeout;
    return CloseWithTimeout(timeout);
}

absl::Status SftpHandle::CloseWithTimeout(absl::Duration timeout) {
    if (handle_ == nullptr) {
        return absl::OkStatus();
    }
    LIBSSH2_SFTP_HANDLE* h = handle_;
    handle_ = nullptr;
    if (session_ == nullptr) {
        return absl::OkStatus();
    }
    const absl::Time deadline = absl::Now() + timeout;
    for (;;) {
        const int rc = libssh2_sftp_close_handle(h);
        if (rc == 0) {
            return absl::OkStatus();
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP close handle timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), "SFTP close handle failed");
    }
}

// ============================================================================
// SftpClient
// ============================================================================

SftpClient::SftpClient(SshSession* session, LIBSSH2_SFTP* sftp) : session_(session), sftp_(sftp) {}

SftpClient::~SftpClient() {
    Close();
}

SftpClient::SftpClient(SftpClient&& other) noexcept
    : session_(other.session_), sftp_(other.sftp_), known_dirs_(std::move(other.known_dirs_)) {
    other.session_ = nullptr;
    other.sftp_ = nullptr;
    other.known_dirs_.clear();
}

SftpClient& SftpClient::operator=(SftpClient&& other) noexcept {
    if (this != &other) {
        Close();
        session_ = other.session_;
        sftp_ = other.sftp_;
        known_dirs_ = std::move(other.known_dirs_);
        other.session_ = nullptr;
        other.sftp_ = nullptr;
        other.known_dirs_.clear();
    }
    return *this;
}

void SftpClient::Close() {
    if (sftp_ != nullptr) {
        if (session_ != nullptr && session_->raw() != nullptr) {
            const absl::Time deadline = absl::Now() + absl::Seconds(2);
            while (libssh2_sftp_shutdown(sftp_) == LIBSSH2_ERROR_EAGAIN) {
                if (absl::Now() >= deadline) {
                    break;
                }
                if (!session_->WaitSocket(absl::Milliseconds(200)).ok()) {
                    break;
                }
            }
        }
        sftp_ = nullptr;
    }
    session_ = nullptr;
    known_dirs_.clear();
}

absl::StatusOr<SftpClient> SftpClient::Open(SshSession* session) {
    if (session == nullptr || session->raw() == nullptr) {
        return absl::InvalidArgumentError("Cannot open SFTP on a null SSH session");
    }
    const absl::Time deadline = absl::Now() + session->io_timeout();
    for (;;) {
        LIBSSH2_SFTP* sftp = libssh2_sftp_init(session->raw());
        if (sftp != nullptr) {
            return SftpClient(session, sftp);
        }
        if (libssh2_session_last_errno(session->raw()) == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP subsystem init timed out");
            }
            absl::Status wait = session->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return Libssh2SessionError(session->raw(), "Failed to initialize SFTP subsystem");
    }
}

absl::StatusOr<std::string> SftpClient::RealPath(absl::string_view path) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }
    std::string target(4096, '\0');
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc = libssh2_sftp_symlink_ex(
            sftp_, path.data(), static_cast<unsigned int>(path.size()), target.data(),
            static_cast<unsigned int>(target.size()), LIBSSH2_SFTP_REALPATH);
        if (rc >= 0) {
            target.resize(static_cast<std::size_t>(rc));
            return target;
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP realpath timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), absl::StrCat("SFTP realpath failed for ", path));
    }
}

absl::StatusOr<FileAttributes> SftpClient::Stat(absl::string_view path) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }
    LIBSSH2_SFTP_ATTRIBUTES raw{};
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc = libssh2_sftp_stat_ex(
            sftp_, path.data(), static_cast<unsigned int>(path.size()), LIBSSH2_SFTP_STAT, &raw);
        if (rc == 0) {
            return ConvertAttributes(raw);
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP stat timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), absl::StrCat("SFTP stat failed for ", path));
    }
}

absl::StatusOr<FileAttributes> SftpClient::Lstat(absl::string_view path) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }
    LIBSSH2_SFTP_ATTRIBUTES raw{};
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc = libssh2_sftp_stat_ex(
            sftp_, path.data(), static_cast<unsigned int>(path.size()), LIBSSH2_SFTP_LSTAT, &raw);
        if (rc == 0) {
            return ConvertAttributes(raw);
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP lstat timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), absl::StrCat("SFTP lstat failed for ", path));
    }
}

absl::StatusOr<SftpHandle> SftpClient::OpenFile(absl::string_view path, unsigned long flags,
                                                long mode) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        LIBSSH2_SFTP_HANDLE* h =
            libssh2_sftp_open_ex(sftp_, path.data(), static_cast<unsigned int>(path.size()), flags,
                                 mode, LIBSSH2_SFTP_OPENFILE);
        if (h != nullptr) {
            return SftpHandle(session_, sftp_, h);
        }
        if (libssh2_session_last_errno(session_->raw()) == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP open timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), absl::StrCat("SFTP open failed for ", path));
    }
}

absl::Status SftpClient::Mkdir(absl::string_view path, long mode) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc =
            libssh2_sftp_mkdir_ex(sftp_, path.data(), static_cast<unsigned int>(path.size()), mode);
        if (rc == 0) {
            return absl::OkStatus();
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP mkdir timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), absl::StrCat("SFTP mkdir failed for ", path));
    }
}

absl::Status SftpClient::EnsureDir(absl::string_view path, long mode) {
    const std::string normalized = NormalizeRemotePath(path);
    if (normalized.empty() || normalized == "/" || normalized == ".") {
        return absl::OkStatus();
    }
    if (known_dirs_.contains(normalized)) {
        return absl::OkStatus();
    }

    auto st = Stat(normalized);
    if (st.ok()) {
        if (st->is_dir) {
            known_dirs_.insert(normalized);
            return absl::OkStatus();
        }
        return absl::FailedPreconditionError(
            absl::StrCat("Remote path exists and is not a directory: ", normalized));
    }
    if (!absl::IsNotFound(st.status())) {
        return st.status();
    }

    // Collect missing ancestor chain (inspired by FileZilla mkd.cpp), then create top-down.
    std::vector<std::string> to_create;
    to_create.push_back(normalized);
    std::string cur(RemoteDirname(normalized));
    while (!cur.empty() && cur != "/" && cur != ".") {
        if (known_dirs_.contains(cur)) {
            break;
        }
        auto check = Stat(cur);
        if (check.ok()) {
            if (!check->is_dir) {
                return absl::FailedPreconditionError(
                    absl::StrCat("Remote ancestor is not a directory: ", cur));
            }
            known_dirs_.insert(cur);
            break;
        }
        if (!absl::IsNotFound(check.status())) {
            return check.status();
        }
        to_create.push_back(cur);
        cur = std::string(RemoteDirname(cur));
    }

    for (auto it = to_create.rbegin(); it != to_create.rend(); ++it) {
        absl::Status mk = Mkdir(*it, mode);
        if (!mk.ok() && !absl::IsAlreadyExists(mk)) {
            auto verify = Stat(*it);
            if (!verify.ok() || !verify->is_dir) {
                return mk;
            }
        }
        known_dirs_.insert(*it);
    }
    return absl::OkStatus();
}

absl::StatusOr<std::vector<DirEntry>> SftpClient::ListDir(absl::string_view path) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }

    const absl::Time open_deadline = absl::Now() + session_->io_timeout();
    LIBSSH2_SFTP_HANDLE* raw_dir = nullptr;
    for (;;) {
        raw_dir = libssh2_sftp_open_ex(sftp_, path.data(), static_cast<unsigned int>(path.size()),
                                       /*flags=*/0, /*mode=*/0, LIBSSH2_SFTP_OPENDIR);
        if (raw_dir != nullptr) {
            break;
        }
        if (libssh2_session_last_errno(session_->raw()) == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = open_deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP opendir timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), absl::StrCat("SFTP opendir failed for ", path));
    }

    SftpHandle dir_handle(session_, sftp_, raw_dir);
    std::vector<DirEntry> entries;
    std::vector<char> name_buf(4096);

    for (;;) {
        LIBSSH2_SFTP_ATTRIBUTES raw_attrs{};
        const absl::Time read_deadline = absl::Now() + session_->io_timeout();
        int rc = 0;
        for (;;) {
            rc = libssh2_sftp_readdir_ex(raw_dir, name_buf.data(), name_buf.size(), nullptr, 0,
                                         &raw_attrs);
            if (rc >= 0) {
                break;
            }
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                const absl::Duration rem = read_deadline - absl::Now();
                if (rem <= absl::ZeroDuration()) {
                    return absl::DeadlineExceededError("SFTP readdir timed out");
                }
                absl::Status wait = session_->WaitSocket(rem);
                if (!wait.ok()) {
                    return wait;
                }
                continue;
            }
            return SftpError(sftp_, session_->raw(),
                             absl::StrCat("SFTP readdir failed for ", path));
        }

        if (rc == 0) {
            break;  // End of directory listing.
        }

        const absl::string_view entry_name(name_buf.data(), static_cast<std::size_t>(rc));
        if (entry_name != "." && entry_name != "..") {
            entries.push_back(DirEntry{std::string(entry_name), ConvertAttributes(raw_attrs)});
        }
        session_->MaybeSendKeepalive();
    }

    absl::Status close_st = dir_handle.Close();
    if (!close_st.ok()) {
        return close_st;
    }

    std::sort(entries.begin(), entries.end(),
              [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
    return entries;
}

absl::Status SftpClient::Unlink(absl::string_view path) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc =
            libssh2_sftp_unlink_ex(sftp_, path.data(), static_cast<unsigned int>(path.size()));
        if (rc == 0) {
            return absl::OkStatus();
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP unlink timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return SftpError(sftp_, session_->raw(), absl::StrCat("SFTP unlink failed for ", path));
    }
}

absl::Status SftpClient::Rename(absl::string_view src, absl::string_view dst) {
    if (sftp_ == nullptr || session_ == nullptr) {
        return absl::FailedPreconditionError("SFTP client is not open");
    }
    const absl::Time deadline = absl::Now() + session_->io_timeout();
    for (;;) {
        const int rc =
            libssh2_sftp_posix_rename_ex(sftp_, src.data(), src.size(), dst.data(), dst.size());
        if (rc == 0) {
            return absl::OkStatus();
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            const absl::Duration rem = deadline - absl::Now();
            if (rem <= absl::ZeroDuration()) {
                return absl::DeadlineExceededError("SFTP posix_rename timed out");
            }
            absl::Status wait = session_->WaitSocket(rem);
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        const int session_err = libssh2_session_last_errno(session_->raw());
        const unsigned long sftp_err = libssh2_sftp_last_error(sftp_);
        const bool unsupported_ext =
            session_err == LIBSSH2_ERROR_SFTP_PROTOCOL &&
            (sftp_err == LIBSSH2_FX_OP_UNSUPPORTED || sftp_err == LIBSSH2_FX_FAILURE);
        if (!unsupported_ext) {
            return SftpError(sftp_, session_->raw(),
                             absl::StrCat("SFTP posix_rename failed: ", src, " -> ", dst));
        }
        break;
    }

    auto try_standard_rename = [&]() -> absl::Status {
        for (;;) {
            const int rc =
                libssh2_sftp_rename_ex(sftp_, src.data(), static_cast<unsigned int>(src.size()),
                                       dst.data(), static_cast<unsigned int>(dst.size()),
                                       LIBSSH2_SFTP_RENAME_OVERWRITE | LIBSSH2_SFTP_RENAME_ATOMIC |
                                           LIBSSH2_SFTP_RENAME_NATIVE);
            if (rc == 0) {
                return absl::OkStatus();
            }
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                const absl::Duration rem = deadline - absl::Now();
                if (rem <= absl::ZeroDuration()) {
                    return absl::DeadlineExceededError("SFTP rename timed out");
                }
                absl::Status wait = session_->WaitSocket(rem);
                if (!wait.ok()) {
                    return wait;
                }
                continue;
            }
            return SftpError(sftp_, session_->raw(),
                             absl::StrCat("SFTP rename failed: ", src, " -> ", dst));
        }
    };

    absl::Status rename_status = try_standard_rename();
    if (rename_status.ok()) {
        return absl::OkStatus();
    }

    // SFTP v3 servers reject rename when destination exists; unlink destination and retry once.
    if (absl::IsAlreadyExists(rename_status) || absl::IsInternal(rename_status)) {
        auto dst_stat = Stat(dst);
        if (dst_stat.ok() && !dst_stat->is_dir) {
            absl::Status unlink_status = Unlink(dst);
            if (unlink_status.ok()) {
                return try_standard_rename();
            }
        }
    }
    return rename_status;
}

}  // namespace ysftp
