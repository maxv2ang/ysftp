#include "ysftp/util/path_util.h"

#include <filesystem>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "ysftp/util/platform.h"

namespace ysftp {

namespace {

bool IsPathSep(char c) {
    return c == '/' || c == '\\';
}

}  // namespace

absl::string_view LocalBasename(absl::string_view path) {
    while (path.size() > 1 && IsPathSep(path.back())) {
        // Keep root separator on "C:\" or "/".
        if (path.size() == 3 && path[1] == ':') {
            break;
        }
        path.remove_suffix(1);
    }
    if (path.empty() || path == "/" || path == "\\" ||
        (path.size() == 3 && path[1] == ':' && IsPathSep(path[2]))) {
        return "";
    }
    const std::size_t pos = path.find_last_of("/\\");
    return pos == absl::string_view::npos ? path : path.substr(pos + 1);
}

std::string ExpandLocalTilde(absl::string_view path) {
    if (path.empty() || path[0] != '~') {
        return std::string(path);
    }
    if (path.size() > 1 && !IsPathSep(path[1])) {
        return std::string(path);
    }
    const std::string home = GetHomeDirectory();
    if (home.empty()) {
        return std::string(path);
    }
    absl::string_view home_sv(home);
    while (home_sv.size() > 1 && IsPathSep(home_sv.back())) {
        if (home_sv.size() == 3 && home_sv[1] == ':') {
            break;
        }
        home_sv.remove_suffix(1);
    }
    if (path.size() == 1) {
        return std::string(home_sv);
    }
    if (!home_sv.empty() && IsPathSep(home_sv.back())) {
        return absl::StrCat(home_sv, path.substr(2));
    }
    return absl::StrCat(home_sv, path.substr(1));
}

std::string InferLocalDirFallbackName(absl::string_view expanded_local) {
    std::string name(LocalBasename(expanded_local));
    if (name.empty() || name == "." || name == "..") {
        std::error_code ec;
        const std::filesystem::path canon =
            std::filesystem::weakly_canonical(PathFromUtf8(expanded_local), ec);
        if (!ec) {
            name = PathToUtf8(canon.filename());
        }
    }
    if (!IsSafePathComponent(name)) {
        return "";
    }
    return name;
}

std::string NormalizeRemotePath(absl::string_view path) {
    if (path.empty()) {
        return "";
    }
    const bool is_abs = path.front() == '/';
    std::vector<absl::string_view> parts;
    for (absl::string_view seg : absl::StrSplit(path, '/', absl::SkipEmpty())) {
        if (seg == ".") {
            continue;
        }
        if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!is_abs) {
                parts.push_back(seg);
            }
            continue;
        }
        parts.push_back(seg);
    }

    if (parts.empty()) {
        return is_abs ? "/" : ".";
    }
    std::string joined = absl::StrJoin(parts, "/");
    return is_abs ? absl::StrCat("/", joined) : joined;
}

std::string JoinRemotePath(absl::string_view base, absl::string_view child) {
    if (child.empty()) {
        return NormalizeRemotePath(base);
    }
    if (child.front() == '/') {
        return NormalizeRemotePath(child);
    }
    if (base.empty() || base == ".") {
        return NormalizeRemotePath(child);
    }
    return NormalizeRemotePath(absl::StrCat(base, "/", child));
}

absl::string_view RemoteBasename(absl::string_view path) {
    while (path.size() > 1 && path.back() == '/') {
        path.remove_suffix(1);
    }
    if (path == "/" || path.empty()) {
        return path;
    }
    const std::size_t pos = path.rfind('/');
    return pos == absl::string_view::npos ? path : path.substr(pos + 1);
}

absl::string_view RemoteDirname(absl::string_view path) {
    while (path.size() > 1 && path.back() == '/') {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return ".";
    }
    if (path == "/") {
        return "/";
    }
    const std::size_t pos = path.rfind('/');
    if (pos == absl::string_view::npos) {
        return ".";
    }
    if (pos == 0) {
        return "/";
    }
    return path.substr(0, pos);
}

bool IsSafePathComponent(absl::string_view name) {
    return !name.empty() && name != "." && name != ".." && !absl::StrContains(name, '/') &&
           !absl::StrContains(name, '\\') && !absl::StrContains(name, '\0') &&
           !(name.size() >= 2 && name[1] == ':');
}

bool HasPathTraversal(absl::string_view relative_path) {
    if (relative_path.empty()) {
        return false;
    }
    if (relative_path.front() == '/' || relative_path.front() == '\\' ||
        absl::StrContains(relative_path, '\\') || absl::StrContains(relative_path, '\0') ||
        (relative_path.size() >= 2 && relative_path[1] == ':')) {
        return true;
    }
    int depth = 0;
    for (absl::string_view seg : absl::StrSplit(relative_path, '/', absl::SkipEmpty())) {
        if (seg == ".") {
            continue;
        }
        if (seg.size() >= 2 && seg[1] == ':') {
            return true;
        }
        if (seg == "..") {
            --depth;
            if (depth < 0) {
                return true;
            }
        } else {
            ++depth;
        }
    }
    return false;
}

std::string ExpandPathTemplate(absl::string_view pattern, absl::string_view server_name,
                               absl::string_view host, absl::string_view basename) {
    return absl::StrReplaceAll(
        pattern, {{"{server}", server_name}, {"{host}", host}, {"{basename}", basename}});
}

absl::StatusOr<std::string> ResolveUploadRemotePath(absl::string_view local_src,
                                                    absl::string_view remote_dst,
                                                    absl::string_view remote_home,
                                                    DestinationKind dst_kind) {
    const absl::string_view filename = LocalBasename(local_src);
    if (!IsSafePathComponent(filename)) {
        return absl::InvalidArgumentError(
            absl::StrCat("Invalid local source filename in path: ", local_src));
    }

    if (remote_dst.empty()) {
        return JoinRemotePath(remote_home, filename);
    }

    std::string expanded;
    if (remote_dst == "~") {
        expanded = std::string(remote_home);
    } else if (absl::StartsWith(remote_dst, "~/")) {
        expanded = JoinRemotePath(remote_home, remote_dst.substr(2));
    } else if (remote_dst.front() != '/') {
        expanded = JoinRemotePath(remote_home, remote_dst);
    } else {
        expanded = std::string(remote_dst);
    }

    if (dst_kind == DestinationKind::kDirectory || remote_dst.back() == '/' || remote_dst == "~") {
        return JoinRemotePath(expanded, filename);
    }
    return NormalizeRemotePath(expanded);
}

absl::StatusOr<std::string> ResolveDownloadLocalPath(absl::string_view remote_src,
                                                     absl::string_view local_dst,
                                                     DestinationKind dst_kind) {
    const absl::string_view filename = RemoteBasename(remote_src);
    if (!IsSafePathComponent(filename)) {
        return absl::InvalidArgumentError(
            absl::StrCat("Invalid remote source filename in path: ", remote_src));
    }

    if (local_dst.empty()) {
        return PathToUtf8((std::filesystem::path(".") / PathFromUtf8(filename)).lexically_normal());
    }

    const bool ends_with_sep = IsPathSep(local_dst.back());
    std::filesystem::path dst_path = PathFromUtf8(ExpandLocalTilde(local_dst));
    if (dst_kind == DestinationKind::kDirectory || ends_with_sep) {
        dst_path /= PathFromUtf8(filename);
    }
    return PathToUtf8(dst_path.lexically_normal());
}

}  // namespace ysftp
