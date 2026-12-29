#include "file_transfers.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ysftp/transfer/file_transfer_template.h"
#include "ysftp/transfer/retry_policy.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"
#include "ysftp/util/platform.h"

namespace ysftp {

class FileTransferAccess {
public:
    static SshSession* ssh(SftpConnection& conn) { return conn.ssh_.get(); }
    static SftpClient* sftp(SftpConnection& conn) { return conn.sftp_.get(); }
    static const std::string& remote_home(const SftpConnection& conn) { return conn.remote_home_; }
    static const absl::Notification* cancel(const SftpConnection& conn) { return conn.cancel_; }
    static std::vector<char>& io_buffer(SftpConnection& conn) { return conn.io_buffer_; }
    static std::string ResolveRemotePath(const SftpConnection& conn, absl::string_view path) {
        return conn.ResolveRemoteDirectoryRoot(path, ".");
    }
};

namespace {

constexpr std::size_t kMinIoBufferBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxDownloadReadBytes = std::size_t{512} * 1024;
constexpr std::size_t kMinDownloadReadBytes = std::size_t{32} * 1024;

// Lazily grows a connection's reusable I/O buffer up to max_bytes without shrinking,
// avoiding 4 MiB upfront allocations on connections that only transfer small files.
void EnsureIoBufferCapacity(std::vector<char>& buf, std::uint64_t expected_bytes,
                            std::size_t max_bytes) {
    const std::size_t desired =
        expected_bytes >= max_bytes
            ? max_bytes
            : std::max(kMinIoBufferBytes, static_cast<std::size_t>(expected_bytes));
    if (buf.size() < desired) {
        buf.resize(desired);
    }
}

void ApplyLocalModTime(const std::string& path, std::uint64_t mtime) {
    absl::Status st = SetLocalModTime(path, mtime);
    if (!st.ok()) {
        YSFTP_LOG_DEBUG << "Failed to preserve mtime on " << path << ": " << st.message();
    }
}

void ApplyLocalPermissions(const std::string& path, std::uint32_t permissions) {
    absl::Status st = SetLocalPermissions(path, permissions);
    if (!st.ok()) {
        YSFTP_LOG_DEBUG << "Failed to preserve permissions on " << path << ": " << st.message();
    }
}

class UploadFileTransfer final : public FileTransferTemplate {
public:
    UploadFileTransfer(SftpConnection& conn, absl::string_view local_path,
                       absl::string_view remote_path, const TransferOptions& options)
        : conn_(conn), local_path_(local_path), remote_path_(remote_path), options_(options) {}

protected:
    absl::Status Prepare(TransferResult* result, FileMetadata* src_meta,
                         FileMetadata* dst_meta) override {
        result->local_path = ExpandLocalTilde(local_path_);
        result->remote_path = remote_path_;

        auto local_st = StatLocalPath(result->local_path);
        if (!local_st.ok()) {
            return local_st.status();
        }
        if (!local_st->exists) {
            return absl::NotFoundError(
                absl::StrCat("Local source file not found: ", result->local_path));
        }
        if (local_st->is_dir) {
            return absl::InvalidArgumentError(
                absl::StrCat("Use PutPath() for directory upload: ", result->local_path));
        }
        if (!local_st->is_regular) {
            return absl::InvalidArgumentError(
                absl::StrCat("Local source is not a regular file: ", result->local_path));
        }
        src_meta->exists = true;
        src_meta->size = local_st->size;
        src_meta->mtime = local_st->mtime;
        const long perms = static_cast<long>(local_st->permissions & 0777U);
        local_mode_ = perms != 0 ? perms : static_cast<long>(defaults::kDefaultRemoteFileMode);
        src_size_ = src_meta->size;
        src_mtime_ = src_meta->mtime;

        absl::Status conn_st = conn_.EnsureConnected();
        if (!conn_st.ok()) {
            return conn_st;
        }
        SftpClient* sftp = FileTransferAccess::sftp(conn_);
        if (sftp == nullptr) {
            return absl::FailedPreconditionError("SFTP client is not open");
        }
        const std::string& remote_home = FileTransferAccess::remote_home(conn_);

        const bool remote_is_concrete_path =
            !remote_path_.empty() && remote_path_.back() != '/' && remote_path_ != "~";

        // Fast path: destination is a known file path and overwrite ignores destination metadata,
        // so no remote Stat round-trip is needed at all.
        if (options_.remote_is_exact_file && options_.on_exists == ConflictPolicy::kOverwrite &&
            remote_is_concrete_path) {
            auto exact = ResolveUploadRemotePath(result->local_path, remote_path_, remote_home,
                                                 DestinationKind::kAuto);
            if (!exact.ok()) {
                return exact.status();
            }
            result->remote_path = std::move(*exact);
            return absl::OkStatus();
        }

        DestinationKind dst_kind = DestinationKind::kAuto;
        bool probed_same_path = false;
        std::string probed_remote;
        if (remote_is_concrete_path) {
            auto probe = ResolveUploadRemotePath(result->local_path, remote_path_, remote_home,
                                                 DestinationKind::kAuto);
            if (!probe.ok()) {
                return probe.status();
            }
            probed_remote = std::move(*probe);
            auto st = sftp->Stat(probed_remote);
            if (st.ok()) {
                if (st->is_dir) {
                    if (options_.remote_is_exact_file) {
                        return absl::FailedPreconditionError(
                            absl::StrCat("Remote destination is a directory: ", probed_remote));
                    }
                    dst_kind = DestinationKind::kDirectory;
                } else {
                    dst_meta->exists = true;
                    dst_meta->size = st->size;
                    dst_meta->mtime = st->mtime;
                    probed_same_path = true;
                }
            } else if (absl::IsNotFound(st.status())) {
                probed_same_path = true;
            } else {
                return st.status();
            }
        }

        if (probed_same_path) {
            result->remote_path = std::move(probed_remote);
        } else {
            auto resolved_remote =
                ResolveUploadRemotePath(result->local_path, remote_path_, remote_home, dst_kind);
            if (!resolved_remote.ok()) {
                return resolved_remote.status();
            }
            result->remote_path = std::move(*resolved_remote);

            auto st = sftp->Stat(result->remote_path);
            if (st.ok()) {
                if (st->is_dir) {
                    return absl::FailedPreconditionError(
                        absl::StrCat("Remote destination is a directory: ", result->remote_path));
                }
                dst_meta->exists = true;
                dst_meta->size = st->size;
                dst_meta->mtime = st->mtime;
            } else if (!absl::IsNotFound(st.status())) {
                return st.status();
            }
        }
        return absl::OkStatus();
    }

