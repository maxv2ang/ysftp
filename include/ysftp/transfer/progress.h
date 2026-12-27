#pragma once

#include <cstdint>
#include <string>

#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

namespace ysftp {

// Formats a byte count into human-readable units (B, KiB, MiB, GiB).
std::string FormatBytes(std::uint64_t bytes);

// Formats a single progress status line (pure helper, suitable for unit testing).
std::string FormatProgressLine(absl::string_view label, std::uint64_t transferred,
                               std::uint64_t total, double bytes_per_sec);

// Thread-safe progress reporter that renders a throttled single-line progress bar on TTY
// stderr and degrades cleanly to periodic plain-text lines when stderr is redirected.
class ProgressReporter {
public:
    explicit ProgressReporter(bool enabled = true);

    ProgressReporter(const ProgressReporter&) = delete;
    ProgressReporter& operator=(const ProgressReporter&) = delete;

    // Starts tracking a transfer item (initial_offset > 0 for resumed transfers).
    void BeginItem(absl::string_view label, std::uint64_t total_bytes,
                   std::uint64_t initial_offset = 0);

    // Updates bytes transferred so far (absolute count including initial_offset).
    void Update(std::uint64_t transferred_bytes);

    // Clears any active TTY progress line so subsequent log/summary lines print cleanly.
    void EndItem();

private:
    void RenderLocked(absl::Time now, bool force) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

    bool enabled_ = true;
    bool is_tty_ = false;

    absl::Mutex mu_;
    std::string label_ ABSL_GUARDED_BY(mu_);
    std::uint64_t total_bytes_ ABSL_GUARDED_BY(mu_) = 0;
    std::uint64_t initial_offset_ ABSL_GUARDED_BY(mu_) = 0;
    std::uint64_t transferred_bytes_ ABSL_GUARDED_BY(mu_) = 0;
    absl::Time start_time_ ABSL_GUARDED_BY(mu_);
    absl::Time last_render_time_ ABSL_GUARDED_BY(mu_);
    bool line_active_ ABSL_GUARDED_BY(mu_) = false;
};

}  // namespace ysftp
