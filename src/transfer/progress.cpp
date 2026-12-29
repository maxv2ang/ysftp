#include "ysftp/transfer/progress.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "absl/strings/str_format.h"
#include "absl/time/clock.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/platform.h"

namespace ysftp {

namespace {

constexpr absl::Duration kTtyRenderInterval = absl::Milliseconds(100);
constexpr absl::Duration kNonTtyRenderInterval = absl::Seconds(5);

std::string FormatEta(std::uint64_t remaining_bytes, double bytes_per_sec) {
    if (!std::isfinite(bytes_per_sec) || bytes_per_sec <= 1.0) {
        return "--:--";
    }
    const auto eta_sec = static_cast<std::uint64_t>(
        std::min<double>(static_cast<double>(remaining_bytes) / bytes_per_sec, 359999.0));
    const std::uint64_t mins = eta_sec / 60;
    const std::uint64_t secs = eta_sec % 60;
    return absl::StrFormat("%02llu:%02llu", static_cast<unsigned long long>(mins),
                           static_cast<unsigned long long>(secs));
}

}  // namespace

std::string FormatBytes(std::uint64_t bytes) {
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (bytes >= static_cast<std::uint64_t>(kGiB)) {
        return absl::StrFormat("%.2f GiB", static_cast<double>(bytes) / kGiB);
    }
    if (bytes >= static_cast<std::uint64_t>(kMiB)) {
        return absl::StrFormat("%.2f MiB", static_cast<double>(bytes) / kMiB);
    }
    if (bytes >= static_cast<std::uint64_t>(kKiB)) {
        return absl::StrFormat("%.2f KiB", static_cast<double>(bytes) / kKiB);
    }
    return absl::StrFormat("%llu B", static_cast<unsigned long long>(bytes));
}

std::string FormatProgressLine(absl::string_view label, std::uint64_t transferred,
                               std::uint64_t total, double bytes_per_sec) {
    // Largest IEEE-754 double strictly below 2^64 to avoid UB in double -> uint64_t conversion.
    constexpr double kMaxUint64AsDouble = 18446744073709549568.0;
    const double safe_rate = (std::isfinite(bytes_per_sec) && bytes_per_sec > 0.0)
                                 ? std::min(bytes_per_sec, kMaxUint64AsDouble)
                                 : 0.0;
    const std::string rate_str =
        absl::StrFormat("%s/s", FormatBytes(static_cast<std::uint64_t>(safe_rate)));
    if (total == 0) {
        return absl::StrFormat("%s  %s  (%s)", label, FormatBytes(transferred), rate_str);
    }

    const std::uint64_t clamped = std::min(transferred, total);
    const double pct = 100.0 * static_cast<double>(clamped) / static_cast<double>(total);
    constexpr int kBarWidth = 20;
    const int filled = std::clamp(static_cast<int>((pct / 100.0) * kBarWidth), 0, kBarWidth);

    std::string bar;
    bar.reserve(kBarWidth);
    bar.append(static_cast<std::size_t>(filled), '=');
    if (filled < kBarWidth) {
        bar.push_back('>');
        bar.append(static_cast<std::size_t>(kBarWidth - filled - 1), ' ');
    }

    const std::string eta = FormatEta(total - clamped, bytes_per_sec);
    return absl::StrFormat("%s [%s] %5.1f%%  %s/%s  %s  ETA %s", label, bar, pct,
                           FormatBytes(clamped), FormatBytes(total), rate_str, eta);
}

ProgressReporter::ProgressReporter(bool enabled)
    : enabled_(enabled), is_tty_(enabled && IsStderrTty()) {}

void ProgressReporter::BeginItem(absl::string_view label, std::uint64_t total_bytes,
                                 std::uint64_t initial_offset) {
    if (!enabled_) {
        return;
    }
    absl::MutexLock lock(mu_);
    label_ = std::string(label);
    total_bytes_ = total_bytes;
    initial_offset_ = initial_offset;
    transferred_bytes_ = initial_offset;
    start_time_ = absl::Now();
    last_render_time_ = is_tty_ ? absl::InfinitePast() : start_time_;
    line_active_ = false;
}

void ProgressReporter::Update(std::uint64_t transferred_bytes) {
    if (!enabled_) {
        return;
    }
    absl::MutexLock lock(mu_);
    transferred_bytes_ = transferred_bytes;
    RenderLocked(absl::Now(), /*force=*/false);
}

void ProgressReporter::EndItem() {
    if (!enabled_) {
        return;
    }
    absl::MutexLock lock(mu_);
    if (is_tty_ && line_active_) {
        ClearTtyProgressLine();
        line_active_ = false;
    }
}

void ProgressReporter::RenderLocked(absl::Time now, bool force) {
    const absl::Duration min_interval = is_tty_ ? kTtyRenderInterval : kNonTtyRenderInterval;
    if (!force && (now - last_render_time_) < min_interval) {
        return;
    }
    last_render_time_ = now;

    const double elapsed_sec = std::max(absl::ToDoubleSeconds(now - start_time_), 1e-6);
    const std::uint64_t delta =
        (transferred_bytes_ >= initial_offset_) ? (transferred_bytes_ - initial_offset_) : 0;
    const double speed = static_cast<double>(delta) / elapsed_sec;

    const std::string line = FormatProgressLine(label_, transferred_bytes_, total_bytes_, speed);
    if (is_tty_) {
        WriteTtyProgressLine(line);
        line_active_ = true;
    } else {
        YSFTP_LOG_INFO << "[progress] " << line;
    }
}

}  // namespace ysftp
