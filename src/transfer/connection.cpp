#include "ysftp/transfer/connection.h"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/types/span.h"
#include "ysftp/transfer/conflict.h"
#include "ysftp/util/checksum.h"
#include "ysftp/util/glob.h"
#include "ysftp/util/local_walk.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

FileMetadata ReadLocalMetadata(const std::string& path, long* mode_out = nullptr) {
    FileMetadata meta;
    struct stat st{};
    if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        meta.exists = true;
        meta.size = static_cast<std::uint64_t>(st.st_size);
        meta.mtime = static_cast<std::uint64_t>(st.st_mtime);
        if (mode_out != nullptr) {
            const long perms = static_cast<long>(st.st_mode & 0777);
            *mode_out = perms != 0 ? perms : static_cast<long>(defaults::kDefaultRemoteFileMode);
        }
    } else if (mode_out != nullptr) {
        *mode_out = static_cast<long>(defaults::kDefaultRemoteFileMode);
    }
    return meta;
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

}  // namespace

SftpConnection::SftpConnection(ServerConfig server, const absl::Notification* cancel)
    : server_(std::move(server)), cancel_(cancel) {}

SftpConnection::~SftpConnection() {
    Close();
}

void SftpConnection::Close() {
    sftp_.reset();
    ssh_.reset();
    remote_home_.clear();
}

std::vector<char>& SftpConnection::AcquireIoBuffer() {
    if (io_buffer_.size() != defaults::kBufferSizeBytes) {
        io_buffer_.resize(defaults::kBufferSizeBytes);
    }
    return io_buffer_;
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
    if (home.ok() && !home->empty()) {
        remote_home_ = std::move(*home);
    } else {
        remote_home_ = "/";
    }

    ssh_ = std::move(ssh_ptr);
    sftp_ = std::move(sftp_ptr);
    return absl::OkStatus();
}

