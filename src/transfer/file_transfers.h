#pragma once

#include "absl/strings/string_view.h"
#include "ysftp/ssh/sftp_client.h"
#include "ysftp/transfer/connection.h"

namespace ysftp {

// Internal single-file transfer entry points invoked by SftpConnection.
TransferResult ExecuteFileUpload(SftpConnection& conn, absl::string_view local_path,
                                 absl::string_view remote_path, const TransferOptions& options);

// When prefetched_attrs is non-null and carries required metadata, skips the remote Stat RTT.
TransferResult ExecuteFileDownload(SftpConnection& conn, absl::string_view remote_path,
                                   absl::string_view local_path, const TransferOptions& options,
                                   const FileAttributes* prefetched_attrs = nullptr);

}  // namespace ysftp
