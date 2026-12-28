#include "ysftp/util/glob.h"

#include <algorithm>
#include <cstddef>
#include <string>

#include "absl/container/inlined_vector.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

using SegmentList = absl::InlinedVector<absl::string_view, 16>;

// Matches a single path segment (no '/') against a segment pattern supporting '*' and '?'.
bool MatchSegment(absl::string_view pat, absl::string_view seg) {
    std::size_t p = 0;
    std::size_t s = 0;
    std::size_t star_p = absl::string_view::npos;
    std::size_t star_s = 0;

    while (s < seg.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == seg[s])) {
            ++p;
            ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star_p = p++;
            star_s = s;
        } else if (star_p != absl::string_view::npos) {
            p = star_p + 1;
            s = ++star_s;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') {
        ++p;
    }
    return p == pat.size();
}

bool MatchSegmentVectors(const SegmentList& pat_segs, const SegmentList& path_segs) {
    const std::size_t m = pat_segs.size();
    const std::size_t n = path_segs.size();

    // dp[j] = whether pat_segs[0..i) matches path_segs[0..j).
    absl::InlinedVector<char, 16> dp(n + 1, 0);
    absl::InlinedVector<char, 16> next(n + 1, 0);
    dp[0] = 1;

    for (std::size_t i = 0; i < m; ++i) {
        std::fill(next.begin(), next.end(), 0);
        if (pat_segs[i] == "**") {
            // '**' matches zero or more path segments.
            bool any = false;
            for (std::size_t j = 0; j <= n; ++j) {
                if (dp[j] != 0) {
                    any = true;
                }
                if (any) {
                    next[j] = 1;
                }
            }
        } else {
            for (std::size_t j = 0; j < n; ++j) {
                if (dp[j] != 0 && MatchSegment(pat_segs[i], path_segs[j])) {
                    next[j + 1] = 1;
                }
            }
        }
        dp.swap(next);
    }

    return dp[n] != 0;
}

bool PatternMatchesPath(absl::string_view pattern, absl::string_view relative_path) {
    if (pattern.empty()) {
        return false;
    }
    // Basename-only patterns (no '/') match directly against the basename (zero allocation).
    if (!absl::StrContains(pattern, '/')) {
        return MatchSegment(pattern, RemoteBasename(relative_path));
    }
    return GlobMatch(pattern, relative_path);
}

}  // namespace

bool GlobMatch(absl::string_view pattern, absl::string_view path) {
    if (pattern.empty()) {
        return path.empty();
    }
    const SegmentList pat_segs = absl::StrSplit(pattern, '/', absl::SkipEmpty());
    const SegmentList path_segs = absl::StrSplit(path, '/', absl::SkipEmpty());
    return MatchSegmentVectors(pat_segs, path_segs);
}

bool MatchesPathFilters(absl::string_view relative_path,
                        absl::Span<const std::string> include_patterns,
                        absl::Span<const std::string> exclude_patterns) {
    for (const std::string& exc : exclude_patterns) {
        if (PatternMatchesPath(exc, relative_path)) {
            return false;
        }
    }
    if (include_patterns.empty()) {
        return true;
    }
    for (const std::string& inc : include_patterns) {
        if (PatternMatchesPath(inc, relative_path)) {
            return true;
        }
    }
    return false;
}

bool IsDirectoryExcluded(absl::string_view rel_dir,
                         absl::Span<const std::string> exclude_patterns) {
    if (exclude_patterns.empty()) {
        return false;
    }
    if (!MatchesPathFilters(rel_dir, {}, exclude_patterns)) {
        return true;
    }
    const std::string probe = absl::StrCat(rel_dir, "/_");
    return !MatchesPathFilters(probe, {}, exclude_patterns);
}

}  // namespace ysftp
