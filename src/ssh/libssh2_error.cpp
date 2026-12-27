#include "ysftp/ssh/libssh2_error.h"

#include <string>

#include "absl/strings/str_cat.h"

namespace ysftp {

namespace {

absl::StatusCode MapLibssh2Errno(int err) {
    switch (err) {
        case LIBSSH2_ERROR_NONE:
            return absl::StatusCode::kOk;
        case LIBSSH2_ERROR_TIMEOUT:
        case LIBSSH2_ERROR_SOCKET_TIMEOUT:
            return absl::StatusCode::kDeadlineExceeded;
        case LIBSSH2_ERROR_AUTHENTICATION_FAILED:
        case LIBSSH2_ERROR_PASSWORD_EXPIRED:
        case LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED:
        case LIBSSH2_ERROR_KEYFILE_AUTH_FAILED:
        case LIBSSH2_ERROR_PUBLICKEY_PROTOCOL:
            return absl::StatusCode::kUnauthenticated;
        case LIBSSH2_ERROR_FILE:
            return absl::StatusCode::kNotFound;
        case LIBSSH2_ERROR_SOCKET_NONE:
        case LIBSSH2_ERROR_SOCKET_SEND:
        case LIBSSH2_ERROR_SOCKET_RECV:
        case LIBSSH2_ERROR_SOCKET_DISCONNECT:
        case LIBSSH2_ERROR_CHANNEL_CLOSED:
        case LIBSSH2_ERROR_CHANNEL_EOF_SENT:
            return absl::StatusCode::kUnavailable;
        case LIBSSH2_ERROR_BAD_USE:
        case LIBSSH2_ERROR_INVAL:
            return absl::StatusCode::kInvalidArgument;
        case LIBSSH2_ERROR_ALLOC:
            return absl::StatusCode::kResourceExhausted;
        default:
            return absl::StatusCode::kInternal;
    }
}

absl::StatusCode MapSftpErrno(unsigned long sftp_errno) {
    switch (sftp_errno) {
        case LIBSSH2_FX_OK:
            return absl::StatusCode::kOk;
        case LIBSSH2_FX_NO_SUCH_FILE:
        case LIBSSH2_FX_NO_SUCH_PATH:
            return absl::StatusCode::kNotFound;
        case LIBSSH2_FX_PERMISSION_DENIED:
        case LIBSSH2_FX_WRITE_PROTECT:
            return absl::StatusCode::kPermissionDenied;
        case LIBSSH2_FX_FILE_ALREADY_EXISTS:
            return absl::StatusCode::kAlreadyExists;
        case LIBSSH2_FX_NO_SPACE_ON_FILESYSTEM:
        case LIBSSH2_FX_QUOTA_EXCEEDED:
            return absl::StatusCode::kResourceExhausted;
        case LIBSSH2_FX_OP_UNSUPPORTED:
            return absl::StatusCode::kUnimplemented;
        case LIBSSH2_FX_NO_CONNECTION:
        case LIBSSH2_FX_CONNECTION_LOST:
            return absl::StatusCode::kUnavailable;
        case LIBSSH2_FX_BAD_MESSAGE:
        case LIBSSH2_FX_INVALID_HANDLE:
        case LIBSSH2_FX_INVALID_FILENAME:
        case LIBSSH2_FX_NOT_A_DIRECTORY:
        case LIBSSH2_FX_DIR_NOT_EMPTY:
        case LIBSSH2_FX_LINK_LOOP:
            return absl::StatusCode::kInvalidArgument;
        case LIBSSH2_FX_LOCK_CONFLICT:
            return absl::StatusCode::kAborted;
        default:
            return absl::StatusCode::kInternal;
    }
}

std::string SanitizeMessage(const char* raw, int len) {
    if (raw == nullptr || len <= 0) {
        return "";
    }
    std::string out;
    out.reserve(static_cast<std::size_t>(len));
    bool prev_space = false;
    for (int i = 0; i < len; ++i) {
        const char ch = raw[i];
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!out.empty() && !prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(ch);
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

}  // namespace

absl::string_view SftpStatusCodeName(unsigned long sftp_errno) {
    switch (sftp_errno) {
        case LIBSSH2_FX_OK:
            return "FX_OK";
        case LIBSSH2_FX_EOF:
            return "FX_EOF";
        case LIBSSH2_FX_NO_SUCH_FILE:
            return "FX_NO_SUCH_FILE";
        case LIBSSH2_FX_PERMISSION_DENIED:
            return "FX_PERMISSION_DENIED";
        case LIBSSH2_FX_FAILURE:
            return "FX_FAILURE";
        case LIBSSH2_FX_BAD_MESSAGE:
            return "FX_BAD_MESSAGE";
        case LIBSSH2_FX_NO_CONNECTION:
            return "FX_NO_CONNECTION";
        case LIBSSH2_FX_CONNECTION_LOST:
            return "FX_CONNECTION_LOST";
        case LIBSSH2_FX_OP_UNSUPPORTED:
            return "FX_OP_UNSUPPORTED";
        case LIBSSH2_FX_INVALID_HANDLE:
            return "FX_INVALID_HANDLE";
        case LIBSSH2_FX_NO_SUCH_PATH:
            return "FX_NO_SUCH_PATH";
        case LIBSSH2_FX_FILE_ALREADY_EXISTS:
            return "FX_FILE_ALREADY_EXISTS";
        case LIBSSH2_FX_WRITE_PROTECT:
            return "FX_WRITE_PROTECT";
        case LIBSSH2_FX_NO_MEDIA:
            return "FX_NO_MEDIA";
        case LIBSSH2_FX_NO_SPACE_ON_FILESYSTEM:
            return "FX_NO_SPACE_ON_FILESYSTEM";
        case LIBSSH2_FX_QUOTA_EXCEEDED:
            return "FX_QUOTA_EXCEEDED";
        case LIBSSH2_FX_UNKNOWN_PRINCIPAL:
            return "FX_UNKNOWN_PRINCIPAL";
        case LIBSSH2_FX_LOCK_CONFLICT:
            return "FX_LOCK_CONFLICT";
        case LIBSSH2_FX_DIR_NOT_EMPTY:
            return "FX_DIR_NOT_EMPTY";
        case LIBSSH2_FX_NOT_A_DIRECTORY:
            return "FX_NOT_A_DIRECTORY";
        case LIBSSH2_FX_INVALID_FILENAME:
            return "FX_INVALID_FILENAME";
        case LIBSSH2_FX_LINK_LOOP:
            return "FX_LINK_LOOP";
        default:
            return "FX_UNKNOWN";
    }
}

absl::Status Libssh2SessionError(LIBSSH2_SESSION* session, absl::string_view context) {
    if (session == nullptr) {
        return absl::InternalError(absl::StrCat(context, ": null SSH session"));
    }
    char* errmsg = nullptr;
    int errmsg_len = 0;
    const int err = libssh2_session_last_error(session, &errmsg, &errmsg_len, 0);
    const std::string detail = SanitizeMessage(errmsg, errmsg_len);
    const std::string msg = detail.empty()
                                ? absl::StrCat(context, " (libssh2 err=", err, ")")
                                : absl::StrCat(context, ": ", detail, " (libssh2 err=", err, ")");
    return absl::Status(MapLibssh2Errno(err), msg);
}

absl::Status SftpError(LIBSSH2_SFTP* sftp, LIBSSH2_SESSION* session, absl::string_view context) {
    if (session == nullptr) {
        return absl::InternalError(absl::StrCat(context, ": null SSH session"));
    }
    const int err = libssh2_session_last_errno(session);
    if (err == LIBSSH2_ERROR_SFTP_PROTOCOL && sftp != nullptr) {
        const unsigned long sftp_errno = libssh2_sftp_last_error(sftp);
        return absl::Status(MapSftpErrno(sftp_errno),
                            absl::StrCat(context, ": ", SftpStatusCodeName(sftp_errno),
                                         " (sftp_err=", sftp_errno, ")"));
    }
    return Libssh2SessionError(session, context);
}

}  // namespace ysftp
