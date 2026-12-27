#include "ysftp/version.h"

#include <libssh2.h>
#include <openssl/crypto.h>
#include <zlib.h>

#include "absl/strings/str_format.h"

namespace ysftp {

std::string BuildVersionBanner() {
    return absl::StrFormat("ysftp %s (libssh2 %s | %s | zlib %s)", kVersion, libssh2_version(0),
                           OpenSSL_version(OPENSSL_VERSION), zlibVersion());
}

}  // namespace ysftp
