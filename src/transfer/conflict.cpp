#include "ysftp/transfer/conflict.h"

#include "absl/strings/str_cat.h"

namespace ysftp {

ConflictDecision DecideConflict(ConflictPolicy policy, const FileMetadata& src,
                                const FileMetadata& dst) {
    if (!dst.exists) {
        return ConflictDecision{ConflictAction::kTransferFull, 0, "destination does not exist"};
    }

    switch (policy) {
        case ConflictPolicy::kOverwrite:
            return ConflictDecision{ConflictAction::kTransferFull, 0, "overwrite policy"};

        case ConflictPolicy::kSkip:
            return ConflictDecision{ConflictAction::kSkip, 0, "destination already exists"};

        case ConflictPolicy::kNewer:
            if (dst.mtime >= src.mtime) {
                return ConflictDecision{ConflictAction::kSkip, 0,
                                        "destination is newer or same mtime"};
            }
            return ConflictDecision{ConflictAction::kTransferFull, 0, "source is newer"};

        case ConflictPolicy::kResume:
            if (dst.size == src.size) {
                return ConflictDecision{ConflictAction::kSkip, dst.size,
                                        "destination already matches source size"};
            }
            if (dst.size > src.size) {
                return ConflictDecision{
                    ConflictAction::kErrorDstLarger, 0,
                    absl::StrCat("destination size (", dst.size, ") exceeds source size (",
                                 src.size, "); refusing to resume")};
            }
            if (dst.size == 0) {
                return ConflictDecision{ConflictAction::kTransferFull, 0,
                                        "destination is empty; starting full transfer"};
            }
            return ConflictDecision{ConflictAction::kResume, dst.size,
                                    absl::StrCat("resuming from offset ", dst.size)};
    }

    return ConflictDecision{ConflictAction::kTransferFull, 0, "default overwrite"};
}

}  // namespace ysftp
