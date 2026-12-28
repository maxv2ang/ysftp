#pragma once

#include <cstdint>
#include <string>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "ysftp/config/defaults.h"
#include "ysftp/transfer/conflict.h"
#include "ysftp/transfer/connection.h"
#include "ysftp/transfer/transfer_observer.h"

namespace ysftp {

// Template Method encapsulating the invariant single-file transfer lifecycle:
//   1. Prepare endpoints & stat source/destination metadata
//   2. Evaluate ConflictStrategy (skip / resume / overwrite / error)
//   3. Ensure destination parent directory exists
//   4. Open source & destination endpoints (with optional .part atomic target & resume seek)
//   5. Compose TransferStreamObserver decorators (progress, SHA-256)
//   6. Stream data chunks via subclass sliding-window I/O loop
//   7. Finalize (preserve mode/mtime, close handles, atomic rename) & complete observers
class FileTransferTemplate {
public:
    virtual ~FileTransferTemplate() = default;

    // Non-virtual Template Method orchestrating the transfer lifecycle.
    TransferResult Execute(absl::string_view server_name, TransferAction action,
                           const TransferOptions& options);

protected:
    virtual absl::Status Prepare(TransferResult* result, FileMetadata* src_meta,
                                 FileMetadata* dst_meta) = 0;
    virtual absl::Status EnsureParentDirectory(const TransferResult& result) = 0;
    virtual absl::Status OpenEndpoints(const TransferResult& result, bool is_resume,
                                       bool use_atomic, std::uint64_t start_offset) = 0;
    virtual std::string ProgressLabel(const TransferResult& result) const = 0;
    virtual absl::Status StreamData(TransferStreamObserver& observer,
                                    std::uint64_t* bytes_transferred) = 0;
    virtual absl::Status Finalize(const TransferResult& result, bool use_atomic) = 0;
    virtual void CleanupOnFailure(bool use_atomic, const absl::Status& failure_status) noexcept = 0;
};

}  // namespace ysftp
