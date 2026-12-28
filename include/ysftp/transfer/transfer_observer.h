#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "ysftp/transfer/progress.h"
#include "ysftp/util/checksum.h"

namespace ysftp {

struct TransferOptions;
struct TransferResult;

// Component interface for composable byte-stream observers (Decorator pattern).
// Enables attaching progress reporting, streaming SHA-256 hashing, or future rate-limiting
// without coupling them into the core SFTP read/write loops.
class TransferStreamObserver {
public:
    virtual ~TransferStreamObserver() = default;

    virtual absl::Status OnBegin(absl::string_view label, std::uint64_t total_bytes,
                                 std::uint64_t initial_offset) = 0;
    virtual absl::Status OnChunk(absl::string_view chunk) = 0;
    virtual absl::Status OnComplete(TransferResult* result) = 0;
    virtual void OnEnd() noexcept = 0;
};

// Null/base observer performing no side effects.
class NoopTransferObserver final : public TransferStreamObserver {
public:
    absl::Status OnBegin(absl::string_view /*label*/, std::uint64_t /*total_bytes*/,
                         std::uint64_t /*initial_offset*/) override {
        return absl::OkStatus();
    }
    absl::Status OnChunk(absl::string_view /*chunk*/) override { return absl::OkStatus(); }
    absl::Status OnComplete(TransferResult* /*result*/) override { return absl::OkStatus(); }
    void OnEnd() noexcept override {}
};

// Base Decorator forwarding lifecycle calls to the wrapped observer.
class TransferObserverDecorator : public TransferStreamObserver {
public:
    explicit TransferObserverDecorator(std::unique_ptr<TransferStreamObserver> next);

    absl::Status OnBegin(absl::string_view label, std::uint64_t total_bytes,
                         std::uint64_t initial_offset) override;
    absl::Status OnChunk(absl::string_view chunk) override;
    absl::Status OnComplete(TransferResult* result) override;
    void OnEnd() noexcept override;

private:
    std::unique_ptr<TransferStreamObserver> next_;
};

// Decorator that drives a non-owning ProgressReporter as chunks flow through.
class ProgressObserverDecorator final : public TransferObserverDecorator {
public:
    ProgressObserverDecorator(std::unique_ptr<TransferStreamObserver> next,
                              ProgressReporter* progress);

    absl::Status OnBegin(absl::string_view label, std::uint64_t total_bytes,
                         std::uint64_t initial_offset) override;
    absl::Status OnChunk(absl::string_view chunk) override;
    void OnEnd() noexcept override;

private:
    ProgressReporter* progress_ = nullptr;
    std::uint64_t transferred_ = 0;
    bool active_ = false;
};

// Decorator that computes a streaming SHA-256 digest for full (non-resumed) transfers
// and populates TransferResult::sha256 on completion.
class Sha256ObserverDecorator final : public TransferObserverDecorator {
public:
    explicit Sha256ObserverDecorator(std::unique_ptr<TransferStreamObserver> next);

    absl::Status OnBegin(absl::string_view label, std::uint64_t total_bytes,
                         std::uint64_t initial_offset) override;
    absl::Status OnChunk(absl::string_view chunk) override;
    absl::Status OnComplete(TransferResult* result) override;

private:
    std::optional<Sha256Hasher> hasher_;
};

// Factory composing the appropriate decorator chain for a single file transfer.
std::unique_ptr<TransferStreamObserver> BuildTransferObserver(const TransferOptions& options,
                                                              bool is_resume);

}  // namespace ysftp
