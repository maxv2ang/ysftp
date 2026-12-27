#include "ysftp/util/local_walk.h"

#include <algorithm>
#include <deque>
#include <system_error>
#include <utility>

#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "ysftp/util/glob.h"
#include "ysftp/util/logger.h"

namespace ysftp {

namespace {

struct PendingLocalDir {
    std::filesystem::path local_dir;
    std::string rel_posix;
};

std::string CanonicalKey(const std::filesystem::path& path) {
    std::error_code ec;
    const std::filesystem::path canon = std::filesystem::weakly_canonical(path, ec);
    if (ec) {
        return path.lexically_normal().string();
    }
    return canon.string();
}

}  // namespace

LocalWalkResult WalkLocalDirectory(const std::filesystem::path& root_dir,
                                   const LocalWalkOptions& options) {
    LocalWalkResult result;

    absl::flat_hash_set<std::string> visited_dirs;
    if (options.follow_symlinks) {
        visited_dirs.insert(CanonicalKey(root_dir));
    }

    std::deque<PendingLocalDir> queue;
    queue.push_back(PendingLocalDir{root_dir, ""});

    while (!queue.empty()) {
        if (options.cancel != nullptr && options.cancel->HasBeenNotified()) {
            result.cancelled = true;
            return result;
        }

        const PendingLocalDir current = std::move(queue.front());
        queue.pop_front();

        std::error_code ec;
        std::vector<std::filesystem::directory_entry> entries;
        for (std::filesystem::directory_iterator it(current.local_dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            entries.push_back(*it);
        }
        if (ec) {
            result.errors.push_back(LocalWalkError{
                current.local_dir, absl::PermissionDeniedError(absl::StrCat(
                                       "Cannot read local directory ", current.local_dir.string(),
                                       ": ", ec.message()))});
            continue;
        }

        std::sort(entries.begin(), entries.end(),
                  [](const std::filesystem::directory_entry& a,
                     const std::filesystem::directory_entry& b) {
                      return a.path().filename().string() < b.path().filename().string();
                  });

        bool has_children = false;
        for (const auto& entry : entries) {
            if (options.cancel != nullptr && options.cancel->HasBeenNotified()) {
                result.cancelled = true;
                return result;
            }

            std::error_code st_ec;
            const std::filesystem::file_status sym_st = entry.symlink_status(st_ec);
            if (st_ec) {
                YSFTP_LOG_DEBUG << "Skipping unreadable local entry " << entry.path().string()
                                << ": " << st_ec.message();
                continue;
            }
            if (std::filesystem::is_symlink(sym_st) && !options.follow_symlinks) {
                YSFTP_LOG_DEBUG << "Skipping local symlink: " << entry.path().string();
                continue;
            }

            const std::string name = entry.path().filename().string();
            const std::string rel =
                current.rel_posix.empty() ? name : absl::StrCat(current.rel_posix, "/", name);

            const std::filesystem::file_status st =
                options.follow_symlinks ? entry.status(st_ec) : sym_st;
            if (st_ec) {
                YSFTP_LOG_DEBUG << "Skipping broken/unreadable local entry "
                                << entry.path().string() << ": " << st_ec.message();
                continue;
            }

            if (std::filesystem::is_directory(st)) {
                if (IsDirectoryExcluded(rel, options.exclude)) {
                    continue;
                }
                if (options.follow_symlinks) {
                    const std::string key = CanonicalKey(entry.path());
                    if (!visited_dirs.insert(key).second) {
                        YSFTP_LOG_DEBUG << "Skipping cyclic local directory symlink: "
                                        << entry.path().string();
                        continue;
                    }
                }
                has_children = true;
                queue.push_back(PendingLocalDir{entry.path(), rel});
            } else if (std::filesystem::is_regular_file(st)) {
                if (!MatchesPathFilters(rel, options.include, options.exclude)) {
                    continue;
                }
                has_children = true;
                result.entries.push_back(LocalWalkEntry{entry.path(), rel, /*is_empty_dir=*/false});
            }
        }

        if (!has_children && !current.rel_posix.empty() && options.include.empty()) {
            result.entries.push_back(
                LocalWalkEntry{current.local_dir, current.rel_posix, /*is_empty_dir=*/true});
        }
    }

    return result;
}

}  // namespace ysftp
