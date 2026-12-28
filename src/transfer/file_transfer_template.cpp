#include "ysftp/transfer/file_transfer_template.h"

#include <memory>
#include <utility>

#include "absl/cleanup/cleanup.h"
#include "absl/time/clock.h"

namespace ysftp {

TransferResult FileTransferTemplate::Execute(absl::string_view server_name, TransferAction action,
                                             const TransferOptions& options) {
    const absl::Time start = absl::Now();
    TransferResult result;
    result.server_name = std::string(server_name);
    result.action = action;

    auto finish = [&result, start](absl::Status status) -> TransferResult {
        result.status = std::move(status);
        result.elapsed = absl::Now() - start;
        return std::move(result);
    };

    FileMetadata src_meta;
    FileMetadata dst_meta;
    absl::Status prep_st = Prepare(&result, &src_meta, &dst_meta);
    if (!prep_st.ok()) {
        return finish(std::move(prep_st));
    }
    result.total_bytes = src_meta.size;

    const ConflictDecision decision =
        GetConflictStrategy(options.on_exists).Decide(src_meta, dst_meta);
    if (decision.action == ConflictAction::kSkip) {
        result.skipped = true;
        result.skip_reason = decision.reason;
        return finish(absl::OkStatus());
    }
    if (decision.action == ConflictAction::kErrorDstLarger) {
        return finish(absl::FailedPreconditionError(decision.reason));
    }

    if (defaults::kAutoCreateDirs) {
        absl::Status dir_st = EnsureParentDirectory(result);
        if (!dir_st.ok()) {
            return finish(std::move(dir_st));
        }
    }

    const bool is_resume = decision.action == ConflictAction::kResume;
    const bool use_atomic = options.atomic_write && !is_resume;
    if (is_resume) {
        result.resumed_from = decision.start_offset;
    }

    absl::Status failure_status = absl::OkStatus();
    absl::Cleanup failure_guard = [this, use_atomic, &failure_status] {
        CleanupOnFailure(use_atomic, failure_status);
    };

    absl::Status open_st = OpenEndpoints(result, is_resume, use_atomic, decision.start_offset);
    if (!open_st.ok()) {
        failure_status = open_st;
        return finish(std::move(open_st));
    }

    NoopTransferObserver noop_observer;
    std::unique_ptr<TransferStreamObserver> owned_observer;
    TransferStreamObserver* observer = &noop_observer;
    if (options.progress != nullptr || (options.compute_sha256 && !is_resume)) {
        owned_observer = BuildTransferObserver(options, is_resume);
        observer = owned_observer.get();
    }
    absl::Cleanup end_observer = [observer] { observer->OnEnd(); };
    absl::Status begin_st =
        observer->OnBegin(ProgressLabel(result), src_meta.size, result.resumed_from);
    if (!begin_st.ok()) {
        failure_status = begin_st;
        return finish(std::move(begin_st));
    }

    absl::Status stream_st = StreamData(*observer, &result.bytes_transferred);
    if (!stream_st.ok()) {
        failure_status = stream_st;
        return finish(std::move(stream_st));
    }

    absl::Status finalize_st = Finalize(result, use_atomic);
    if (!finalize_st.ok()) {
        failure_status = finalize_st;
        return finish(std::move(finalize_st));
    }

    std::move(failure_guard).Cancel();

    absl::Status complete_st = observer->OnComplete(&result);
    if (!complete_st.ok()) {
        return finish(std::move(complete_st));
    }

    return finish(absl::OkStatus());
}

}  // namespace ysftp
