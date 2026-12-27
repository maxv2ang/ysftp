#pragma once

#include <openssl/evp.h>

#include <string>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace ysftp {

// Streaming SHA-256 hasher backed by LibreSSL EVP.
class Sha256Hasher {
public:
    static absl::StatusOr<Sha256Hasher> Create();

    Sha256Hasher() = default;
    ~Sha256Hasher();

    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;

    Sha256Hasher(Sha256Hasher&& other) noexcept;
    Sha256Hasher& operator=(Sha256Hasher&& other) noexcept;

    absl::Status Update(absl::string_view data);

    // Finalizes the hash and returns lowercase 64-character hex digest.
    absl::StatusOr<std::string> FinalizeHex();

private:
    explicit Sha256Hasher(EVP_MD_CTX* ctx) : ctx_(ctx) {}

    EVP_MD_CTX* ctx_ = nullptr;
    bool finalized_ = false;
};

// Computes lowercase SHA-256 hex digest of a local file on disk.
absl::StatusOr<std::string> ComputeFileSha256(absl::string_view path);

}  // namespace ysftp
