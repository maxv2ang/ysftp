#include "ysftp/transfer/connection.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/types/span.h"
#include "ysftp/transfer/conflict.h"
#include "ysftp/transfer/file_transfer_template.h"
#include "ysftp/util/glob.h"
#include "ysftp/util/local_walk.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

constexpr std::size_t kMinIoBufferBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxDownloadReadBytes = std::size_t{512} * 1024;
constexpr std::size_t kMinDownloadReadBytes = std::size_t{32} * 1024;

// Lazily grows a connection's reusable I/O buffer up to max_bytes without shrinking,
// avoiding 4 MiB upfront allocations on connections that only transfer small files.
void EnsureIoBufferCapacity(std::vector<char>* buf, std::uint64_t expected_bytes,
                            std::size_t max_bytes) {
    const std::size_t desired =
        expected_bytes >= max_bytes
            ? max_bytes
            : std::max(kMinIoBufferBytes, static_cast<std::size_t>(expected_bytes));
    if (buf->size() < desired) {
        buf->resize(desired);
    }
}

void ApplyLocalModTime(const std::string& path, std::uint64_t mtime) {
    struct timespec times[2];
    times[0].tv_sec = static_cast<std::time_t>(mtime);
    times[0].tv_nsec = 0;
    times[1].tv_sec = static_cast<std::time_t>(mtime);
    times[1].tv_nsec = 0;
    if (::utimensat(AT_FDCWD, path.c_str(), times, 0) != 0) {
        YSFTP_LOG_DEBUG << "Failed to preserve mtime on " << path << ": " << std::strerror(errno);
    }
}

void ApplyLocalPermissions(const std::string& path, std::uint32_t permissions) {
    const mode_t mode = static_cast<mode_t>(permissions & 0777U);
    if (mode != 0 && ::chmod(path.c_str(), mode) != 0) {
        YSFTP_LOG_DEBUG << "Failed to preserve permissions on " << path << ": "
                        << std::strerror(errno);
    }
}

bool IsTransportBroken(const absl::Status& status) {
    return absl::IsUnavailable(status) || absl::IsDeadlineExceeded(status) ||
           absl::IsCancelled(status);
}

TransferResult MakeErrorResult(absl::string_view server_name, TransferAction action,
                               std::string local_path, std::string remote_path, absl::Status status,
                               absl::Time start) {
    TransferResult res;
    res.server_name = std::string(server_name);
    res.action = action;
    res.local_path = std::move(local_path);
    res.remote_path = std::move(remote_path);
    res.elapsed = absl::Now() - start;
    res.status = std::move(status);
    return res;
}

absl::StatusOr<std::filesystem::path> ResolveDownloadLocalRoot(absl::string_view remote_root,
                                                               absl::string_view local_path) {
    if (!local_path.empty()) {
        return std::filesystem::path(ExpandLocalTilde(local_path)).lexically_normal();
    }
    const absl::string_view base = RemoteBasename(remote_root);
    if (base.empty() || base == "/" || base == "." || base == "..") {
        return absl::InvalidArgumentError(
            absl::StrCat("Cannot infer local directory name for remote path: ", remote_root));
    }
    return std::filesystem::path(".") / std::string(base);
}

enum class RemoteEntryKind {
    kSkip,
    kDirectory,
    kRegularFile,
    kError,
};

struct ResolvedRemoteEntry {
    RemoteEntryKind kind = RemoteEntryKind::kSkip;
    std::string rel_posix;
    std::string child_remote;
    FileAttributes attrs;
    absl::Status error;
};

