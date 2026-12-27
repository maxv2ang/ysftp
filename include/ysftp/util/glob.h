#pragma once

#include <string>

#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace ysftp {

// Matches a POSIX relative path against a glob pattern supporting:
//   '*'  - zero or more characters except '/'
//   '?'  - any single character except '/'
//   '**' - zero or more path segments across '/'
bool GlobMatch(absl::string_view pattern, absl::string_view path);

// Returns true if relative_path passes include/exclude filter lists.
// Patterns without '/' match against both the full relative path and its basename.
// Excludes take precedence over includes; an empty include list accepts all non-excluded paths.
bool MatchesPathFilters(absl::string_view relative_path,
                        absl::Span<const std::string> include_patterns,
                        absl::Span<const std::string> exclude_patterns);

// Returns true if an entire relative directory subtree can be pruned based on exclude_patterns
// (matches either the directory path itself or any immediate child under it, e.g. ".git/**").
bool IsDirectoryExcluded(absl::string_view rel_dir, absl::Span<const std::string> exclude_patterns);

}  // namespace ysftp