    absl::Status EnsureParentDirectory(const TransferResult& result) override {
        const absl::string_view parent = RemoteDirname(result.remote_path);
        if (!parent.empty() && parent != "." && parent != "/") {
            return FileTransferAccess::sftp(conn_)->EnsureDir(parent);
        }
        return absl::OkStatus();
    }

    absl::Status OpenEndpoints(const TransferResult& result, bool is_resume, bool use_atomic,
                               std::uint64_t start_offset) override {
        errno = 0;
        local_stream_.open(PathFromUtf8(result.local_path), std::ios::binary);
        if (!local_stream_.is_open()) {
            return absl::PermissionDeniedError(absl::StrCat(
                "Cannot open local file ", result.local_path, ": ", FormatErrno(errno)));
        }

        write_target_ = use_atomic ? absl::StrCat(result.remote_path, defaults::kPartFileSuffix)
                                   : result.remote_path;

        unsigned long open_flags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT;
        if (!is_resume) {
            open_flags |= LIBSSH2_FXF_TRUNC;
        }
        const long mode = options_.preserve_mode
                              ? local_mode_
                              : static_cast<long>(defaults::kDefaultRemoteFileMode);

        auto handle = FileTransferAccess::sftp(conn_)->OpenFile(write_target_, open_flags, mode);
        if (!handle.ok()) {
            return handle.status();
        }
        remote_handle_ = std::move(*handle);
        part_created_ = use_atomic;

        if (is_resume) {
            local_stream_.seekg(static_cast<std::streamoff>(start_offset), std::ios::beg);
            if (!local_stream_.good()) {
                return absl::InternalError(absl::StrCat("seekg() failed on ", result.local_path));
            }
            remote_handle_.Seek(start_offset);
        }
        const std::uint64_t remaining =
            (is_resume && src_size_ > start_offset) ? (src_size_ - start_offset) : src_size_;
        EnsureIoBufferCapacity(FileTransferAccess::io_buffer(conn_), remaining,
                               defaults::kBufferSizeBytes);
        return absl::OkStatus();
    }

