#pragma once

#include <memory>

#include "absl/status/status.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "ysftp/config/defaults.h"

namespace ysftp {

// Returns true for transient transport/I/O failures eligible for exponential backoff retry.
// Auth, permission, config, cancellation, disk-full, and not-found errors return false.
bool IsRetryableError(const absl::Status& status);

// Returns true when an error indicates the underlying SSH/SFTP transport can no longer be reused
// (unavailable, timed out, or cancelled).
bool IsTransportBroken(const absl::Status& status);

// Computes exponential backoff delay for 0-based retry attempt (1s, 2s, 4s, ...), safely capped.
absl::Duration ComputeRetryBackoff(int attempt,
                                   absl::Duration initial_backoff = defaults::kRetryInitialBackoff);

// Waits for delay or returns false immediately if cancel is notified.
bool WaitForRetryBackoff(absl::Duration delay, const absl::Notification* cancel);

// Strategy interface for deciding whether to retry a failed attempt and how long to wait.
class RetryPolicy {
public:
    virtual ~RetryPolicy() = default;

    // attempt is 0-based (0 = first failure after initial attempt).
    virtual int max_retries() const = 0;
    virtual bool ShouldRetry(int attempt, const absl::Status& status) const = 0;
    virtual absl::Duration NextDelay(int attempt) const = 0;
};

// Standard exponential backoff policy (initial_backoff * 2^attempt) for transient errors.
class ExponentialBackoffRetryPolicy final : public RetryPolicy {
public:
    explicit ExponentialBackoffRetryPolicy(
        int max_retries = defaults::kMaxRetries,
        absl::Duration initial_backoff = defaults::kRetryInitialBackoff);

    int max_retries() const override { return max_retries_; }
    bool ShouldRetry(int attempt, const absl::Status& status) const override;
    absl::Duration NextDelay(int attempt) const override;

private:
    int max_retries_ = defaults::kMaxRetries;
    absl::Duration initial_backoff_ = defaults::kRetryInitialBackoff;
};

// Strategy that disables all retries.
class NoRetryPolicy final : public RetryPolicy {
public:
    int max_retries() const override { return 0; }
    bool ShouldRetry(int /*attempt*/, const absl::Status& /*status*/) const override {
        return false;
    }
    absl::Duration NextDelay(int /*attempt*/) const override { return absl::ZeroDuration(); }
};

}  // namespace ysftp
