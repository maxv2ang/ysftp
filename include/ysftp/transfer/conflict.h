#pragma once

#include <cstdint>
#include <string>

#include "ysftp/config/defaults.h"

namespace ysftp {

struct FileMetadata {
    bool exists = false;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;  // Unix epoch seconds
};

enum class ConflictAction {
    kTransferFull,    // Write from offset 0 (eligible for atomic .ysftp.part rename)
    kResume,          // Seek both sides to start_offset and append remaining bytes
    kSkip,            // Skip transfer (destination already satisfies policy)
    kErrorDstLarger,  // Resume requested, but destination is larger than source
};

struct ConflictDecision {
    ConflictAction action = ConflictAction::kTransferFull;
    std::uint64_t start_offset = 0;
    std::string reason;
};

// Evaluates how to handle an upload or download given policy and source/destination metadata.
ConflictDecision DecideConflict(ConflictPolicy policy, const FileMetadata& src,
                                const FileMetadata& dst);

}  // namespace ysftp