    std::string ProgressLabel(const TransferResult& result) const override {
        return absl::StrCat("[", result.server_name, "] up ", RemoteBasename(result.remote_path));
    }

    absl::Status StreamData(TransferStreamObserver& observer,
                            std::uint64_t* bytes_transferred) override {
        std::vector<char>& io_buf = FileTransferAccess::io_buffer(conn_);
        const absl::Notification* cancel = FileTransferAccess::cancel(conn_);
        SshSession* ssh = FileTransferAccess::ssh(conn_);

        const std::size_t refill_threshold = io_buf.size() / 2;
        std::size_t offset = 0;
        std::size_t buffered = 0;
        bool eof = false;

        while (!eof || offset < buffered) {
            if (cancel != nullptr && cancel->HasBeenNotified()) {
                return absl::CancelledError("Upload cancelled");
            }

            std::size_t pending = buffered - offset;
            if (!eof && pending < refill_threshold && pending < io_buf.size()) {
                if (pending > 0 && offset > 0) {
                    std::memmove(io_buf.data(), io_buf.data() + offset, pending);
                }
                offset = 0;
                buffered = pending;

                const std::size_t to_read = io_buf.size() - buffered;
                local_stream_.read(io_buf.data() + buffered, static_cast<std::streamsize>(to_read));
                const std::size_t nread = static_cast<std::size_t>(local_stream_.gcount());
                buffered += nread;
                if (nread < to_read) {
                    if (local_stream_.bad()) {
                        return absl::InternalError("Error reading local file");
                    }
                    eof = true;
                }
                pending = buffered - offset;
            }

            if (pending == 0) {
                break;
            }

            auto nwritten =
                remote_handle_.Write(absl::MakeConstSpan(io_buf.data() + offset, pending));
            if (!nwritten.ok()) {
                return nwritten.status();
            }
            if (*nwritten == 0) {
                return absl::InternalError("SFTP write returned 0 bytes");
            }

            absl::Status obs_st =
                observer.OnChunk(absl::string_view(io_buf.data() + offset, *nwritten));
            if (!obs_st.ok()) {
                return obs_st;
            }
            *bytes_transferred += *nwritten;
            offset += *nwritten;
            if (offset == buffered) {
                offset = 0;
                buffered = 0;
            }

            ssh->MaybeSendKeepalive();
        }
        return absl::OkStatus();
    }

    absl::Status Finalize(const TransferResult& result, bool use_atomic) override {
        if (options_.preserve_mtime && src_mtime_ > 0) {
            absl::Status mtime_st = remote_handle_.SetModTime(src_mtime_);
            if (!mtime_st.ok()) {
                YSFTP_LOG_DEBUG << "Could not preserve remote mtime on " << write_target_ << ": "
                                << mtime_st;
            }
        }

        absl::Status close_st = remote_handle_.Close();
        CloseLocalFile();
        if (!close_st.ok()) {
            return close_st;
        }

        if (use_atomic) {
            absl::Status rename_st =
                FileTransferAccess::sftp(conn_)->Rename(write_target_, result.remote_path);
            if (!rename_st.ok()) {
                return rename_st;
            }
        }
        part_created_ = false;
        return absl::OkStatus();
    }

