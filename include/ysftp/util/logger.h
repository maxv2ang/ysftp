#pragma once

#include <memory>
#include <string>

#include "absl/log/log.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace ysftp {

enum class LogLevel {
    kDebug,
    kInfo,
    kWarn,
    kError,
};

struct LogOptions {
    LogLevel level = LogLevel::kInfo;
    std::string log_file;
    bool show_source_location = false;
    bool write_to_stderr = true;
};

// Parses "debug", "info", "warn"/"warning", or "error" (case-insensitive).
absl::StatusOr<LogLevel> ParseLogLevel(absl::string_view value);

absl::string_view ToString(LogLevel level);

// Pure formatting helper for a single log record (exposed for unit testing).
// Includes "[source_basename:source_line]" whenever source_basename is non-empty.
std::string FormatLogLine(absl::Time timestamp, LogLevel level, absl::string_view message,
                          absl::string_view source_basename = {}, int source_line = 0);

// Thread-safe TTY stderr progress helpers synchronized with console log writes.
void WriteTtyProgressLine(absl::string_view line);
void ClearTtyProgressLine();

// Process-wide RAII logger controller that initializes Abseil logging once, applies
// thresholds, registers a formatted sink (stderr + optional file), and restores state on exit.
// Only one ScopedLogger instance may be active at a time.
class ScopedLogger {
public:
    static absl::StatusOr<ScopedLogger> Init(const LogOptions& options = {});

    ScopedLogger() = default;
    ~ScopedLogger();

    ScopedLogger(const ScopedLogger&) = delete;
    ScopedLogger& operator=(const ScopedLogger&) = delete;

    ScopedLogger(ScopedLogger&& other) noexcept;
    ScopedLogger& operator=(ScopedLogger&& other) noexcept;

    void Flush();

private:
    struct Impl;
    explicit ScopedLogger(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl_;
};

}  // namespace ysftp

// Unified logging macros built on Abseil Log (lazy evaluation + automatic file:line capture).
#define YSFTP_LOG_DEBUG VLOG(1)
#define YSFTP_LOG_INFO LOG(INFO)
#define YSFTP_LOG_WARN LOG(WARNING)
#define YSFTP_LOG_ERROR LOG(ERROR)
