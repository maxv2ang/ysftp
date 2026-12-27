#include "ysftp/transfer/connection.h"

#include <sys/stat.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/types/span.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

long DetectLocalPermissions(const std::string& local_path) {
    struct stat st{};
    if (::stat(local_path.c_str(), &st) == 0) {
        const long perms = static_cast<long>(st.st_mode & 0777);
        if (perms != 0) {
            return perms;
        }
    }
    return static_cast<long>(defaults::kDefaultRemoteFileMode);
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

TransferResult SftpConnection::PutFile(absl::string_view local_path,
                                       absl::string_view remote_path) {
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
        return finish(absl::UnimplementedError(
            absl::StrCat("Directory upload is scheduled for M3: ", result.local_path)));
    }

    absl::Status conn_status = EnsureConnected();
    if (!conn_status.ok()) {
        return finish(std::move(conn_status));
    }

    DestinationKind dst_kind = DestinationKind::kAuto;
    if (!remote_path.empty() && remote_path.back() != '/' && remote_path != "~") {
        auto probe = ResolveUploadRemotePath(result.local_path, remote_path, remote_home_,
                                             DestinationKind::kAuto);
        if (!probe.ok()) {
            return finish(probe.status());
        }
        auto st = sftp_->Stat(*probe);
        if (st.ok() && st->is_dir) {
            dst_kind = DestinationKind::kDirectory;
        }
    }

    auto resolved_remote =
        ResolveUploadRemotePath(result.local_path, remote_path, remote_home_, dst_kind);
    if (!resolved_remote.ok()) {
        return finish(resolved_remote.status());
    }
    result.remote_path = std::move(*resolved_remote);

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

    const long mode = defaults::kPreserveMode ? DetectLocalPermissions(result.local_path)
                                              : static_cast<long>(defaults::kDefaultRemoteFileMode);
    auto remote_handle = sftp_->OpenFile(
        result.remote_path, LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC, mode);
    if (!remote_handle.ok()) {
        return finish(remote_handle.status());
    }

    std::vector<char>& buf = AcquireIoBuffer();
    std::size_t buffered = 0;
    bool eof = false;

    while (!eof || buffered > 0) {
        if (!eof && buffered < buf.size()) {
            const std::size_t to_read = buf.size() - buffered;
            const std::size_t nread = std::fread(buf.data() + buffered, 1, to_read, fp);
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
            return finish(nwritten.status());
        }
        if (*nwritten == 0) {
            return finish(absl::InternalError("SFTP write returned 0 bytes"));
        }

        result.bytes_transferred += *nwritten;
        if (*nwritten < buffered) {
            std::memmove(buf.data(), buf.data() + *nwritten, buffered - *nwritten);
            buffered -= *nwritten;
        } else {
            buffered = 0;
        }

        ssh_->MaybeSendKeepalive();
    }

    return finish(remote_handle->Close());
}

TransferResult SftpConnection::GetFile(absl::string_view remote_path,
                                       absl::string_view local_path) {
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
        return finish(absl::UnimplementedError(
            absl::StrCat("Directory download is scheduled for M3: ", result.remote_path)));
    }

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

    std::FILE* fp = std::fopen(result.local_path.c_str(), "wb");
    if (fp == nullptr) {
        return finish(absl::PermissionDeniedError(absl::StrCat(
            "Cannot open local file ", result.local_path, " for writing: ", std::strerror(errno))));
    }
    auto close_local = absl::MakeCleanup([fp] { std::fclose(fp); });

    std::vector<char>& buf = AcquireIoBuffer();
    for (;;) {
        auto nread = remote_handle->Read(absl::MakeSpan(buf));
        if (!nread.ok()) {
            return finish(nread.status());
        }
        if (*nread == 0) {
            break;
        }
        const std::size_t nwritten = std::fwrite(buf.data(), 1, *nread, fp);
        if (nwritten != *nread) {
            return finish(absl::InternalError(absl::StrCat(
                "Failed writing local file ", result.local_path, ": ", std::strerror(errno))));
        }
        result.bytes_transferred += *nread;
        ssh_->MaybeSendKeepalive();
    }

    if (std::fflush(fp) != 0) {
        return finish(absl::InternalError(absl::StrCat(
            "Failed flushing local file ", result.local_path, ": ", std::strerror(errno))));
    }

    std::move(close_local).Cancel();
    if (std::fclose(fp) != 0) {
        return finish(absl::InternalError(absl::StrCat(
            "Failed closing local file ", result.local_path, ": ", std::strerror(errno))));
    }

    return finish(remote_handle->Close());
}

}  // namespace ysftp
