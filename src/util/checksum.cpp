#include "ysftp/util/checksum.h"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "ysftp/util/platform.h"

namespace ysftp {

Sha256Hasher::~Sha256Hasher() {
    if (ctx_ != nullptr) {
        EVP_MD_CTX_free(ctx_);
        ctx_ = nullptr;
    }
}

Sha256Hasher::Sha256Hasher(Sha256Hasher&& other) noexcept
    : ctx_(other.ctx_), finalized_(other.finalized_) {
    other.ctx_ = nullptr;
    other.finalized_ = true;
}

Sha256Hasher& Sha256Hasher::operator=(Sha256Hasher&& other) noexcept {
    if (this != &other) {
        if (ctx_ != nullptr) {
            EVP_MD_CTX_free(ctx_);
        }
        ctx_ = other.ctx_;
        finalized_ = other.finalized_;
        other.ctx_ = nullptr;
        other.finalized_ = true;
    }
    return *this;
}

absl::StatusOr<Sha256Hasher> Sha256Hasher::Create() {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr) {
        return absl::InternalError("EVP_MD_CTX_new() failed");
    }
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        return absl::InternalError("EVP_DigestInit_ex(EVP_sha256) failed");
    }
    return Sha256Hasher(ctx);
}

absl::Status Sha256Hasher::Update(absl::string_view data) {
    if (ctx_ == nullptr || finalized_) {
        return absl::FailedPreconditionError("Sha256Hasher is not active");
    }
    if (data.empty()) {
        return absl::OkStatus();
    }
    if (EVP_DigestUpdate(ctx_, data.data(), data.size()) != 1) {
        return absl::InternalError("EVP_DigestUpdate() failed");
    }
    return absl::OkStatus();
}

absl::StatusOr<std::string> Sha256Hasher::FinalizeHex() {
    if (ctx_ == nullptr || finalized_) {
        return absl::FailedPreconditionError("Sha256Hasher already finalized or uninitialized");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_len = 0;
    finalized_ = true;
    if (EVP_DigestFinal_ex(ctx_, digest.data(), &digest_len) != 1) {
        return absl::InternalError("EVP_DigestFinal_ex() failed");
    }
    std::string hex;
    hex.reserve(static_cast<std::size_t>(digest_len) * 2);
    for (unsigned int i = 0; i < digest_len; ++i) {
        absl::StrAppendFormat(&hex, "%02x", static_cast<unsigned int>(digest[i]));
    }
    return hex;
}

absl::StatusOr<std::string> ComputeFileSha256(absl::string_view path) {
    errno = 0;
    std::FILE* fp = OpenLocalFile(path, "rb");
    if (fp == nullptr) {
        const int err = errno;
        if (err == EACCES || err == EPERM) {
            return absl::PermissionDeniedError(
                absl::StrCat("Cannot open file for SHA-256 ", path, ": ", FormatErrno(err)));
        }
        if (err == EISDIR) {
            return absl::InvalidArgumentError(
                absl::StrCat("Cannot compute SHA-256 of directory: ", path));
        }
        if (err == ENOENT || err == ENOTDIR) {
            return absl::NotFoundError(
                absl::StrCat("Cannot open file for SHA-256 ", path, ": ", FormatErrno(err)));
        }
        return absl::InternalError(
            absl::StrCat("Cannot open file for SHA-256 ", path, ": ", FormatErrno(err)));
    }
    absl::Cleanup close_fp = [fp] { (void)std::fclose(fp); };

    auto hasher = Sha256Hasher::Create();
    if (!hasher.ok()) {
        return hasher.status();
    }

    constexpr std::size_t kChunkSize = std::size_t{64} * 1024;
    std::vector<char> buf(kChunkSize);
    for (;;) {
        errno = 0;
        const std::size_t n = std::fread(buf.data(), 1, kChunkSize, fp);
        if (n > 0) {
            absl::Status st = hasher->Update(absl::string_view(buf.data(), n));
            if (!st.ok()) {
                return st;
            }
        }
        if (n < kChunkSize) {
            if (std::ferror(fp) != 0) {
                const int err = errno;
                if (err == EISDIR) {
                    return absl::InvalidArgumentError(
                        absl::StrCat("Cannot compute SHA-256 of directory: ", path));
                }
                return absl::InternalError(
                    absl::StrCat("Error reading file ", path, ": ", FormatErrno(err)));
            }
            break;
        }
    }
    return hasher->FinalizeHex();
}

}  // namespace ysftp
