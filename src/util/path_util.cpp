#include "ysftp/util/path_util.h"

#include <cstdlib>
#include <filesystem>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"

namespace ysftp {

namespace {

bool IsSafeFilename(absl::string_view name) {
    return !name.empty() && name != "/" && name != "." && name != ".." &&
           !absl::StrContains(name, '/');
}

}  // namespace

std::string ExpandLocalTilde(absl::string_view path) {
    if (path.empty() || path[0] != '~') {
        return std::string(path);
    }
    if (path.size() > 1 && path[1] != '/') {
        return std::string(path);
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] == '\0') {
        return std::string(path);
    }
    absl::string_view home_sv(home);
    while (home_sv.size() > 1 && home_sv.back() == '/') {
        home_sv.remove_suffix(1);
    }
    if (path.size() == 1) {
        return std::string(home_sv);
    }
    return absl::StrCat(home_sv, path.substr(1));
}

std::string InferLocalDirFallbackName(absl::string_view expanded_local) {
    absl::string_view trimmed = expanded_local;
    while (trimmed.size() > 1 && trimmed.back() == '/') {
        trimmed.remove_suffix(1);
    }
    std::string name = std::filesystem::path(std::string(trimmed)).filename().string();
    if (name.empty() || name == "." || name == "..") {
        std::error_code ec;
        const std::filesystem::path canon =
            std::filesystem::weakly_canonical(std::string(expanded_local), ec);
        if (!ec) {
            name = canon.filename().string();
        }
    }
    if (!IsSafeFilename(name)) {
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

bool HasPathTraversal(absl::string_view relative_path) {
    if (relative_path.empty()) {
        return false;
    }
    if (relative_path.front() == '/') {
        return true;
    }
    int depth = 0;
    for (absl::string_view seg : absl::StrSplit(relative_path, '/', absl::SkipEmpty())) {
        if (seg == ".") {
            continue;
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
    absl::string_view trimmed_src = local_src;
    while (trimmed_src.size() > 1 && trimmed_src.back() == '/') {
        trimmed_src.remove_suffix(1);
    }
    const std::string filename =
        std::filesystem::path(std::string(trimmed_src)).filename().string();
    if (!IsSafeFilename(filename)) {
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
    if (!IsSafeFilename(filename)) {
        return absl::InvalidArgumentError(
            absl::StrCat("Invalid remote source filename in path: ", remote_src));
    }

    if (local_dst.empty()) {
        return (std::filesystem::path(".") / std::string(filename)).lexically_normal().string();
    }

    const bool ends_with_slash = local_dst.back() == '/';
    std::filesystem::path dst_path(ExpandLocalTilde(local_dst));
    if (dst_kind == DestinationKind::kDirectory || ends_with_slash) {
        dst_path /= std::string(filename);
    }
    return dst_path.lexically_normal().string();
}

}  // namespace ysftp
