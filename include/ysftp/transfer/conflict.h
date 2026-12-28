#pragma once

#include <cstdint>
#include <memory>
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

// Strategy interface for resolving destination file conflicts.
class ConflictStrategy {
public:
    virtual ~ConflictStrategy() = default;

    virtual ConflictDecision Decide(const FileMetadata& src, const FileMetadata& dst) const = 0;
};

// Returns a shared stateless strategy instance for a built-in ConflictPolicy (zero allocation).
const ConflictStrategy& GetConflictStrategy(ConflictPolicy policy);

// Factory Method returning a freshly allocated strategy corresponding to a built-in ConflictPolicy.
std::unique_ptr<ConflictStrategy> CreateConflictStrategy(ConflictPolicy policy);

// Convenience facade evaluating a conflict using the strategy for policy.
ConflictDecision DecideConflict(ConflictPolicy policy, const FileMetadata& src,
                                const FileMetadata& dst);

}  // namespace ysftp