    void CleanupOnFailure(bool use_atomic, const absl::Status& failure_status) noexcept override {
        remote_handle_.Close().IgnoreError();
        CloseLocalFile();
        SftpClient* sftp = FileTransferAccess::sftp(conn_);
        if (use_atomic && part_created_ && sftp != nullptr && !IsTransportBroken(failure_status)) {
            sftp->Unlink(write_target_).IgnoreError();
        }
        part_created_ = false;
    }

private:
    void CloseLocalFile() noexcept {
        try {
            if (local_stream_.is_open()) {
                local_stream_.close();
            }
        } catch (...) {  // NOLINT(bugprone-empty-catch): noexcept cleanup path.
        }
    }

    SftpConnection& conn_;
    std::string local_path_;
    std::string remote_path_;
    const TransferOptions& options_;

    long local_mode_ = static_cast<long>(defaults::kDefaultRemoteFileMode);
    std::uint64_t src_size_ = 0;
    std::uint64_t src_mtime_ = 0;
    std::ifstream local_stream_;
    std::string write_target_;
    bool part_created_ = false;
    SftpHandle remote_handle_;
};

class DownloadFileTransfer final : public FileTransferTemplate {
public:
    DownloadFileTransfer(SftpConnection& conn, absl::string_view remote_path,
                         absl::string_view local_path, const TransferOptions& options,
                         const FileAttributes* prefetched_attrs)
        : conn_(conn),
          remote_path_(remote_path),
          local_path_(local_path),
          options_(options),
          prefetched_attrs_(prefetched_attrs) {}

protected:
    absl::Status Prepare(TransferResult* result, FileMetadata* src_meta,
                         FileMetadata* dst_meta) override {
        result->remote_path = remote_path_;
        result->local_path = local_path_;

        if (remote_path_.empty()) {
            return absl::InvalidArgumentError("Remote source path must not be empty");
        }

        absl::Status conn_st = conn_.EnsureConnected();
        if (!conn_st.ok()) {
            return conn_st;
        }
        SftpClient* sftp = FileTransferAccess::sftp(conn_);
        if (sftp == nullptr) {
            return absl::FailedPreconditionError("SFTP client is not open");
        }

        result->remote_path = FileTransferAccess::ResolveRemotePath(conn_, remote_path_);

        if (prefetched_attrs_ != nullptr && prefetched_attrs_->has_size &&
            prefetched_attrs_->has_mtime && !prefetched_attrs_->is_dir &&
            (!options_.preserve_mode || prefetched_attrs_->has_permissions)) {
            remote_attrs_ = *prefetched_attrs_;
        } else {
            auto st = sftp->Stat(result->remote_path);
            if (!st.ok()) {
                return st.status();
            }
            if (st->is_dir) {
                return absl::InvalidArgumentError(
                    absl::StrCat("Use GetPath() for directory download: ", result->remote_path));
            }
            remote_attrs_ = *st;
        }
        src_meta->exists = true;
        src_meta->size = remote_attrs_.size;
        src_meta->mtime = remote_attrs_.mtime;

        if (options_.local_is_exact_file) {
            result->local_path = local_path_;
        } else {
            std::error_code ec;
            const std::string expanded_local = ExpandLocalTilde(local_path_);
            const DestinationKind dst_kind =
                (!expanded_local.empty() &&
                 std::filesystem::is_directory(PathFromUtf8(expanded_local), ec) && !ec)
                    ? DestinationKind::kDirectory
                    : DestinationKind::kAuto;
            auto resolved_local =
                ResolveDownloadLocalPath(result->remote_path, local_path_, dst_kind);
            if (!resolved_local.ok()) {
                return resolved_local.status();
            }
            result->local_path = std::move(*resolved_local);
        }

        auto dst_st = StatLocalPath(result->local_path);
        if (!dst_st.ok()) {
            return dst_st.status();
        }
        if (dst_st->exists) {
            if (dst_st->is_dir) {
                return absl::FailedPreconditionError(
                    absl::StrCat("Local destination is a directory: ", result->local_path));
            }
            if (dst_st->is_regular) {
                dst_meta->exists = true;
                dst_meta->size = dst_st->size;
                dst_meta->mtime = dst_st->mtime;
            }
        }
        return absl::OkStatus();
    }