ResolvedRemoteEntry ResolveRemoteDirEntry(SftpClient& sftp, absl::string_view parent_remote,
                                          absl::string_view parent_rel, const DirEntry& entry,
                                          const TransferOptions& options,
                                          absl::flat_hash_set<std::string>* visited_remote_dirs) {
    ResolvedRemoteEntry out;
    if (entry.name.empty() || absl::StrContains(entry.name, '/')) {
        out.kind = RemoteEntryKind::kError;
        out.error = absl::PermissionDeniedError(
            absl::StrCat("Rejected unsafe remote entry name: ", entry.name));
        return out;
    }

    out.rel_posix = parent_rel.empty() ? entry.name : absl::StrCat(parent_rel, "/", entry.name);
    if (HasPathTraversal(out.rel_posix)) {
        out.kind = RemoteEntryKind::kError;
        out.error = absl::PermissionDeniedError(
            absl::StrCat("Rejected path traversal in remote entry: ", out.rel_posix));
        return out;
    }

    out.child_remote = JoinRemotePath(parent_remote, entry.name);
    FileAttributes attrs = entry.attrs;
    if (attrs.is_symlink) {
        if (!options.follow_symlinks) {
            YSFTP_LOG_DEBUG << "Skipping remote symlink: " << out.child_remote;
            return out;
        }
        auto target_st = sftp.Stat(out.child_remote);
        if (!target_st.ok()) {
            if (IsTransportBroken(target_st.status())) {
                out.kind = RemoteEntryKind::kError;
                out.error = target_st.status();
                return out;
            }
            YSFTP_LOG_DEBUG << "Skipping broken/unreadable remote symlink " << out.child_remote
                            << ": " << target_st.status();
            return out;
        }
        attrs = *target_st;
    }

    if (attrs.is_dir) {
        if (IsDirectoryExcluded(out.rel_posix, options.exclude)) {
            return out;
        }
        if (options.follow_symlinks && visited_remote_dirs != nullptr) {
            auto real = sftp.RealPath(out.child_remote);
            if (!real.ok()) {
                if (IsTransportBroken(real.status())) {
                    out.kind = RemoteEntryKind::kError;
                    out.error = real.status();
                    return out;
                }
                YSFTP_LOG_DEBUG << "Skipping unresolved remote directory " << out.child_remote
                                << ": " << real.status();
                return out;
            }
            if (!visited_remote_dirs->insert(*real).second) {
                YSFTP_LOG_DEBUG << "Skipping cyclic remote directory symlink: " << out.child_remote
                                << " -> " << *real;
                return out;
            }
        }
        out.kind = RemoteEntryKind::kDirectory;
        return out;
    }

    if (attrs.is_regular && MatchesPathFilters(out.rel_posix, options.include, options.exclude)) {
        out.kind = RemoteEntryKind::kRegularFile;
        out.attrs = attrs;
    }
    return out;
}

