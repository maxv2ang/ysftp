#include "ysftp/transfer/transfer_observer.h"

#include <memory>
#include <utility>

#include "ysftp/transfer/connection.h"

namespace ysftp {

TransferObserverDecorator::TransferObserverDecorator(std::unique_ptr<TransferStreamObserver> next)
    : next_(next != nullptr ? std::move(next) : std::make_unique<NoopTransferObserver>()) {}

absl::Status TransferObserverDecorator::OnBegin(absl::string_view label, std::uint64_t total_bytes,
                                                std::uint64_t initial_offset) {
    return next_->OnBegin(label, total_bytes, initial_offset);
}

absl::Status TransferObserverDecorator::OnChunk(absl::string_view chunk) {
    return next_->OnChunk(chunk);
}

absl::Status TransferObserverDecorator::OnComplete(TransferResult* result) {
    return next_->OnComplete(result);
}

void TransferObserverDecorator::OnEnd() noexcept {
    next_->OnEnd();
}

ProgressObserverDecorator::ProgressObserverDecorator(std::unique_ptr<TransferStreamObserver> next,
                                                     ProgressReporter* progress)
    : TransferObserverDecorator(std::move(next)), progress_(progress) {}

absl::Status ProgressObserverDecorator::OnBegin(absl::string_view label, std::uint64_t total_bytes,
                                                std::uint64_t initial_offset) {
    transferred_ = initial_offset;
    active_ = false;
    if (progress_ != nullptr) {
        progress_->BeginItem(label, total_bytes, initial_offset);
        active_ = true;
    }
    return TransferObserverDecorator::OnBegin(label, total_bytes, initial_offset);
}

absl::Status ProgressObserverDecorator::OnChunk(absl::string_view chunk) {
    transferred_ += chunk.size();
    if (progress_ != nullptr) {
        progress_->Update(transferred_);
    }
    return TransferObserverDecorator::OnChunk(chunk);
}

void ProgressObserverDecorator::OnEnd() noexcept {
    if (progress_ != nullptr && active_) {
        progress_->EndItem();
        active_ = false;
    }
    TransferObserverDecorator::OnEnd();
}

Sha256ObserverDecorator::Sha256ObserverDecorator(std::unique_ptr<TransferStreamObserver> next)
    : TransferObserverDecorator(std::move(next)) {}

absl::Status Sha256ObserverDecorator::OnBegin(absl::string_view label, std::uint64_t total_bytes,
                                              std::uint64_t initial_offset) {
    hasher_.reset();
    if (initial_offset == 0) {
        auto created = Sha256Hasher::Create();
        if (!created.ok()) {
            return created.status();
        }
        hasher_ = std::move(*created);
    }
    return TransferObserverDecorator::OnBegin(label, total_bytes, initial_offset);
}

absl::Status Sha256ObserverDecorator::OnChunk(absl::string_view chunk) {
    if (hasher_.has_value()) {
        absl::Status st = hasher_->Update(chunk);
        if (!st.ok()) {
            return st;
        }
    }
    return TransferObserverDecorator::OnChunk(chunk);
}

absl::Status Sha256ObserverDecorator::OnComplete(TransferResult* result) {
    if (hasher_.has_value() && result != nullptr) {
        auto digest = hasher_->FinalizeHex();
        if (!digest.ok()) {
            return digest.status();
        }
        result->sha256 = std::move(*digest);
    }
    return TransferObserverDecorator::OnComplete(result);
}

std::unique_ptr<TransferStreamObserver> BuildTransferObserver(const TransferOptions& options,
                                                              bool is_resume) {
    std::unique_ptr<TransferStreamObserver> observer = std::make_unique<NoopTransferObserver>();
    if (options.progress != nullptr) {
        observer =
            std::make_unique<ProgressObserverDecorator>(std::move(observer), options.progress);
    }
    if (options.compute_sha256 && !is_resume) {
        observer = std::make_unique<Sha256ObserverDecorator>(std::move(observer));
    }
    return observer;
}

}  // namespace ysftp
