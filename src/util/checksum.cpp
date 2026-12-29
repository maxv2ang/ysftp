#include "ysftp/util/checksum.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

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
    const std::string path_str(path);
    errno = 0;
    std::ifstream in(PathFromUtf8(path), std::ios::binary);
    if (!in.is_open()) {
        return absl::NotFoundError(
            absl::StrCat("Cannot open file for SHA-256 ", path_str, ": ", FormatErrno(errno)));
    }

    auto hasher = Sha256Hasher::Create();
    if (!hasher.ok()) {
        return hasher.status();
    }

    std::vector<char> buf(std::size_t{64} * 1024);
    for (;;) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::size_t n = static_cast<std::size_t>(in.gcount());
        if (n > 0) {
            absl::Status st = hasher->Update(absl::string_view(buf.data(), n));
            if (!st.ok()) {
                return st;
            }
        }
        if (in.bad()) {
            return absl::InternalError(absl::StrCat("Error reading file ", path_str));
        }
        if (in.eof()) {
            break;
        }
    }
    return hasher->FinalizeHex();
}

}  // namespace ysftp