TransferResult SftpConnection::PutFile(absl::string_view local_path, absl::string_view remote_path,
                                       const TransferOptions& options) {
    const absl::Time start = absl::Now();
    TransferResult result;
    result.server_name = server_.name;
    result.action = TransferAction::kUpload;
    result.local_path = ExpandLocalTilde(local_path);
    result.remote_path = std::string(remote_path);

    auto finish = [&result, start](absl::Status status) -> TransferResult {
        result.status = std::move(status);
        result.elapsed = absl::Now() - start;
        return std::move(result);
    };

    std::error_code ec;
    const bool exists = std::filesystem::exists(result.local_path, ec);
    if (ec) {
        return finish(absl::PermissionDeniedError(
            absl::StrCat("Cannot access local source ", result.local_path, ": ", ec.message())));
    }
    if (!exists) {
        return finish(
            absl::NotFoundError(absl::StrCat("Local source file not found: ", result.local_path)));
    }
    const bool is_dir = std::filesystem::is_directory(result.local_path, ec);
    if (ec) {
        return finish(absl::InternalError(
            absl::StrCat("Cannot stat local source ", result.local_path, ": ", ec.message())));
    }
    if (is_dir) {
        return finish(absl::InvalidArgumentError(
            absl::StrCat("Use PutPath() for directory upload: ", result.local_path)));
    }

    long local_mode = static_cast<long>(defaults::kDefaultRemoteFileMode);
    const FileMetadata src_meta = ReadLocalMetadata(result.local_path, &local_mode);
    if (!src_meta.exists) {
        return finish(absl::InvalidArgumentError(
            absl::StrCat("Local source is not a regular file: ", result.local_path)));
    }
    result.total_bytes = src_meta.size;

    absl::Status conn_status = EnsureConnected();
    if (!conn_status.ok()) {
        return finish(std::move(conn_status));
    }

    DestinationKind dst_kind = DestinationKind::kAuto;
    FileMetadata dst_meta;
    if (!remote_path.empty() && remote_path.back() != '/' && remote_path != "~") {
        auto probe = ResolveUploadRemotePath(result.local_path, remote_path, remote_home_,
                                             DestinationKind::kAuto);
        if (!probe.ok()) {
            return finish(probe.status());
        }
        auto st = sftp_->Stat(*probe);
        if (st.ok()) {
            if (st->is_dir) {
                dst_kind = DestinationKind::kDirectory;
            } else {
                dst_meta.exists = true;
                dst_meta.size = st->size;
                dst_meta.mtime = st->mtime;
            }
        } else if (!absl::IsNotFound(st.status())) {
            return finish(st.status());
        }
    }

    auto resolved_remote =
        ResolveUploadRemotePath(result.local_path, remote_path, remote_home_, dst_kind);
    if (!resolved_remote.ok()) {
        return finish(resolved_remote.status());
    }
    result.remote_path = std::move(*resolved_remote);

    if (!dst_meta.exists) {
        auto st = sftp_->Stat(result.remote_path);
        if (st.ok()) {
            if (st->is_dir) {
                return finish(absl::FailedPreconditionError(
                    absl::StrCat("Remote destination is a directory: ", result.remote_path)));
            }
            dst_meta.exists = true;
            dst_meta.size = st->size;
            dst_meta.mtime = st->mtime;
        } else if (!absl::IsNotFound(st.status())) {
            return finish(st.status());
        }
    }

    const ConflictDecision decision = DecideConflict(options.on_exists, src_meta, dst_meta);
    if (decision.action == ConflictAction::kSkip) {
        result.skipped = true;
        result.skip_reason = decision.reason;
        return finish(absl::OkStatus());
    }
    if (decision.action == ConflictAction::kErrorDstLarger) {
        return finish(absl::FailedPreconditionError(decision.reason));
    }

    if (defaults::kAutoCreateDirs) {
        const absl::string_view parent = RemoteDirname(result.remote_path);
        if (!parent.empty() && parent != "." && parent != "/") {
            absl::Status dir_status = sftp_->EnsureDir(parent);
            if (!dir_status.ok()) {
                return finish(std::move(dir_status));
            }
        }
    }

    std::FILE* fp = std::fopen(result.local_path.c_str(), "rb");
    if (fp == nullptr) {
        return finish(absl::PermissionDeniedError(absl::StrCat(
            "Cannot open local file ", result.local_path, ": ", std::strerror(errno))));
    }
    auto close_local = absl::MakeCleanup([fp] { std::fclose(fp); });

    const bool is_resume = decision.action == ConflictAction::kResume;
    const bool use_atomic = options.atomic_write && !is_resume;
    const std::string write_target =
        use_atomic ? absl::StrCat(result.remote_path, defaults::kPartFileSuffix)
                   : result.remote_path;

    unsigned long open_flags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT;
    if (!is_resume) {
        open_flags |= LIBSSH2_FXF_TRUNC;
    }

    const long mode =
        options.preserve_mode ? local_mode : static_cast<long>(defaults::kDefaultRemoteFileMode);
    // Declare cleanup_part before remote_handle so the handle closes before unlinking on failure.
    bool part_needs_cleanup = false;
    auto cleanup_part = absl::MakeCleanup([this, &part_needs_cleanup, &write_target] {
        if (part_needs_cleanup && sftp_ != nullptr) {
            sftp_->Unlink(write_target).IgnoreError();
        }
    });

    auto remote_handle = sftp_->OpenFile(write_target, open_flags, mode);
    if (!remote_handle.ok()) {
        return finish(remote_handle.status());
    }
    part_needs_cleanup = use_atomic;

    if (is_resume) {
        result.resumed_from = decision.start_offset;
        if (::fseeko(fp, static_cast<off_t>(decision.start_offset), SEEK_SET) != 0) {
            return finish(absl::InternalError(absl::StrCat("fseeko() failed on ", result.local_path,
                                                           ": ", std::strerror(errno))));
        }
        remote_handle->Seek(decision.start_offset);
    }

    std::optional<Sha256Hasher> hasher;
    if (options.compute_sha256 && !is_resume) {
        auto created = Sha256Hasher::Create();
        if (!created.ok()) {
            return finish(created.status());
        }
        hasher = std::move(*created);
    }

    ProgressReporter* progress = options.progress;
    if (progress != nullptr) {
        progress->BeginItem(
            absl::StrCat("[", server_.name, "] up ", RemoteBasename(result.remote_path)),
            src_meta.size, result.resumed_from);
    }
    auto end_progress = absl::MakeCleanup([progress] {
        if (progress != nullptr) {
            progress->EndItem();
        }
    });

    std::vector<char>& buf = AcquireIoBuffer();
    std::size_t buffered = 0;
    bool eof = false;

    while (!eof || buffered > 0) {
        if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
            std::move(cleanup_part).Cancel();
            return finish(absl::CancelledError("Upload cancelled"));
        }

        if (!eof && buffered < buf.size()) {
            const std::size_t to_read = buf.size() - buffered;
            const std::size_t nread = std::fread(buf.data() + buffered, 1, to_read, fp);
            if (nread > 0 && hasher.has_value()) {
                absl::Status hash_st =
                    hasher->Update(absl::string_view(buf.data() + buffered, nread));
                if (!hash_st.ok()) {
                    return finish(std::move(hash_st));
                }
            }
            buffered += nread;
            if (nread < to_read) {
                if (std::ferror(fp) != 0) {
                    return finish(absl::InternalError(
                        absl::StrCat("Error reading local file ", result.local_path)));
                }
                eof = true;
            }
        }

        if (buffered == 0) {
            break;
        }

        auto nwritten = remote_handle->Write(absl::MakeConstSpan(buf.data(), buffered));
        if (!nwritten.ok()) {
            if (IsTransportBroken(nwritten.status())) {
                std::move(cleanup_part).Cancel();
            }
            return finish(nwritten.status());
        }
        if (*nwritten == 0) {
            return finish(absl::InternalError("SFTP write returned 0 bytes"));
        }

        result.bytes_transferred += *nwritten;
        if (progress != nullptr) {
            progress->Update(result.resumed_from + result.bytes_transferred);
        }

        if (*nwritten < buffered) {
            std::memmove(buf.data(), buf.data() + *nwritten, buffered - *nwritten);
            buffered -= *nwritten;
        } else {
            buffered = 0;
        }

        ssh_->MaybeSendKeepalive();
    }

    if (options.preserve_mtime && src_meta.mtime > 0) {
        absl::Status mtime_st = remote_handle->SetModTime(src_meta.mtime);
        if (!mtime_st.ok()) {
            YSFTP_LOG_DEBUG << "Could not preserve remote mtime on " << write_target << ": "
                            << mtime_st;
        }
    }

    absl::Status close_st = remote_handle->Close();
    if (!close_st.ok()) {
        if (IsTransportBroken(close_st)) {
            std::move(cleanup_part).Cancel();
        }
        return finish(std::move(close_st));
    }

    if (use_atomic) {
        absl::Status rename_st = sftp_->Rename(write_target, result.remote_path);
        if (!rename_st.ok()) {
            if (IsTransportBroken(rename_st)) {
                std::move(cleanup_part).Cancel();
            }
            return finish(std::move(rename_st));
        }
    }
    std::move(cleanup_part).Cancel();

    if (hasher.has_value()) {
        auto digest = hasher->FinalizeHex();
        if (digest.ok()) {
            result.sha256 = std::move(*digest);
        }
    }

    return finish(absl::OkStatus());
}

