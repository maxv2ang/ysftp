#include "ysftp/util/logger.h"

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "absl/base/log_severity.h"
#include "absl/base/thread_annotations.h"
#include "absl/log/globals.h"
#include "absl/log/initialize.h"
#include "absl/log/log_entry.h"
#include "absl/log/log_sink.h"
#include "absl/log/log_sink_registry.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

struct FileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f != nullptr) {
            std::fflush(f);
            std::fclose(f);
        }
    }
};
using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

struct ConsoleSync {
    absl::Mutex mu;
    bool tty_progress_active ABSL_GUARDED_BY(mu) = false;
};

// Intentionally leaked singleton (Abseil TotW #140) so teardown order can never invalidate stderr
// synchronization if logging occurs late during shutdown.
ConsoleSync& GetConsoleSync() {
    static auto* const instance = new ConsoleSync();
    return *instance;
}

struct LoggerLifecycleState {
    absl::Mutex mu;
    bool active ABSL_GUARDED_BY(mu) = false;
};

LoggerLifecycleState& GetLifecycleState() {
    static auto* const instance = new LoggerLifecycleState();
    return *instance;
}

std::once_flag g_absl_log_init_once;

void EnsureAbseilLogInitialized() {
    std::call_once(g_absl_log_init_once, [] { absl::InitializeLog(); });
}

LogLevel EntryToLogLevel(const absl::LogEntry& entry) {
    if (entry.verbosity() != absl::LogEntry::kNoVerbosityLevel) {
        return LogLevel::kDebug;
    }
    switch (entry.log_severity()) {
        case absl::LogSeverity::kInfo:
            return LogLevel::kInfo;
        case absl::LogSeverity::kWarning:
            return LogLevel::kWarn;
        case absl::LogSeverity::kError:
        case absl::LogSeverity::kFatal:
            return LogLevel::kError;
    }
    return LogLevel::kInfo;
}

std::string FormatTimestamp(absl::Time timestamp) {
    return absl::FormatTime("%Y-%m-%d %H:%M:%S", timestamp, absl::LocalTimeZone());
}

std::string FormatWithTimestamp(absl::string_view ts, LogLevel level, absl::string_view message,
                                absl::string_view source_basename, int source_line) {
    if (!source_basename.empty()) {
        return absl::StrFormat("%s [%-5s] [%s:%d] %s", ts, ToString(level), source_basename,
                               source_line, message);
    }
    return absl::StrFormat("%s [%-5s] %s", ts, ToString(level), message);
}

class FormattedLogSink final : public absl::LogSink {
public:
    FormattedLogSink(const LogOptions& options, UniqueFile file)
        : write_to_stderr_(options.write_to_stderr),
          stderr_is_tty_(options.write_to_stderr && ::isatty(STDERR_FILENO) != 0),
          show_source_location_(options.show_source_location),
          has_file_(file != nullptr),
          file_(std::move(file)) {}

    ~FormattedLogSink() override = default;

    FormattedLogSink(const FormattedLogSink&) = delete;
    FormattedLogSink& operator=(const FormattedLogSink&) = delete;

    void Send(const absl::LogEntry& entry) override {
        const LogLevel level = EntryToLogLevel(entry);
        const bool console_source = show_source_location_ || (level == LogLevel::kDebug);
        const std::string ts = FormatTimestamp(entry.timestamp());

        std::string console_line;
        if (write_to_stderr_) {
            console_line =
                FormatWithTimestamp(ts, level, entry.text_message(),
                                    console_source ? entry.source_basename() : absl::string_view{},
                                    entry.source_line());
        }

        std::string file_line;
        if (has_file_) {
            if (write_to_stderr_ && console_source) {
                file_line = console_line;
            } else {
                file_line = FormatWithTimestamp(ts, level, entry.text_message(),
                                                entry.source_basename(), entry.source_line());
            }
        }

        if (write_to_stderr_) {
            ConsoleSync& console = GetConsoleSync();
            absl::MutexLock lock(console.mu);
            if (stderr_is_tty_ && console.tty_progress_active) {
                std::fputs("\r\033[K", stderr);
                console.tty_progress_active = false;
            }
            std::fwrite(console_line.data(), 1, console_line.size(), stderr);
            std::fputc('\n', stderr);
            if (level >= LogLevel::kWarn || stderr_is_tty_) {
                std::fflush(stderr);
            }
        }

        if (has_file_) {
            absl::MutexLock lock(file_mu_);
            if (file_ != nullptr) {
                std::fwrite(file_line.data(), 1, file_line.size(), file_.get());
                std::fputc('\n', file_.get());
                if (level >= LogLevel::kWarn) {
                    std::fflush(file_.get());
                }
            }
        }
    }

    void Flush() override {
        if (write_to_stderr_) {
            ConsoleSync& console = GetConsoleSync();
            absl::MutexLock lock(console.mu);
            std::fflush(stderr);
        }
        if (has_file_) {
            absl::MutexLock lock(file_mu_);
            if (file_ != nullptr) {
                std::fflush(file_.get());
            }
        }
    }

private:
    bool write_to_stderr_ = true;
    bool stderr_is_tty_ = false;
    bool show_source_location_ = false;
    bool has_file_ = false;

    absl::Mutex file_mu_;
    UniqueFile file_ ABSL_GUARDED_BY(file_mu_);
};

}  // namespace

