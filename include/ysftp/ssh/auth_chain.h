#pragma once

#include <memory>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "ysftp/config/config.h"

namespace ysftp {

class SshSession;

// Context passed along the SSH authentication Chain of Responsibility.
struct AuthContext {
    SshSession* ssh = nullptr;
    const ServerConfig* server = nullptr;
    absl::string_view offered_methods;
    absl::Time deadline = absl::InfiniteFuture();
};

// Returns true if target appears in the server's comma-separated userauth list (or list is empty).
bool IsAuthMethodOffered(absl::string_view offered_methods, absl::string_view target);

// Single handler in the SSH authentication Chain of Responsibility.
class AuthHandler {
public:
    virtual ~AuthHandler() = default;

    virtual absl::string_view name() const = 0;
    virtual bool CanHandle(const AuthContext& ctx) const = 0;
    virtual absl::Status Authenticate(const AuthContext& ctx) const = 0;
};

// Executes applicable AuthHandlers in priority order until one succeeds or a fatal
// cancellation/timeout error occurs.
class AuthChain {
public:
    void AddHandler(std::unique_ptr<AuthHandler> handler);

    absl::Status Execute(const AuthContext& ctx) const;

private:
    std::vector<std::unique_ptr<AuthHandler>> handlers_;
};

// Factory building the standard ysftp authentication chain:
//   1. Explicit private key file (with optional passphrase)
//   2. ssh-agent identities (when no explicit key/password configured)
//   3. Default ~/.ssh/id_{ed25519,ecdsa,rsa} keys (when no explicit key/password configured)
//   4. Password authentication
//   5. Keyboard-interactive authentication (using configured password)
AuthChain BuildDefaultAuthChain();

// Returns a shared immutable instance of the default authentication chain.
const AuthChain& DefaultAuthChain();

}  // namespace ysftp