TransferResult SftpConnection::GetFile(absl::string_view remote_path, absl::string_view local_path,
                                       const TransferOptions& options) {
    const absl::Time start = absl::Now();
    TransferResult result;
    result.server_name = server_.name;
    result.action = TransferAction::kDownload;
    result.remote_path = std::string(remote_path);
    result.local_path = std::string(local_path);

    auto finish = [&result, start](absl::Status status) -> TransferResult {
        result.status = std::move(status);
        result.elapsed = absl::Now() - start;
        return std::move(result);
    };

    absl::Status conn_status = EnsureConnected();
    if (!conn_status.ok()) {
        return finish(std::move(conn_status));
    }

    std::string resolved_remote;
    if (remote_path == "~") {
        resolved_remote = remote_home_;
    } else if (remote_path.size() >= 2 && remote_path[0] == '~' && remote_path[1] == '/') {
        resolved_remote = JoinRemotePath(remote_home_, remote_path.substr(2));
    } else if (!remote_path.empty() && remote_path.front() != '/') {
        resolved_remote = JoinRemotePath(remote_home_, remote_path);
    } else {
        resolved_remote = NormalizeRemotePath(remote_path);
    }
    result.remote_path = resolved_remote;

    auto st = sftp_->Stat(result.remote_path);
    if (!st.ok()) {
        return finish(st.status());
    }
    if (st->is_dir) {
        return finish(absl::InvalidArgumentError(
            absl::StrCat("Use GetPath() for directory download: ", result.remote_path)));
    }

    FileMetadata src_meta;
    src_meta.exists = true;
    src_meta.size = st->size;
    src_meta.mtime = st->mtime;
    result.total_bytes = src_meta.size;

    std::error_code ec;
    const std::string expanded_local = ExpandLocalTilde(local_path);
    const DestinationKind dst_kind =
        (!expanded_local.empty() && std::filesystem::is_directory(expanded_local, ec) && !ec)
            ? DestinationKind::kDirectory
            : DestinationKind::kAuto;
    auto resolved_local = ResolveDownloadLocalPath(result.remote_path, local_path, dst_kind);
    if (!resolved_local.ok()) {
        return finish(resolved_local.status());
    }
    result.local_path = std::move(*resolved_local);

    if (std::filesystem::is_directory(result.local_path, ec) && !ec) {
        return finish(absl::FailedPreconditionError(
            absl::StrCat("Local destination is a directory: ", result.local_path)));
    }

    const FileMetadata dst_meta = ReadLocalMetadata(result.local_path);
    const ConflictDecision decision = DecideConflict(options.on_exists, src_meta, dst_meta);
    if (decision.action == ConflictAction::kSkip) {
        result.skipped = true;
        result.skip_reason = decision.reason;
        return finish(absl::OkStatus());
    }
    if (decision.action == ConflictAction::kErrorDstLarger) {
        return finish(absl::FailedPreconditionError(decision.reason));
    }

    if (defaults::kAutoCreateDirs) {
        const std::filesystem::path parent = std::filesystem::path(result.local_path).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                return finish(absl::PermissionDeniedError(absl::StrCat(
                    "Cannot create local directory ", parent.string(), ": ", ec.message())));
            }
        }
    }

    auto remote_handle = sftp_->OpenFile(result.remote_path, LIBSSH2_FXF_READ, 0);
    if (!remote_handle.ok()) {
        return finish(remote_handle.status());
    }

    const bool is_resume = decision.action == ConflictAction::kResume;
    const bool use_atomic = options.atomic_write && !is_resume;
    const std::string write_target =
        use_atomic ? absl::StrCat(result.local_path, defaults::kPartFileSuffix) : result.local_path;

    // Declare part cleanup before fp so the local file is closed before removing .part on error.
    bool part_needs_cleanup = false;
    auto cleanup_part = absl::MakeCleanup([&part_needs_cleanup, &write_target] {
        if (part_needs_cleanup) {
            std::error_code rm_ec;
            std::filesystem::remove(write_target, rm_ec);
        }
    });

    std::FILE* fp = std::fopen(write_target.c_str(), is_resume ? "r+b" : "wb");
    if (fp == nullptr) {
        return finish(absl::PermissionDeniedError(absl::StrCat(
            "Cannot open local file ", write_target, " for writing: ", std::strerror(errno))));
    }
    part_needs_cleanup = use_atomic;
    auto close_local = absl::MakeCleanup([fp] { std::fclose(fp); });

    if (is_resume) {
        result.resumed_from = decision.start_offset;
        if (::fseeko(fp, static_cast<off_t>(decision.start_offset), SEEK_SET) != 0) {
            return finish(absl::InternalError(
                absl::StrCat("fseeko() failed on ", write_target, ": ", std::strerror(errno))));
        }
        remote_handle->Seek(decision.start_offset);
    }

    std::optional<Sha256Hasher> hasher;
    if (options.compute_sha256 && !is_resume) {
        auto created = Sha256Hasher::Create();
        if (!created.ok()) {
            return finish(created.status());
        }
        hasher = std::move(*created);
    }

    ProgressReporter* progress = options.progress;
    if (progress != nullptr) {
        progress->BeginItem(
            absl::StrCat("[", server_.name, "] dn ", RemoteBasename(result.remote_path)),
            src_meta.size, result.resumed_from);
    }
    auto end_progress = absl::MakeCleanup([progress] {
        if (progress != nullptr) {
            progress->EndItem();
        }
    });

    std::vector<char>& buf = AcquireIoBuffer();
    for (;;) {
        if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
            return finish(absl::CancelledError("Download cancelled"));
        }

        auto nread = remote_handle->Read(absl::MakeSpan(buf));
        if (!nread.ok()) {
            return finish(nread.status());
        }
        if (*nread == 0) {
            break;
        }
        if (hasher.has_value()) {
            absl::Status hash_st = hasher->Update(absl::string_view(buf.data(), *nread));
            if (!hash_st.ok()) {
                return finish(std::move(hash_st));
            }
        }
        const std::size_t nwritten = std::fwrite(buf.data(), 1, *nread, fp);
        if (nwritten != *nread) {
            return finish(absl::InternalError(absl::StrCat(
                "Failed writing local file ", write_target, ": ", std::strerror(errno))));
        }
        result.bytes_transferred += *nread;
        if (progress != nullptr) {
            progress->Update(result.resumed_from + result.bytes_transferred);
        }
        ssh_->MaybeSendKeepalive();
    }

    if (std::fflush(fp) != 0) {
        return finish(absl::InternalError(
            absl::StrCat("Failed flushing local file ", write_target, ": ", std::strerror(errno))));
    }

    std::move(close_local).Cancel();
    if (std::fclose(fp) != 0) {
        return finish(absl::InternalError(
            absl::StrCat("Failed closing local file ", write_target, ": ", std::strerror(errno))));
    }

    if (options.preserve_mode && st->has_permissions) {
        ApplyLocalPermissions(write_target, st->permissions);
    }
    if (options.preserve_mtime && st->has_mtime) {
        ApplyLocalModTime(write_target, st->mtime);
    }

    absl::Status remote_close_st = remote_handle->Close();
    if (!remote_close_st.ok()) {
        YSFTP_LOG_DEBUG << "Remote read handle close failed after complete download: "
                        << remote_close_st;
    }

    if (use_atomic) {
        std::filesystem::rename(write_target, result.local_path, ec);
        if (ec) {
            return finish(absl::InternalError(absl::StrCat("Failed renaming ", write_target, " -> ",
                                                           result.local_path, ": ", ec.message())));
        }
    }
    std::move(cleanup_part).Cancel();

    if (hasher.has_value()) {
        auto digest = hasher->FinalizeHex();
        if (digest.ok()) {
            result.sha256 = std::move(*digest);
        }
    }

    return finish(absl::OkStatus());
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
        absl::string_view trimmed_local = expanded_local;
        while (trimmed_local.size() > 1 && trimmed_local.back() == '/') {
            trimmed_local.remove_suffix(1);
        }
        fallback_name = std::filesystem::path(std::string(trimmed_local)).filename().string();
        if (fallback_name.empty() || fallback_name == "." || fallback_name == "..") {
            const std::filesystem::path canon =
                std::filesystem::weakly_canonical(expanded_local, ec);
            if (!ec) {
                fallback_name = canon.filename().string();
            }
        }
        if (fallback_name.empty() || fallback_name == "/" || fallback_name == "." ||
            fallback_name == "..") {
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

    std::vector<TransferResult> results;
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
        TransferResult file_res = PutFile(entry.full_path.string(), dst_file, options);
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

    std::filesystem::path local_root;
    if (local_path.empty()) {
        const absl::string_view base = RemoteBasename(remote_root);
        if (base.empty() || base == "/" || base == "." || base == "..") {
            return {MakeErrorResult(
                server_.name, TransferAction::kDownload, "", remote_root,
                absl::InvalidArgumentError(absl::StrCat(
                    "Cannot infer local directory name for remote path: ", remote_root)),
                start)};
        }
        local_root = std::filesystem::path(".") / std::string(base);
    } else {
        local_root = std::filesystem::path(ExpandLocalTilde(local_path)).lexically_normal();
    }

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
        if (root_real.ok()) {
            visited_remote_dirs.insert(*root_real);
        } else {
            visited_remote_dirs.insert(remote_root);
        }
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

            if (entry.name.empty() || entry.name.find('/') != std::string::npos) {
                results.push_back(
                    MakeErrorResult(server_.name, TransferAction::kDownload, local_root.string(),
                                    current.remote_dir,
                                    absl::PermissionDeniedError(absl::StrCat(
                                        "Rejected unsafe remote entry name: ", entry.name)),
                                    start));
                continue;
            }

            const std::string rel = current.rel_posix.empty()
                                        ? entry.name
                                        : absl::StrCat(current.rel_posix, "/", entry.name);
            if (HasPathTraversal(rel)) {
                results.push_back(
                    MakeErrorResult(server_.name, TransferAction::kDownload, local_root.string(),
                                    current.remote_dir,
                                    absl::PermissionDeniedError(absl::StrCat(
                                        "Rejected path traversal in remote entry: ", rel)),
                                    start));
                continue;
            }

            const std::string child_remote = JoinRemotePath(current.remote_dir, entry.name);
            FileAttributes attrs = entry.attrs;
            if (attrs.is_symlink) {
                if (!options.follow_symlinks) {
                    YSFTP_LOG_DEBUG << "Skipping remote symlink: " << child_remote;
                    continue;
                }
                auto target_st = sftp_->Stat(child_remote);
                if (!target_st.ok()) {
                    if (IsTransportBroken(target_st.status())) {
                        results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload,
                                                          local_root.string(), child_remote,
                                                          target_st.status(), start));
                        Close();
                        transport_aborted = true;
                        break;
                    }
                    YSFTP_LOG_DEBUG << "Skipping broken/unreadable remote symlink " << child_remote
                                    << ": " << target_st.status();
                    continue;
                }
                attrs = *target_st;
            }

            if (attrs.is_dir) {
                if (IsDirectoryExcluded(rel, options.exclude)) {
                    continue;
                }
                if (options.follow_symlinks) {
                    auto real = sftp_->RealPath(child_remote);
                    if (!real.ok()) {
                        if (IsTransportBroken(real.status())) {
                            results.push_back(MakeErrorResult(
                                server_.name, TransferAction::kDownload, local_root.string(),
                                child_remote, real.status(), start));
                            Close();
                            transport_aborted = true;
                            break;
                        }
                        YSFTP_LOG_DEBUG << "Skipping unresolved remote directory " << child_remote
                                        << ": " << real.status();
                        continue;
                    }
                    if (!visited_remote_dirs.insert(*real).second) {
                        YSFTP_LOG_DEBUG
                            << "Skipping cyclic remote directory symlink: " << child_remote
                            << " -> " << *real;
                        continue;
                    }
                }
                has_children = true;
                queue.push_back(PendingRemoteDir{child_remote, rel});
            } else if (attrs.is_regular) {
                if (!MatchesPathFilters(rel, options.include, options.exclude)) {
                    continue;
                }
                has_children = true;
                const std::filesystem::path dst_file = local_root / rel;
                TransferResult file_res = GetFile(child_remote, dst_file.string(), options);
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
