#include "ysftp/transfer/retry_policy.h"

#include <algorithm>
#include <cstdint>

#include "absl/time/clock.h"

namespace ysftp {

bool IsRetryableError(const absl::Status& status) {
    switch (status.code()) {
        case absl::StatusCode::kUnavailable:
        case absl::StatusCode::kDeadlineExceeded:
        case absl::StatusCode::kAborted:
            return true;
        default:
            return false;
    }
}

bool IsTransportBroken(const absl::Status& status) {
    return absl::IsUnavailable(status) || absl::IsDeadlineExceeded(status) ||
           absl::IsCancelled(status);
}

absl::Duration ComputeRetryBackoff(int attempt, absl::Duration initial_backoff) {
    if (initial_backoff <= absl::ZeroDuration()) {
        return absl::ZeroDuration();
    }
    const int clamped_attempt = std::clamp(attempt, 0, 10);
    const std::int64_t factor =
        static_cast<std::int64_t>(std::uint64_t{1} << static_cast<unsigned int>(clamped_attempt));
    return initial_backoff * factor;
}

bool WaitForRetryBackoff(absl::Duration delay, const absl::Notification* cancel) {
    if (cancel != nullptr && cancel->HasBeenNotified()) {
        return false;
    }
    if (delay <= absl::ZeroDuration()) {
        return true;
    }
    if (cancel != nullptr) {
        return !cancel->WaitForNotificationWithTimeout(delay);
    }
    absl::SleepFor(delay);
    return true;
}

ExponentialBackoffRetryPolicy::ExponentialBackoffRetryPolicy(int max_retries,
                                                             absl::Duration initial_backoff)
    : max_retries_(std::max(0, max_retries)), initial_backoff_(initial_backoff) {}

bool ExponentialBackoffRetryPolicy::ShouldRetry(int attempt, const absl::Status& status) const {
    return attempt < max_retries_ && IsRetryableError(status);
}

absl::Duration ExponentialBackoffRetryPolicy::NextDelay(int attempt) const {
    return ComputeRetryBackoff(attempt, initial_backoff_);
}

}  // namespace ysftp