class UploadFileTransfer final : public FileTransferTemplate {
public:
    UploadFileTransfer(SftpConnection* conn, const std::unique_ptr<SshSession>* ssh_slot,
                       const std::unique_ptr<SftpClient>* sftp_slot, const std::string* remote_home,
                       const absl::Notification* cancel, std::vector<char>* io_buffer,
                       absl::string_view local_path, absl::string_view remote_path,
                       const TransferOptions& options)
        : conn_(conn),
          ssh_slot_(ssh_slot),
          sftp_slot_(sftp_slot),
          remote_home_(remote_home),
          cancel_(cancel),
          io_buffer_(io_buffer),
          local_path_(local_path),
          remote_path_(remote_path),
          options_(options) {}

protected:
    absl::Status Prepare(TransferResult* result, FileMetadata* src_meta,
                         FileMetadata* dst_meta) override {
        result->local_path = ExpandLocalTilde(local_path_);
        result->remote_path = remote_path_;

        struct stat local_st{};
        if (::stat(result->local_path.c_str(), &local_st) != 0) {
            const int err = errno;
            if (err == ENOENT || err == ENOTDIR) {
                return absl::NotFoundError(
                    absl::StrCat("Local source file not found: ", result->local_path));
            }
            if (err == EACCES) {
                return absl::PermissionDeniedError(absl::StrCat(
                    "Cannot access local source ", result->local_path, ": ", std::strerror(err)));
            }
            return absl::InternalError(absl::StrCat("Cannot stat local source ", result->local_path,
                                                    ": ", std::strerror(err)));
        }
        if (S_ISDIR(local_st.st_mode)) {
            return absl::InvalidArgumentError(
                absl::StrCat("Use PutPath() for directory upload: ", result->local_path));
        }
        if (!S_ISREG(local_st.st_mode)) {
            return absl::InvalidArgumentError(
                absl::StrCat("Local source is not a regular file: ", result->local_path));
        }
        src_meta->exists = true;
        src_meta->size = static_cast<std::uint64_t>(local_st.st_size);
        src_meta->mtime = static_cast<std::uint64_t>(local_st.st_mtime);
        const long perms = static_cast<long>(local_st.st_mode & 0777);
        local_mode_ = perms != 0 ? perms : static_cast<long>(defaults::kDefaultRemoteFileMode);
        src_size_ = src_meta->size;
        src_mtime_ = src_meta->mtime;

        absl::Status conn_st = conn_->EnsureConnected();
        if (!conn_st.ok()) {
            return conn_st;
        }
        SftpClient* sftp = sftp_slot_->get();

        const bool remote_is_concrete_path =
            !remote_path_.empty() && remote_path_.back() != '/' && remote_path_ != "~";

        // Fast path: destination is a known file path and overwrite ignores destination metadata,
        // so no remote Stat round-trip is needed at all.
        if (options_.remote_is_exact_file && options_.on_exists == ConflictPolicy::kOverwrite &&
            remote_is_concrete_path) {
            auto exact = ResolveUploadRemotePath(result->local_path, remote_path_, *remote_home_,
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
            auto probe = ResolveUploadRemotePath(result->local_path, remote_path_, *remote_home_,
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
                ResolveUploadRemotePath(result->local_path, remote_path_, *remote_home_, dst_kind);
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
            return (*sftp_slot_)->EnsureDir(parent);
        }
        return absl::OkStatus();
    }

    absl::Status OpenEndpoints(const TransferResult& result, bool is_resume, bool use_atomic,
                               std::uint64_t start_offset) override {
        local_fp_ = std::fopen(result.local_path.c_str(), "rb");
        if (local_fp_ == nullptr) {
            return absl::PermissionDeniedError(absl::StrCat(
                "Cannot open local file ", result.local_path, ": ", std::strerror(errno)));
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

        auto handle = (*sftp_slot_)->OpenFile(write_target_, open_flags, mode);
        if (!handle.ok()) {
            return handle.status();
        }
        remote_handle_ = std::move(*handle);
        part_created_ = use_atomic;

        if (is_resume) {
            if (::fseeko(local_fp_, static_cast<off_t>(start_offset), SEEK_SET) != 0) {
                return absl::InternalError(absl::StrCat("fseeko() failed on ", result.local_path,
                                                        ": ", std::strerror(errno)));
            }
            remote_handle_.Seek(start_offset);
        }
        const std::uint64_t remaining =
            (is_resume && src_size_ > start_offset) ? (src_size_ - start_offset) : src_size_;
        EnsureIoBufferCapacity(io_buffer_, remaining, defaults::kBufferSizeBytes);
        return absl::OkStatus();
    }

    std::string ProgressLabel(const TransferResult& result) const override {
        return absl::StrCat("[", result.server_name, "] up ", RemoteBasename(result.remote_path));
    }

    absl::Status StreamData(TransferStreamObserver& observer,
                            std::uint64_t* bytes_transferred) override {
        const std::size_t refill_threshold = io_buffer_->size() / 2;
        std::size_t offset = 0;
        std::size_t buffered = 0;
        bool eof = false;

        while (!eof || offset < buffered) {
            if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
                return absl::CancelledError("Upload cancelled");
            }

            std::size_t pending = buffered - offset;
            if (!eof && pending < refill_threshold && pending < io_buffer_->size()) {
                if (pending > 0 && offset > 0) {
                    std::memmove(io_buffer_->data(), io_buffer_->data() + offset, pending);
                }
                offset = 0;
                buffered = pending;

                const std::size_t to_read = io_buffer_->size() - buffered;
                const std::size_t nread =
                    std::fread(io_buffer_->data() + buffered, 1, to_read, local_fp_);
                buffered += nread;
                if (nread < to_read) {
                    if (std::ferror(local_fp_) != 0) {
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
                remote_handle_.Write(absl::MakeConstSpan(io_buffer_->data() + offset, pending));
            if (!nwritten.ok()) {
                return nwritten.status();
            }
            if (*nwritten == 0) {
                return absl::InternalError("SFTP write returned 0 bytes");
            }

            absl::Status obs_st =
                observer.OnChunk(absl::string_view(io_buffer_->data() + offset, *nwritten));
            if (!obs_st.ok()) {
                return obs_st;
            }
            *bytes_transferred += *nwritten;
            offset += *nwritten;
            if (offset == buffered) {
                offset = 0;
                buffered = 0;
            }

            (*ssh_slot_)->MaybeSendKeepalive();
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
            absl::Status rename_st = (*sftp_slot_)->Rename(write_target_, result.remote_path);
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
        if (use_atomic && part_created_ && *sftp_slot_ != nullptr &&
            !IsTransportBroken(failure_status)) {
            (*sftp_slot_)->Unlink(write_target_).IgnoreError();
        }
        part_created_ = false;
    }

private:
    void CloseLocalFile() noexcept {
        if (local_fp_ != nullptr) {
            std::fclose(local_fp_);
            local_fp_ = nullptr;
        }
    }

    SftpConnection* conn_ = nullptr;
    const std::unique_ptr<SshSession>* ssh_slot_ = nullptr;
    const std::unique_ptr<SftpClient>* sftp_slot_ = nullptr;
    const std::string* remote_home_ = nullptr;
    const absl::Notification* cancel_ = nullptr;
    std::vector<char>* io_buffer_ = nullptr;
    std::string local_path_;
    std::string remote_path_;
    const TransferOptions& options_;

    long local_mode_ = static_cast<long>(defaults::kDefaultRemoteFileMode);
    std::uint64_t src_size_ = 0;
    std::uint64_t src_mtime_ = 0;
    std::FILE* local_fp_ = nullptr;
    std::string write_target_;
    bool part_created_ = false;
    SftpHandle remote_handle_;
};

class DownloadFileTransfer final : public FileTransferTemplate {
public:
    DownloadFileTransfer(SftpConnection* conn, const std::unique_ptr<SshSession>* ssh_slot,
                         const std::unique_ptr<SftpClient>* sftp_slot,
                         const std::string* remote_home, const absl::Notification* cancel,
                         std::vector<char>* io_buffer, absl::string_view remote_path,
                         absl::string_view local_path, const TransferOptions& options,
                         const FileAttributes* prefetched_attrs = nullptr)
        : conn_(conn),
          ssh_slot_(ssh_slot),
          sftp_slot_(sftp_slot),
          remote_home_(remote_home),
          cancel_(cancel),
          io_buffer_(io_buffer),
          remote_path_(remote_path),
          local_path_(local_path),
          options_(options),
          prefetched_attrs_(prefetched_attrs) {}

protected:
    absl::Status Prepare(TransferResult* result, FileMetadata* src_meta,
                         FileMetadata* dst_meta) override {
        result->remote_path = remote_path_;
        result->local_path = local_path_;

        absl::Status conn_st = conn_->EnsureConnected();
        if (!conn_st.ok()) {
            return conn_st;
        }

        if (remote_path_ == "~") {
            result->remote_path = *remote_home_;
        } else if (remote_path_.size() >= 2 && remote_path_[0] == '~' && remote_path_[1] == '/') {
            result->remote_path =
                JoinRemotePath(*remote_home_, absl::string_view(remote_path_).substr(2));
        } else if (!remote_path_.empty() && remote_path_.front() != '/') {
            result->remote_path = JoinRemotePath(*remote_home_, remote_path_);
        } else {
            result->remote_path = NormalizeRemotePath(remote_path_);
        }

        if (prefetched_attrs_ != nullptr && prefetched_attrs_->has_size &&
            prefetched_attrs_->has_mtime && !prefetched_attrs_->is_dir &&
            (!options_.preserve_mode || prefetched_attrs_->has_permissions)) {
            remote_attrs_ = *prefetched_attrs_;
        } else {
            auto st = (*sftp_slot_)->Stat(result->remote_path);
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

        std::error_code ec;
        const std::string expanded_local = ExpandLocalTilde(local_path_);
        const DestinationKind dst_kind =
            (!expanded_local.empty() && std::filesystem::is_directory(expanded_local, ec) && !ec)
                ? DestinationKind::kDirectory
                : DestinationKind::kAuto;
        auto resolved_local = ResolveDownloadLocalPath(result->remote_path, local_path_, dst_kind);
        if (!resolved_local.ok()) {
            return resolved_local.status();
        }
        result->local_path = std::move(*resolved_local);

        struct stat dst_st{};
        if (::stat(result->local_path.c_str(), &dst_st) == 0) {
            if (S_ISDIR(dst_st.st_mode)) {
                return absl::FailedPreconditionError(
                    absl::StrCat("Local destination is a directory: ", result->local_path));
            }
            if (S_ISREG(dst_st.st_mode)) {
                dst_meta->exists = true;
                dst_meta->size = static_cast<std::uint64_t>(dst_st.st_size);
                dst_meta->mtime = static_cast<std::uint64_t>(dst_st.st_mtime);
            }
        }
        return absl::OkStatus();
    }

    absl::Status EnsureParentDirectory(const TransferResult& result) override {
        const std::filesystem::path parent = std::filesystem::path(result.local_path).parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                return absl::PermissionDeniedError(absl::StrCat(
                    "Cannot create local directory ", parent.string(), ": ", ec.message()));
            }
        }
        return absl::OkStatus();
    }

    absl::Status OpenEndpoints(const TransferResult& result, bool is_resume, bool use_atomic,
                               std::uint64_t start_offset) override {
        auto handle = (*sftp_slot_)->OpenFile(result.remote_path, LIBSSH2_FXF_READ, 0);
        if (!handle.ok()) {
            return handle.status();
        }
        remote_handle_ = std::move(*handle);

        write_target_ = use_atomic ? absl::StrCat(result.local_path, defaults::kPartFileSuffix)
                                   : result.local_path;

        local_fp_ = std::fopen(write_target_.c_str(), is_resume ? "r+b" : "wb");
        if (local_fp_ == nullptr) {
            return absl::PermissionDeniedError(absl::StrCat(
                "Cannot open local file ", write_target_, " for writing: ", std::strerror(errno)));
        }
        part_created_ = use_atomic;

        start_offset_ = is_resume ? start_offset : 0;
        if (is_resume) {
            if (::fseeko(local_fp_, static_cast<off_t>(start_offset), SEEK_SET) != 0) {
                return absl::InternalError(
                    absl::StrCat("fseeko() failed on ", write_target_, ": ", std::strerror(errno)));
            }
            remote_handle_.Seek(start_offset);
        }
        const std::uint64_t remaining =
            (remote_attrs_.size > start_offset_) ? (remote_attrs_.size - start_offset_) : 0;
        EnsureIoBufferCapacity(io_buffer_, remaining, kMaxDownloadReadBytes);
        return absl::OkStatus();
    }

    std::string ProgressLabel(const TransferResult& result) const override {
        return absl::StrCat("[", result.server_name, "] dn ", RemoteBasename(result.remote_path));
    }

    absl::Status StreamData(TransferStreamObserver& observer,
                            std::uint64_t* bytes_transferred) override {
        for (;;) {
            if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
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
                std::min(io_buffer_->size(), std::max(desired, kMinDownloadReadBytes));

            auto nread = remote_handle_.Read(absl::MakeSpan(io_buffer_->data(), read_len));
            if (!nread.ok()) {
                return nread.status();
            }
            if (*nread == 0) {
                break;  // EOF.
            }

            const std::size_t nwritten = std::fwrite(io_buffer_->data(), 1, *nread, local_fp_);
            if (nwritten != *nread) {
                return absl::InternalError(absl::StrCat("Failed writing local file ", write_target_,
                                                        ": ", std::strerror(errno)));
            }

            absl::Status obs_st = observer.OnChunk(absl::string_view(io_buffer_->data(), *nread));
            if (!obs_st.ok()) {
                return obs_st;
            }
            *bytes_transferred += *nread;
            (*ssh_slot_)->MaybeSendKeepalive();
        }
        return absl::OkStatus();
    }

    absl::Status Finalize(const TransferResult& result, bool use_atomic) override {
        if (std::fflush(local_fp_) != 0) {
            return absl::InternalError(absl::StrCat("Failed flushing local file ", write_target_,
                                                    ": ", std::strerror(errno)));
        }
        const int close_rc = std::fclose(local_fp_);
        local_fp_ = nullptr;
        if (close_rc != 0) {
            return absl::InternalError(absl::StrCat("Failed closing local file ", write_target_,
                                                    ": ", std::strerror(errno)));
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
            std::error_code ec;
            std::filesystem::rename(write_target_, result.local_path, ec);
            if (ec) {
                return absl::InternalError(absl::StrCat("Failed renaming ", write_target_, " -> ",
                                                        result.local_path, ": ", ec.message()));
            }
        }
        part_created_ = false;
        return absl::OkStatus();
    }

    void CleanupOnFailure(bool use_atomic,
                          const absl::Status& /*failure_status*/) noexcept override {
        remote_handle_.Close().IgnoreError();
        if (local_fp_ != nullptr) {
            std::fclose(local_fp_);
            local_fp_ = nullptr;
        }
        if (use_atomic && part_created_) {
            (void)::unlink(write_target_.c_str());
        }
        part_created_ = false;
    }

private:
    SftpConnection* conn_ = nullptr;
    const std::unique_ptr<SshSession>* ssh_slot_ = nullptr;
    const std::unique_ptr<SftpClient>* sftp_slot_ = nullptr;
    const std::string* remote_home_ = nullptr;
    const absl::Notification* cancel_ = nullptr;
    std::vector<char>* io_buffer_ = nullptr;
    std::string remote_path_;
    std::string local_path_;
    const TransferOptions& options_;
    const FileAttributes* prefetched_attrs_ = nullptr;

    FileAttributes remote_attrs_;
    std::uint64_t start_offset_ = 0;
    std::FILE* local_fp_ = nullptr;
    std::string write_target_;
    bool part_created_ = false;
    SftpHandle remote_handle_;
};

}  // namespace

SftpConnection::SftpConnection(ServerConfig server, const absl::Notification* cancel)
    : server_(std::move(server)), cancel_(cancel) {}

SftpConnection::~SftpConnection() {
    Close();
}

absl::Status SftpConnection::EnsureConnected() {
    if (is_connected()) {
        return absl::OkStatus();
    }

    auto ssh = SshSession::Connect(server_, cancel_);
    if (!ssh.ok()) {
        return ssh.status();
    }
    auto ssh_ptr = std::make_unique<SshSession>(std::move(*ssh));

    auto sftp = SftpClient::Open(ssh_ptr.get());
    if (!sftp.ok()) {
        return sftp.status();
    }
    auto sftp_ptr = std::make_unique<SftpClient>(std::move(*sftp));

    auto home = sftp_ptr->RealPath(".");
    if (!home.ok()) {
        return home.status();
    }

    ssh_ = std::move(ssh_ptr);
    sftp_ = std::move(sftp_ptr);
    remote_home_ = std::move(*home);
    return absl::OkStatus();
}

void SftpConnection::Close() {
    // Destroy SFTP before SSH session.
    sftp_.reset();
    ssh_.reset();
    remote_home_.clear();
}

TransferResult SftpConnection::PutFile(absl::string_view local_path, absl::string_view remote_path,
                                       const TransferOptions& options) {
    UploadFileTransfer transfer(this, &ssh_, &sftp_, &remote_home_, cancel_, &io_buffer_,
                                local_path, remote_path, options);
    return transfer.Execute(server_.name, TransferAction::kUpload, options);
}

TransferResult SftpConnection::GetFile(absl::string_view remote_path, absl::string_view local_path,
                                       const TransferOptions& options) {
    DownloadFileTransfer transfer(this, &ssh_, &sftp_, &remote_home_, cancel_, &io_buffer_,
                                  remote_path, local_path, options);
    return transfer.Execute(server_.name, TransferAction::kDownload, options);
}

std::string SftpConnection::ResolveRemoteDirectoryRoot(absl::string_view remote_path,
                                                       absl::string_view fallback_dir_name) const {
    if (remote_path.empty()) {
        return JoinRemotePath(remote_home_, fallback_dir_name);
    }
    if (remote_path == "~") {
        return remote_home_;
    }
    if (absl::StartsWith(remote_path, "~/")) {
        return JoinRemotePath(remote_home_, remote_path.substr(2));
    }
    if (remote_path.front() != '/') {
        return JoinRemotePath(remote_home_, remote_path);
    }
    return NormalizeRemotePath(remote_path);
}

TransferResult SftpConnection::EnsureRemoteDir(absl::string_view local_path,
                                               absl::string_view remote_path) {
    const absl::Time start = absl::Now();
    absl::Status conn_status = EnsureConnected();
    if (!conn_status.ok()) {
        return MakeErrorResult(server_.name, TransferAction::kUpload, std::string(local_path),
                               std::string(remote_path), std::move(conn_status), start);
    }

    const std::string remote_dir = ResolveRemoteDirectoryRoot(remote_path, ".");
    absl::Status mk_st = sftp_->EnsureDir(remote_dir);
    if (!mk_st.ok()) {
        if (IsTransportBroken(mk_st)) {
            Close();
        }
        return MakeErrorResult(server_.name, TransferAction::kUpload, std::string(local_path),
                               remote_dir, std::move(mk_st), start);
    }

    TransferResult res;
    res.server_name = server_.name;
    res.action = TransferAction::kUpload;
    res.local_path = std::string(local_path);
    res.remote_path = remote_dir;
    res.elapsed = absl::Now() - start;
    res.status = absl::OkStatus();
    return res;
}

std::vector<TransferResult> SftpConnection::PutPath(absl::string_view local_path,
                                                    absl::string_view remote_path,
                                                    const TransferOptions& options) {
    const absl::Time start = absl::Now();
    const std::string expanded_local = ExpandLocalTilde(local_path);
    std::error_code ec;
    const bool is_dir = std::filesystem::is_directory(expanded_local, ec) && !ec;
    if (!is_dir) {
        return {PutFile(local_path, remote_path, options)};
    }

    absl::Status conn_status = EnsureConnected();
    if (!conn_status.ok()) {
        return {MakeErrorResult(server_.name, TransferAction::kUpload, expanded_local,
                                std::string(remote_path), std::move(conn_status), start)};
    }

    std::string fallback_name;
    if (remote_path.empty()) {
        fallback_name = InferLocalDirFallbackName(expanded_local);
        if (fallback_name.empty()) {
            return {MakeErrorResult(
                server_.name, TransferAction::kUpload, expanded_local, "",
                absl::InvalidArgumentError(absl::StrCat(
                    "Cannot infer remote directory name for local path: ", expanded_local)),
                start)};
        }
    }
    const std::string remote_root = ResolveRemoteDirectoryRoot(remote_path, fallback_name);

    if (defaults::kAutoCreateDirs) {
        absl::Status root_mk = sftp_->EnsureDir(remote_root);
        if (!root_mk.ok()) {
            if (IsTransportBroken(root_mk)) {
                Close();
            }
            return {MakeErrorResult(server_.name, TransferAction::kUpload, expanded_local,
                                    remote_root, std::move(root_mk), start)};
        }
    }

    LocalWalkOptions walk_opts;
    walk_opts.include = options.include;
    walk_opts.exclude = options.exclude;
    walk_opts.follow_symlinks = options.follow_symlinks;
    walk_opts.cancel = cancel_;

    const LocalWalkResult walk = WalkLocalDirectory(expanded_local, walk_opts);

    TransferOptions file_opts = options;
    file_opts.remote_is_exact_file = true;

    std::vector<TransferResult> results;
    results.reserve(walk.errors.size() + walk.entries.size());
    for (const LocalWalkError& err : walk.errors) {
        results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload, err.path.string(),
                                          remote_root, err.status, start));
    }
    if (walk.cancelled) {
        results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload, expanded_local,
                                          remote_root, absl::CancelledError("Upload cancelled"),
                                          start));
        return results;
    }