    absl::Status EnsureParentDirectory(const TransferResult& result) override {
        const std::filesystem::path parent = PathFromUtf8(result.local_path).parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                return absl::PermissionDeniedError(absl::StrCat(
                    "Cannot create local directory ", PathToUtf8(parent), ": ", ec.message()));
            }
        }
        return absl::OkStatus();
    }

    absl::Status OpenEndpoints(const TransferResult& result, bool is_resume, bool use_atomic,
                               std::uint64_t start_offset) override {
        auto handle =
            FileTransferAccess::sftp(conn_)->OpenFile(result.remote_path, LIBSSH2_FXF_READ, 0);
        if (!handle.ok()) {
            return handle.status();
        }
        remote_handle_ = std::move(*handle);

        write_target_ = use_atomic ? absl::StrCat(result.local_path, defaults::kPartFileSuffix)
                                   : result.local_path;

        const std::ios::openmode open_mode =
            is_resume ? (std::ios::binary | std::ios::in | std::ios::out)
                      : (std::ios::binary | std::ios::out | std::ios::trunc);
        errno = 0;
        local_stream_.open(PathFromUtf8(write_target_), open_mode);
        if (!local_stream_.is_open()) {
            return absl::PermissionDeniedError(absl::StrCat(
                "Cannot open local file ", write_target_, " for writing: ", FormatErrno(errno)));
        }
        part_created_ = use_atomic;

        start_offset_ = is_resume ? start_offset : 0;
        if (is_resume) {
            local_stream_.seekp(static_cast<std::streamoff>(start_offset), std::ios::beg);
            if (!local_stream_.good()) {
                return absl::InternalError(absl::StrCat("seekp() failed on ", write_target_));
            }
            remote_handle_.Seek(start_offset);
        }
        const std::uint64_t remaining =
            (remote_attrs_.size > start_offset_) ? (remote_attrs_.size - start_offset_) : 0;
        EnsureIoBufferCapacity(FileTransferAccess::io_buffer(conn_), remaining,
                               kMaxDownloadReadBytes);
        return absl::OkStatus();
    }

    std::string ProgressLabel(const TransferResult& result) const override {
        return absl::StrCat("[", result.server_name, "] dn ", RemoteBasename(result.remote_path));
    }

    absl::Status StreamData(TransferStreamObserver& observer,
                            std::uint64_t* bytes_transferred) override {
        std::vector<char>& io_buf = FileTransferAccess::io_buffer(conn_);
        const absl::Notification* cancel = FileTransferAccess::cancel(conn_);
        SshSession* ssh = FileTransferAccess::ssh(conn_);

        for (;;) {
            if (cancel != nullptr && cancel->HasBeenNotified()) {
                return absl::CancelledError("Download cancelled");
            }

            // Cap each libssh2_sftp_read span by expected remaining bytes (within [32 KiB, 512
            // KiB]) so libssh2's 4x read-ahead pipelines up to 2 MiB for large files without
            // blasting hundreds of wasted SSH_FXP_READ packets when downloading small files.
            const std::uint64_t current_offset = start_offset_ + *bytes_transferred;
            const std::uint64_t expected_remaining =
                (remote_attrs_.size > current_offset) ? (remote_attrs_.size - current_offset) : 0;
            const std::size_t desired = expected_remaining > 0
                                            ? static_cast<std::size_t>(std::min<std::uint64_t>(
                                                  expected_remaining, kMaxDownloadReadBytes))
                                            : kMinDownloadReadBytes;
            const std::size_t read_len =
                std::min(io_buf.size(), std::max(desired, kMinDownloadReadBytes));

            auto nread = remote_handle_.Read(absl::MakeSpan(io_buf.data(), read_len));
            if (!nread.ok()) {
                return nread.status();
            }
            if (*nread == 0) {
                break;  // EOF.
            }

            errno = 0;
            local_stream_.write(io_buf.data(), static_cast<std::streamsize>(*nread));
            if (!local_stream_.good()) {
                return absl::InternalError(absl::StrCat("Failed writing local file ", write_target_,
                                                        ": ", FormatErrno(errno)));
            }

            absl::Status obs_st = observer.OnChunk(absl::string_view(io_buf.data(), *nread));
            if (!obs_st.ok()) {
                return obs_st;
            }
            *bytes_transferred += *nread;
            ssh->MaybeSendKeepalive();
        }
        return absl::OkStatus();
    }