struct ScopedLogger::Impl {
    std::unique_ptr<FormattedLogSink> sink;
    bool sink_registered = false;
    bool owns_lifecycle = false;
    absl::LogSeverityAtLeast prev_min_level = absl::LogSeverityAtLeast::kInfo;
    absl::LogSeverityAtLeast prev_stderr_threshold = absl::LogSeverityAtLeast::kError;
    int prev_vlog_level = 0;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    ~Impl() {
        if (sink_registered && sink != nullptr) {
            absl::FlushLogSinks();
            absl::RemoveLogSink(sink.get());
        }
        if (owns_lifecycle) {
            absl::SetGlobalVLogLevel(prev_vlog_level);
            absl::SetMinLogLevel(prev_min_level);
            absl::SetStderrThreshold(prev_stderr_threshold);

            LoggerLifecycleState& lifecycle = GetLifecycleState();
            absl::MutexLock lock(lifecycle.mu);
            lifecycle.active = false;
        }
    }
};

absl::StatusOr<LogLevel> ParseLogLevel(absl::string_view value) {
    if (absl::EqualsIgnoreCase(value, "debug")) {
        return LogLevel::kDebug;
    }
    if (absl::EqualsIgnoreCase(value, "info")) {
        return LogLevel::kInfo;
    }
    if (absl::EqualsIgnoreCase(value, "warn") || absl::EqualsIgnoreCase(value, "warning")) {
        return LogLevel::kWarn;
    }
    if (absl::EqualsIgnoreCase(value, "error")) {
        return LogLevel::kError;
    }
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid --log_level '", value, "'. Expected: debug, info, warn, or error"));
}

absl::string_view ToString(LogLevel level) {
    switch (level) {
        case LogLevel::kDebug:
            return "DEBUG";
        case LogLevel::kInfo:
            return "INFO";
        case LogLevel::kWarn:
            return "WARN";
        case LogLevel::kError:
            return "ERROR";
    }
    return "INFO";
}

std::string FormatLogLine(absl::Time timestamp, LogLevel level, absl::string_view message,
                          absl::string_view source_basename, int source_line) {
    return FormatWithTimestamp(FormatTimestamp(timestamp), level, message, source_basename,
                               source_line);
}

void WriteTtyProgressLine(absl::string_view line) {
    ConsoleSync& console = GetConsoleSync();
    absl::MutexLock lock(console.mu);
    std::fputs("\r\033[K", stderr);
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fflush(stderr);
    console.tty_progress_active = true;
}

void ClearTtyProgressLine() {
    ConsoleSync& console = GetConsoleSync();
    absl::MutexLock lock(console.mu);
    if (console.tty_progress_active) {
        std::fputs("\r\033[K", stderr);
        std::fflush(stderr);
        console.tty_progress_active = false;
    }
}

ScopedLogger::ScopedLogger(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ScopedLogger::~ScopedLogger() = default;

ScopedLogger::ScopedLogger(ScopedLogger&& other) noexcept = default;

ScopedLogger& ScopedLogger::operator=(ScopedLogger&& other) noexcept = default;

void ScopedLogger::Flush() {
    if (impl_ != nullptr) {
        absl::FlushLogSinks();
    }
}

absl::StatusOr<ScopedLogger> ScopedLogger::Init(const LogOptions& options) {
    EnsureAbseilLogInitialized();

    UniqueFile file;
    if (!options.log_file.empty()) {
        const std::string expanded_path = ExpandLocalTilde(options.log_file);
        file.reset(std::fopen(expanded_path.c_str(), "ab"));
        if (file == nullptr) {
            return absl::PermissionDeniedError(
                absl::StrCat("Cannot open log file '", expanded_path, "': ", std::strerror(errno)));
        }
    }

    auto impl = std::make_unique<Impl>();
    {
        LoggerLifecycleState& lifecycle = GetLifecycleState();
        absl::MutexLock lock(lifecycle.mu);
        if (lifecycle.active) {
            return absl::FailedPreconditionError("ScopedLogger is already active");
        }
        lifecycle.active = true;
        impl->owns_lifecycle = true;
    }

    impl->prev_min_level = absl::MinLogLevel();
    impl->prev_stderr_threshold = absl::StderrThreshold();
    impl->prev_vlog_level = absl::SetGlobalVLogLevel(options.level == LogLevel::kDebug ? 1 : 0);

    absl::LogSeverityAtLeast min_sev = absl::LogSeverityAtLeast::kInfo;
    switch (options.level) {
        case LogLevel::kDebug:
        case LogLevel::kInfo:
            min_sev = absl::LogSeverityAtLeast::kInfo;
            break;
        case LogLevel::kWarn:
            min_sev = absl::LogSeverityAtLeast::kWarning;
            break;
        case LogLevel::kError:
            min_sev = absl::LogSeverityAtLeast::kError;
            break;
    }

    // Disable Abseil's built-in duplicate stderr writer; our custom sink owns formatting.
    absl::SetStderrThreshold(absl::LogSeverityAtLeast::kInfinity);
    absl::SetMinLogLevel(min_sev);

    impl->sink = std::make_unique<FormattedLogSink>(options, std::move(file));
    absl::AddLogSink(impl->sink.get());
    impl->sink_registered = true;
    return ScopedLogger(std::move(impl));
}

}  // namespace ysftp
