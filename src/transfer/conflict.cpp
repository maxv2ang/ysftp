#include "ysftp/transfer/conflict.h"

#include <memory>

#include "absl/strings/str_cat.h"

namespace ysftp {

namespace {

class OverwriteConflictStrategy final : public ConflictStrategy {
public:
    ConflictDecision Decide(const FileMetadata& /*src*/, const FileMetadata& dst) const override {
        if (!dst.exists) {
            return ConflictDecision{ConflictAction::kTransferFull, 0, "destination does not exist"};
        }
        return ConflictDecision{ConflictAction::kTransferFull, 0, "overwrite policy"};
    }
};

class SkipConflictStrategy final : public ConflictStrategy {
public:
    ConflictDecision Decide(const FileMetadata& /*src*/, const FileMetadata& dst) const override {
        if (!dst.exists) {
            return ConflictDecision{ConflictAction::kTransferFull, 0, "destination does not exist"};
        }
        return ConflictDecision{ConflictAction::kSkip, 0, "destination already exists"};
    }
};

class NewerConflictStrategy final : public ConflictStrategy {
public:
    ConflictDecision Decide(const FileMetadata& src, const FileMetadata& dst) const override {
        if (!dst.exists) {
            return ConflictDecision{ConflictAction::kTransferFull, 0, "destination does not exist"};
        }
        if (dst.mtime >= src.mtime) {
            return ConflictDecision{ConflictAction::kSkip, 0, "destination is newer or same mtime"};
        }
        return ConflictDecision{ConflictAction::kTransferFull, 0, "source is newer"};
    }
};

class ResumeConflictStrategy final : public ConflictStrategy {
public:
    ConflictDecision Decide(const FileMetadata& src, const FileMetadata& dst) const override {
        if (!dst.exists) {
            return ConflictDecision{ConflictAction::kTransferFull, 0, "destination does not exist"};
        }
        if (dst.size == src.size) {
            return ConflictDecision{ConflictAction::kSkip, dst.size,
                                    "destination already matches source size"};
        }
        if (dst.size > src.size) {
            return ConflictDecision{
                ConflictAction::kErrorDstLarger, 0,
                absl::StrCat("destination size (", dst.size, ") exceeds source size (", src.size,
                             "); refusing to resume")};
        }
        if (dst.size == 0) {
            return ConflictDecision{ConflictAction::kTransferFull, 0,
                                    "destination is empty; starting full transfer"};
        }
        return ConflictDecision{ConflictAction::kResume, dst.size,
                                absl::StrCat("resuming from offset ", dst.size)};
    }
};

}  // namespace

const ConflictStrategy& GetConflictStrategy(ConflictPolicy policy) {
    static const auto* const kOverwrite = new OverwriteConflictStrategy();
    static const auto* const kSkip = new SkipConflictStrategy();
    static const auto* const kNewer = new NewerConflictStrategy();
    static const auto* const kResume = new ResumeConflictStrategy();

    switch (policy) {
        case ConflictPolicy::kOverwrite:
            return *kOverwrite;
        case ConflictPolicy::kSkip:
            return *kSkip;
        case ConflictPolicy::kNewer:
            return *kNewer;
        case ConflictPolicy::kResume:
            return *kResume;
    }
    return *kOverwrite;
}

std::unique_ptr<ConflictStrategy> CreateConflictStrategy(ConflictPolicy policy) {
    switch (policy) {
        case ConflictPolicy::kOverwrite:
            return std::make_unique<OverwriteConflictStrategy>();
        case ConflictPolicy::kSkip:
            return std::make_unique<SkipConflictStrategy>();
        case ConflictPolicy::kNewer:
            return std::make_unique<NewerConflictStrategy>();
        case ConflictPolicy::kResume:
            return std::make_unique<ResumeConflictStrategy>();
    }
    return std::make_unique<OverwriteConflictStrategy>();
}

ConflictDecision DecideConflict(ConflictPolicy policy, const FileMetadata& src,
                                const FileMetadata& dst) {
    return GetConflictStrategy(policy).Decide(src, dst);
}

}  // namespace ysftp