    for (const LocalWalkEntry& entry : walk.entries) {
        if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
            results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload,
                                              entry.full_path.string(), remote_root,
                                              absl::CancelledError("Upload cancelled"), start));
            break;
        }

        if (entry.is_empty_dir) {
            if (defaults::kAutoCreateDirs) {
                const std::string empty_remote = JoinRemotePath(remote_root, entry.rel_posix);
                absl::Status mk_st = sftp_->EnsureDir(empty_remote);
                if (!mk_st.ok()) {
                    const bool broken = IsTransportBroken(mk_st);
                    results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload,
                                                      entry.full_path.string(), empty_remote,
                                                      std::move(mk_st), start));
                    if (broken) {
                        Close();
                        break;
                    }
                }
            }
            continue;
        }

        const std::string dst_file = JoinRemotePath(remote_root, entry.rel_posix);
        TransferResult file_res = PutFile(entry.full_path.string(), dst_file, file_opts);
        const bool broken = IsTransportBroken(file_res.status);
        results.push_back(std::move(file_res));
        if (broken) {
            Close();
            break;
        }
    }

    return results;
}

std::vector<TransferResult> SftpConnection::GetPath(absl::string_view remote_path,
                                                    absl::string_view local_path,
                                                    const TransferOptions& options) {
    const absl::Time start = absl::Now();
    absl::Status conn_status = EnsureConnected();
    if (!conn_status.ok()) {
        return {MakeErrorResult(server_.name, TransferAction::kDownload, std::string(local_path),
                                std::string(remote_path), std::move(conn_status), start)};
    }

    const std::string remote_root = ResolveRemoteDirectoryRoot(remote_path, ".");
    auto root_stat = sftp_->Stat(remote_root);
    if (!root_stat.ok()) {
        if (IsTransportBroken(root_stat.status())) {
            Close();
        }
        return {MakeErrorResult(server_.name, TransferAction::kDownload, std::string(local_path),
                                remote_root, root_stat.status(), start)};
    }
    if (!root_stat->is_dir) {
        return {GetFile(remote_path, local_path, options)};
    }

    auto local_root_or = ResolveDownloadLocalRoot(remote_root, local_path);
    if (!local_root_or.ok()) {
        return {MakeErrorResult(server_.name, TransferAction::kDownload, "", remote_root,
                                local_root_or.status(), start)};
    }
    const std::filesystem::path local_root = std::move(*local_root_or);

    std::error_code ec;
    if (defaults::kAutoCreateDirs) {
        std::filesystem::create_directories(local_root, ec);
        if (ec) {
            return {MakeErrorResult(
                server_.name, TransferAction::kDownload, local_root.string(), remote_root,
                absl::PermissionDeniedError(absl::StrCat("Cannot create local directory ",
                                                         local_root.string(), ": ", ec.message())),
                start)};
        }
    }

    absl::flat_hash_set<std::string> visited_remote_dirs;
    if (options.follow_symlinks) {
        auto root_real = sftp_->RealPath(remote_root);
        visited_remote_dirs.insert(root_real.ok() ? *root_real : remote_root);
    }

    std::vector<TransferResult> results;
    struct PendingRemoteDir {
        std::string remote_dir;
        std::string rel_posix;
    };
    std::deque<PendingRemoteDir> queue;
    queue.push_back(PendingRemoteDir{remote_root, ""});

    bool transport_aborted = false;
    while (!queue.empty() && !transport_aborted) {
        if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
            results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload,
                                              local_root.string(), remote_root,
                                              absl::CancelledError("Download cancelled"), start));
            break;
        }

        const PendingRemoteDir current = std::move(queue.front());
        queue.pop_front();

        auto entries = sftp_->ListDir(current.remote_dir);
        if (!entries.ok()) {
            const bool broken = IsTransportBroken(entries.status());
            results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload,
                                              local_root.string(), current.remote_dir,
                                              entries.status(), start));
            if (broken) {
                Close();
                break;
            }
            continue;
        }

        bool has_children = false;
        for (const DirEntry& entry : *entries) {
            if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
                results.push_back(MakeErrorResult(
                    server_.name, TransferAction::kDownload, local_root.string(),
                    current.remote_dir, absl::CancelledError("Download cancelled"), start));
                return results;
            }

            ResolvedRemoteEntry resolved =
                ResolveRemoteDirEntry(*sftp_, current.remote_dir, current.rel_posix, entry, options,
                                      &visited_remote_dirs);
            if (resolved.kind == RemoteEntryKind::kSkip) {
                continue;
            }
            if (resolved.kind == RemoteEntryKind::kError) {
                const bool broken = IsTransportBroken(resolved.error);
                const std::string err_remote =
                    resolved.child_remote.empty() ? current.remote_dir : resolved.child_remote;
                results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload,
                                                  local_root.string(), err_remote,
                                                  std::move(resolved.error), start));
                if (broken) {
                    Close();
                    transport_aborted = true;
                    break;
                }
                continue;
            }

            has_children = true;
            if (resolved.kind == RemoteEntryKind::kDirectory) {
                queue.push_back(PendingRemoteDir{std::move(resolved.child_remote),
                                                 std::move(resolved.rel_posix)});
            } else if (resolved.kind == RemoteEntryKind::kRegularFile) {
                const std::filesystem::path dst_file = local_root / resolved.rel_posix;
                DownloadFileTransfer transfer(this, &ssh_, &sftp_, &remote_home_, cancel_,
                                              &io_buffer_, resolved.child_remote, dst_file.string(),
                                              options, &resolved.attrs);
                TransferResult file_res =
                    transfer.Execute(server_.name, TransferAction::kDownload, options);
                const bool broken = IsTransportBroken(file_res.status);
                results.push_back(std::move(file_res));
                if (broken) {
                    Close();
                    transport_aborted = true;
                    break;
                }
            }
        }

        if (!transport_aborted && !has_children && !current.rel_posix.empty() &&
            options.include.empty() && defaults::kAutoCreateDirs) {
            const std::filesystem::path empty_local = local_root / current.rel_posix;
            std::filesystem::create_directories(empty_local, ec);
            if (ec) {
                results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload,
                                                  empty_local.string(), current.remote_dir,
                                                  absl::PermissionDeniedError(absl::StrCat(
                                                      "Cannot create local directory ",
                                                      empty_local.string(), ": ", ec.message())),
                                                  start));
                ec.clear();
            }
        }
    }

    return results;
}

}  // namespace ysftp