    absl::Status Finalize(const TransferResult& result, bool use_atomic) override {
        errno = 0;
        local_stream_.flush();
        if (!local_stream_.good()) {
            return absl::InternalError(absl::StrCat("Failed flushing local file ", write_target_,
                                                    ": ", FormatErrno(errno)));
        }
        errno = 0;
        local_stream_.close();
        if (local_stream_.fail()) {
            return absl::InternalError(absl::StrCat("Failed closing local file ", write_target_,
                                                    ": ", FormatErrno(errno)));
        }

        if (options_.preserve_mode && remote_attrs_.has_permissions) {
            ApplyLocalPermissions(write_target_, remote_attrs_.permissions);
        }
        if (options_.preserve_mtime && remote_attrs_.has_mtime) {
            ApplyLocalModTime(write_target_, remote_attrs_.mtime);
        }

        absl::Status remote_close_st = remote_handle_.Close();
        if (!remote_close_st.ok()) {
            YSFTP_LOG_DEBUG << "Remote read handle close failed after complete download: "
                            << remote_close_st;
        }

        if (use_atomic) {
            absl::Status rename_st = AtomicReplaceLocalFile(write_target_, result.local_path);
            if (!rename_st.ok()) {
                return rename_st;
            }
        }
        part_created_ = false;
        return absl::OkStatus();
    }

    void CleanupOnFailure(bool use_atomic,
                          const absl::Status& /*failure_status*/) noexcept override {
        remote_handle_.Close().IgnoreError();
        try {
            if (local_stream_.is_open()) {
                local_stream_.close();
            }
        } catch (...) {  // NOLINT(bugprone-empty-catch): noexcept cleanup path.
        }
        if (use_atomic && part_created_) {
            RemoveLocalFileNoexcept(write_target_);
        }
        part_created_ = false;
    }

private:
    SftpConnection& conn_;
    std::string remote_path_;
    std::string local_path_;
    const TransferOptions& options_;
    const FileAttributes* prefetched_attrs_ = nullptr;

    FileAttributes remote_attrs_;
    std::uint64_t start_offset_ = 0;
    std::fstream local_stream_;
    std::string write_target_;
    bool part_created_ = false;
    SftpHandle remote_handle_;
};

}  // namespace

TransferResult ExecuteFileUpload(SftpConnection& conn, absl::string_view local_path,
                                 absl::string_view remote_path, const TransferOptions& options) {
    UploadFileTransfer transfer(conn, local_path, remote_path, options);
    TransferResult res = transfer.Execute(conn.server().name, TransferAction::kUpload, options);
    if (IsTransportBroken(res.status)) {
        conn.Close();
    }
    return res;
}

TransferResult ExecuteFileDownload(SftpConnection& conn, absl::string_view remote_path,
                                   absl::string_view local_path, const TransferOptions& options,
                                   const FileAttributes* prefetched_attrs) {
    DownloadFileTransfer transfer(conn, remote_path, local_path, options, prefetched_attrs);
    TransferResult res = transfer.Execute(conn.server().name, TransferAction::kDownload, options);
    if (IsTransportBroken(res.status)) {
        conn.Close();
    }
    return res;
}

}  // namespace ysftp
