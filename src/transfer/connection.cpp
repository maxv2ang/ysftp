#include "ysftp/transfer/connection.h"

#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "file_transfers.h"
#include "ysftp/transfer/remote_walk.h"
#include "ysftp/transfer/retry_policy.h"
#include "ysftp/util/local_walk.h"
#include "ysftp/util/path_util.h"
#include "ysftp/util/platform.h"

namespace ysftp {

namespace {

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
        return PathFromUtf8(ExpandLocalTilde(local_path)).lexically_normal();
    }
    const absl::string_view base = RemoteBasename(remote_root);
    if (base.empty() || base == "/" || base == "." || base == "..") {
        return absl::InvalidArgumentError(
            absl::StrCat("Cannot infer local directory name for remote path: ", remote_root));
    }
    return std::filesystem::path(".") / PathFromUtf8(base);
}

}  // namespace

SftpConnection::SftpConnection(ServerConfig server, const absl::Notification* cancel)
    : server_(std::move(server)), cancel_(cancel) {}

SftpConnection::~SftpConnection() {
    Close();
}

SftpConnection& SftpConnection::operator=(SftpConnection&& other) noexcept {
    if (this != &other) {
        // Must destroy sftp_ before ssh_ before overwriting ssh_ with other.ssh_.
        Close();
        server_ = std::move(other.server_);
        cancel_ = other.cancel_;
        remote_home_ = std::move(other.remote_home_);
        io_buffer_ = std::move(other.io_buffer_);
        ssh_ = std::move(other.ssh_);
        sftp_ = std::move(other.sftp_);
        other.cancel_ = nullptr;
    }
    return *this;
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
    return ExecuteFileUpload(*this, local_path, remote_path, options);
}

TransferResult SftpConnection::GetFile(absl::string_view remote_path, absl::string_view local_path,
                                       const TransferOptions& options) {
    return ExecuteFileDownload(*this, remote_path, local_path, options);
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
    const bool is_dir = std::filesystem::is_directory(PathFromUtf8(expanded_local), ec) && !ec;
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

    const LocalWalkResult walk = WalkLocalDirectory(PathFromUtf8(expanded_local), walk_opts);

    TransferOptions file_opts = options;
    file_opts.remote_is_exact_file = true;

    std::vector<TransferResult> results;
    results.reserve(walk.errors.size() + walk.entries.size());
    for (const LocalWalkError& err : walk.errors) {
        results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload,
                                          PathToUtf8(err.path), remote_root, err.status, start));
    }
    if (walk.cancelled) {
        results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload, expanded_local,
                                          remote_root, absl::CancelledError("Upload cancelled"),
                                          start));
        return results;
    }

    for (const LocalWalkEntry& entry : walk.entries) {
        const std::string entry_local = PathToUtf8(entry.full_path);
        if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
            results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload, entry_local,
                                              remote_root, absl::CancelledError("Upload cancelled"),
                                              start));
            break;
        }

        if (entry.is_empty_dir) {
            if (defaults::kAutoCreateDirs) {
                const std::string empty_remote = JoinRemotePath(remote_root, entry.rel_posix);
                absl::Status mk_st = sftp_->EnsureDir(empty_remote);
                if (!mk_st.ok()) {
                    const bool broken = IsTransportBroken(mk_st);
                    results.push_back(MakeErrorResult(server_.name, TransferAction::kUpload,
                                                      entry_local, empty_remote, std::move(mk_st),
                                                      start));
                    if (broken) {
                        Close();
                        break;
                    }
                }
            }
            continue;
        }

        const std::string dst_file = JoinRemotePath(remote_root, entry.rel_posix);
        TransferResult file_res = PutFile(entry_local, dst_file, file_opts);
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
    if (remote_path.empty()) {
        return {MakeErrorResult(
            server_.name, TransferAction::kDownload, std::string(local_path), "",
            absl::InvalidArgumentError("Remote source path must not be empty"), start)};
    }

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
        return {ExecuteFileDownload(*this, remote_root, local_path, options, &(*root_stat))};
    }

    auto local_root_or = ResolveDownloadLocalRoot(remote_root, local_path);
    if (!local_root_or.ok()) {
        return {MakeErrorResult(server_.name, TransferAction::kDownload, "", remote_root,
                                local_root_or.status(), start)};
    }
    const std::filesystem::path local_root = std::move(*local_root_or);
    const std::string local_root_str = PathToUtf8(local_root);

    std::error_code ec;
    if (defaults::kAutoCreateDirs) {
        std::filesystem::create_directories(local_root, ec);
        if (ec) {
            return {MakeErrorResult(
                server_.name, TransferAction::kDownload, local_root_str, remote_root,
                absl::PermissionDeniedError(absl::StrCat("Cannot create local directory ",
                                                         local_root_str, ": ", ec.message())),
                start)};
        }
    }

    RemoteWalkOptions walk_opts;
    walk_opts.include = options.include;
    walk_opts.exclude = options.exclude;
    walk_opts.follow_symlinks = options.follow_symlinks;
    walk_opts.cancel = cancel_;

    const RemoteWalkResult walk = WalkRemoteDirectory(*sftp_, remote_root, walk_opts);

    std::vector<TransferResult> results;
    results.reserve(walk.errors.size() + walk.entries.size());
    for (const RemoteWalkError& err : walk.errors) {
        results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload, local_root_str,
                                          err.remote_path, err.status, start));
    }
    if (walk.transport_broken) {
        Close();
    }
    if (walk.cancelled) {
        results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload, local_root_str,
                                          remote_root, absl::CancelledError("Download cancelled"),
                                          start));
        return results;
    }
    if (walk.transport_broken) {
        return results;
    }

    TransferOptions file_opts = options;
    file_opts.local_is_exact_file = true;
    file_opts.include.clear();
    file_opts.exclude.clear();

    for (const RemoteWalkEntry& entry : walk.entries) {
        if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
            results.push_back(MakeErrorResult(server_.name, TransferAction::kDownload,
                                              local_root_str, entry.remote_path,
                                              absl::CancelledError("Download cancelled"), start));
            break;
        }

        if (entry.is_empty_dir) {
            if (defaults::kAutoCreateDirs) {
                const std::filesystem::path empty_local =
                    local_root / PathFromUtf8(entry.rel_posix);
                std::filesystem::create_directories(empty_local, ec);
                if (ec) {
                    const std::string empty_str = PathToUtf8(empty_local);
                    results.push_back(MakeErrorResult(
                        server_.name, TransferAction::kDownload, empty_str, entry.remote_path,
                        absl::PermissionDeniedError(absl::StrCat("Cannot create local directory ",
                                                                 empty_str, ": ", ec.message())),
                        start));
                    ec.clear();
                }
            }
            continue;
        }

        const std::filesystem::path dst_file = local_root / PathFromUtf8(entry.rel_posix);
        TransferResult file_res = ExecuteFileDownload(
            *this, entry.remote_path, PathToUtf8(dst_file), file_opts, &entry.attrs);
        const bool broken = IsTransportBroken(file_res.status);
        results.push_back(std::move(file_res));
        if (broken) {
            Close();
            break;
        }
    }

    return results;
}

}  // namespace ysftp
