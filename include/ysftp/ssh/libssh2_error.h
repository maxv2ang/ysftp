#pragma once

#include <libssh2.h>
#include <libssh2_sftp.h>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace ysftp {

absl::string_view SftpStatusCodeName(unsigned long sftp_errno);

absl::Status Libssh2SessionError(LIBSSH2_SESSION* session, absl::string_view context);

absl::Status SftpError(LIBSSH2_SFTP* sftp, LIBSSH2_SESSION* session, absl::string_view context);

}  // namespace ysftp
