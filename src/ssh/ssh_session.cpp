#include "ysftp/ssh/ssh_session.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "ysftp/ssh/auth_chain.h"
#include "ysftp/ssh/libssh2_error.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/platform.h"

namespace ysftp {

namespace {

std::once_flag g_libssh2_init_once;
int g_libssh2_init_rc = 0;

absl::Status EnsureLibssh2Initialized() {
    std::call_once(g_libssh2_init_once, [] { g_libssh2_init_rc = libssh2_init(0); });
    if (g_libssh2_init_rc != 0) {
        return absl::InternalError(
            absl::StrCat("libssh2_init() failed with code ", g_libssh2_init_rc));
    }
    return absl::OkStatus();
}

std::string FormatSha256Fingerprint(LIBSSH2_SESSION* session) {
    const char* raw_hash = libssh2_hostkey_hash(session, LIBSSH2_HOSTKEY_HASH_SHA256);
    if (raw_hash == nullptr) {
        return "<unavailable>";
    }
    std::string b64 = absl::Base64Escape(absl::string_view(raw_hash, 32));
    while (!b64.empty() && b64.back() == '=') {
        b64.pop_back();
    }
    return absl::StrCat("SHA256:", b64);
}

int MapHostKeyTypeMask(int key_type) {
    switch (key_type) {
        case LIBSSH2_HOSTKEY_TYPE_RSA:
            return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
        case LIBSSH2_HOSTKEY_TYPE_DSS:
            return LIBSSH2_KNOWNHOST_KEY_SSHDSS;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
        case LIBSSH2_HOSTKEY_TYPE_ED25519:
            return LIBSSH2_KNOWNHOST_KEY_ED25519;
        default:
            return 0;
    }
}

absl::Status VerifyHostKey(SshSession& ssh, const ServerConfig& server) {
    const std::string fingerprint = FormatSha256Fingerprint(ssh.raw());
    if (server.host_key_policy == HostKeyPolicy::kSkip) {
        YSFTP_LOG_WARN << "Skipping host key verification for " << server.host << ":" << server.port
                       << " (" << fingerprint << ")";
        return absl::OkStatus();
    }

    std::size_t key_len = 0;
    int key_type = LIBSSH2_HOSTKEY_TYPE_UNKNOWN;
    const char* key = libssh2_session_hostkey(ssh.raw(), &key_len, &key_type);
    if (key == nullptr || key_len == 0) {
        return absl::InternalError(
            absl::StrCat("Failed to retrieve server host key for ", server.host, ":", server.port));
    }

    const int kh_key_mask = MapHostKeyTypeMask(key_type);
    if (kh_key_mask == 0) {
        return absl::UnimplementedError(absl::StrCat("Unsupported host key type (", key_type,
                                                     ") for ", server.host, ":", server.port));
    }

    LIBSSH2_KNOWNHOSTS* nh = libssh2_knownhost_init(ssh.raw());
    if (nh == nullptr) {
        return absl::InternalError("libssh2_knownhost_init() failed");
    }
    absl::Cleanup free_nh = [nh] { libssh2_knownhost_free(nh); };

    // Serialize known_hosts read-check-write across concurrent worker threads so TOFU updates
    // never truncate/corrupt the file or drop peer keys.
    static auto* const kKnownHostsMutex = new absl::Mutex();
    absl::MutexLock known_hosts_lock(*kKnownHostsMutex);

    std::error_code ec;
    const std::filesystem::path kh_path = PathFromUtf8(server.known_hosts_file);
    const bool kh_exists =
        !server.known_hosts_file.empty() && std::filesystem::exists(kh_path, ec) && !ec;
    if (kh_exists) {
        auto kh_content = ReadLocalFileToString(server.known_hosts_file);
        if (!kh_content.ok()) {
            return absl::PermissionDeniedError(absl::StrCat("Failed to read known_hosts file '",
                                                            server.known_hosts_file,
                                                            "': ", kh_content.status().message()));
        }
        for (absl::string_view line : absl::StrSplit(*kh_content, '\n')) {
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            if (line.empty()) {
                continue;
            }
            const int read_rc = libssh2_knownhost_readline(nh, line.data(), line.size(),
                                                           LIBSSH2_KNOWNHOST_FILE_OPENSSH);
            if (read_rc != 0) {
                return absl::PermissionDeniedError(
                    absl::StrCat("Failed to parse known_hosts file '", server.known_hosts_file,
                                 "' (err=", read_rc, ")"));
            }
        }
    }

    struct libssh2_knownhost* matched = nullptr;
    const int check = libssh2_knownhost_checkp(
        nh, server.host.c_str(), server.port, key, key_len,
        LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | kh_key_mask, &matched);

    switch (check) {
        case LIBSSH2_KNOWNHOST_CHECK_MATCH:
            YSFTP_LOG_DEBUG << "Host key verified for " << server.host << ":" << server.port << " ("
                            << fingerprint << ")";
            return absl::OkStatus();

        case LIBSSH2_KNOWNHOST_CHECK_MISMATCH:
            return absl::PermissionDeniedError(absl::StrCat(
                "HOST KEY MISMATCH for ", server.host, ":", server.port, " (got ", fingerprint,
                "). Possible MITM attack; inspect ", server.known_hosts_file));

        case LIBSSH2_KNOWNHOST_CHECK_NOTFOUND: {
            if (server.host_key_policy == HostKeyPolicy::kStrict) {
                return absl::PermissionDeniedError(absl::StrCat(
                    "Unknown host key for ", server.host, ":", server.port, " (", fingerprint,
                    ") under host_key=strict policy; add it to ", server.known_hosts_file));
            }
            // HostKeyPolicy::kAcceptNew (TOFU): trust on first use and persist atomically.
            const std::string host_entry = (server.port == defaults::kPort)
                                               ? server.host
                                               : absl::StrCat("[", server.host, "]:", server.port);
            const int add_rc = libssh2_knownhost_addc(
                nh, host_entry.c_str(), /*salt=*/nullptr, key, key_len, /*comment=*/nullptr, 0,
                LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | kh_key_mask, nullptr);
            if (add_rc != 0) {
                return absl::InternalError(
                    absl::StrCat("Failed to record new host key for ", host_entry));
            }
            if (!server.known_hosts_file.empty()) {
                const std::filesystem::path parent = kh_path.parent_path();
                if (!parent.empty()) {
                    const bool created = std::filesystem::create_directories(parent, ec);
                    if (created && !ec) {
                        SetLocalPermissions(PathToUtf8(parent), 0700).IgnoreError();
                    }
                }

                std::string serialized;
                std::vector<char> line_buf(4096);
                struct libssh2_knownhost* store = nullptr;
                struct libssh2_knownhost* prev = nullptr;
                bool serialize_ok = true;
                for (;;) {
                    const int get_rc = libssh2_knownhost_get(nh, &store, prev);
                    if (get_rc == 1) {
                        break;
                    }
                    if (get_rc < 0 || store == nullptr) {
                        serialize_ok = false;
                        break;
                    }
                    std::size_t out_len = 0;
                    int wr_rc =
                        libssh2_knownhost_writeline(nh, store, line_buf.data(), line_buf.size(),
                                                    &out_len, LIBSSH2_KNOWNHOST_FILE_OPENSSH);
                    if (wr_rc == LIBSSH2_ERROR_BUFFER_TOO_SMALL && out_len > 0) {
                        line_buf.resize(out_len + 1);
                        wr_rc =
                            libssh2_knownhost_writeline(nh, store, line_buf.data(), line_buf.size(),
                                                        &out_len, LIBSSH2_KNOWNHOST_FILE_OPENSSH);
                    }
                    if (wr_rc != 0) {
                        serialize_ok = false;
                        break;
                    }
                    serialized.append(line_buf.data(), out_len);
                    prev = store;
                }

                static std::atomic<std::uint64_t> tmp_seq{0};
                const std::string tmp_path =
                    absl::StrCat(server.known_hosts_file, ".ysftp.tmp.",
                                 tmp_seq.fetch_add(1, std::memory_order_relaxed));
                absl::Cleanup remove_tmp = [&tmp_path] { RemoveLocalFileNoexcept(tmp_path); };

                bool persisted = false;
                if (serialize_ok) {
                    std::FILE* fp = OpenLocalFile(tmp_path, "wb");
                    if (fp != nullptr) {
                        const bool wrote_all = serialized.empty() ||
                                               std::fwrite(serialized.data(), 1, serialized.size(),
                                                           fp) == serialized.size();
                        const bool closed_ok = (std::fclose(fp) == 0);
                        if (wrote_all && closed_ok) {
                            SetLocalPermissions(tmp_path, 0600).IgnoreError();
                            if (AtomicReplaceLocalFile(tmp_path, server.known_hosts_file).ok()) {
                                std::move(remove_tmp).Cancel();
                                persisted = true;
                            }
                        }
                    }
                }

                if (!persisted) {
                    YSFTP_LOG_WARN << "Accepted new host key for " << host_entry << " ("
                                   << fingerprint << ") but failed to persist to "
                                   << server.known_hosts_file;
                } else {
                    YSFTP_LOG_INFO << "Accepted and saved new host key for " << host_entry << " ("
                                   << fingerprint << ")";
                }
            }
            return absl::OkStatus();
        }

        default:
            return absl::InternalError(
                absl::StrCat("Host key verification failed for ", server.host, ":", server.port));
    }
}

absl::Status WaitBeforeDeadline(SshSession& ssh, absl::Time deadline, absl::string_view phase) {
    const absl::Duration rem = deadline - absl::Now();
    if (rem <= absl::ZeroDuration()) {
        return absl::DeadlineExceededError(absl::StrCat(phase, " timed out"));
    }
    return ssh.WaitSocket(rem);
}

absl::Status Authenticate(SshSession& ssh, const ServerConfig& server, absl::Time deadline) {
    std::string offered_methods;
    for (;;) {
        const char* list = libssh2_userauth_list(ssh.raw(), server.user.data(),
                                                 static_cast<unsigned int>(server.user.size()));
        if (list != nullptr) {
            offered_methods = list;
            break;
        }
        if (libssh2_userauth_authenticated(ssh.raw()) != 0) {
            return absl::OkStatus();
        }
        if (libssh2_session_last_errno(ssh.raw()) == LIBSSH2_ERROR_EAGAIN) {
            absl::Status wait = WaitBeforeDeadline(ssh, deadline, "SSH authentication negotiation");
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        break;
    }

    YSFTP_LOG_DEBUG << "Server " << server.name << " offered auth methods: " << offered_methods;

    AuthContext ctx;
    ctx.ssh = &ssh;
    ctx.server = &server;
    ctx.offered_methods = offered_methods;
    ctx.deadline = deadline;
    return DefaultAuthChain().Execute(ctx);
}

}  // namespace

SshSession::SshSession(TcpSocket socket, LIBSSH2_SESSION* session, absl::Duration io_timeout,
                       const absl::Notification* cancel)
    : socket_(std::move(socket)), session_(session), io_timeout_(io_timeout), cancel_(cancel) {}

SshSession::~SshSession() {
    Close();
}

SshSession::SshSession(SshSession&& other) noexcept
    : socket_(std::move(other.socket_)),
      session_(other.session_),
      io_timeout_(other.io_timeout_),
      cancel_(other.cancel_) {
    other.session_ = nullptr;
    other.cancel_ = nullptr;
}

SshSession& SshSession::operator=(SshSession&& other) noexcept {
    if (this != &other) {
        Close();
        socket_ = std::move(other.socket_);
        session_ = other.session_;
        io_timeout_ = other.io_timeout_;
        cancel_ = other.cancel_;
        other.session_ = nullptr;
        other.cancel_ = nullptr;
    }
    return *this;
}

void SshSession::Close() {
    if (session_ != nullptr) {
        const absl::Time deadline = absl::Now() + absl::Seconds(2);
        while (libssh2_session_disconnect(session_, "Normal Shutdown") == LIBSSH2_ERROR_EAGAIN) {
            if (absl::Now() >= deadline || !socket_.is_open()) {
                break;
            }
            if (!WaitSocket(absl::Milliseconds(200)).ok()) {
                break;
            }
        }
        // Shut down the socket (without closing the handle yet) so any remaining non-blocking
        // channel teardown inside libssh2_session_free() terminates instead of returning EAGAIN.
        socket_.Shutdown();
        for (int attempts = 0; attempts < 64; ++attempts) {
            if (libssh2_session_free(session_) != LIBSSH2_ERROR_EAGAIN) {
                break;
            }
        }
        session_ = nullptr;
    }
    socket_.Close();
}

absl::Status SshSession::WaitSocket(absl::Duration timeout) const {
    if (session_ == nullptr || !socket_.is_open()) {
        return absl::FailedPreconditionError("SSH session is not connected");
    }
    const int dir = libssh2_session_block_directions(session_);
    const bool want_read = (dir & LIBSSH2_SESSION_BLOCK_INBOUND) != 0;
    const bool want_write = (dir & LIBSSH2_SESSION_BLOCK_OUTBOUND) != 0;
    IoWaitEvents events = IoWaitEvents::kRead;
    if (want_read && want_write) {
        events = IoWaitEvents::kReadWrite;
    } else if (want_write) {
        events = IoWaitEvents::kWrite;
    }
    return TcpSocket::WaitReady(socket_.fd(), events, timeout, cancel_);
}

void SshSession::MaybeSendKeepalive() const {
    if (session_ == nullptr) {
        return;
    }
    int seconds_to_next = 0;
    (void)libssh2_keepalive_send(session_, &seconds_to_next);
}

absl::StatusOr<SshSession> SshSession::Connect(const ServerConfig& server,
                                               const absl::Notification* cancel) {
    absl::Status init_status = EnsureLibssh2Initialized();
    if (!init_status.ok()) {
        return init_status;
    }

    const absl::Time connect_deadline = absl::Now() + server.connect_timeout;

    SocketOptions sock_opts;
    sock_opts.connect_timeout = server.connect_timeout;
    sock_opts.tcp_nodelay = server.tcp_nodelay;
    sock_opts.keepalive = true;

    auto sock = TcpSocket::Connect(server.host, server.port, sock_opts, cancel);
    if (!sock.ok()) {
        return sock.status();
    }

    LIBSSH2_SESSION* raw_session = libssh2_session_init();
    if (raw_session == nullptr) {
        return absl::InternalError("libssh2_session_init() failed");
    }

    libssh2_session_set_blocking(raw_session, 0);
    // LIBSSH2_FLAG_SIGPIPE=0 enables MSG_NOSIGNAL on send() where supported (Linux).
    (void)libssh2_session_flag(raw_session, LIBSSH2_FLAG_SIGPIPE, 0);
    (void)libssh2_session_flag(raw_session, LIBSSH2_FLAG_COMPRESS, server.compression ? 1 : 0);

    // Prefer hardware-accelerated AEAD ciphers (AES-NI / ARMv8 Crypto via LibreSSL) over
    // libssh2's software ChaCha20 implementation, while keeping full legacy fallbacks.
    constexpr const char* kPreferredCiphers =
        "aes128-gcm@openssh.com,aes256-gcm@openssh.com,chacha20-poly1305@openssh.com,"
        "aes128-ctr,aes256-ctr,aes192-ctr,aes128-cbc,aes256-cbc";
    const int cs_rc =
        libssh2_session_method_pref(raw_session, LIBSSH2_METHOD_CRYPT_CS, kPreferredCiphers);
    const int sc_rc =
        libssh2_session_method_pref(raw_session, LIBSSH2_METHOD_CRYPT_SC, kPreferredCiphers);
    if (cs_rc != 0 || sc_rc != 0) {
        YSFTP_LOG_DEBUG << "Could not apply preferred SSH cipher list; using libssh2 defaults";
    }

    if (server.keepalive_interval_sec > 0) {
        libssh2_keepalive_config(raw_session, /*want_reply=*/1,
                                 static_cast<unsigned int>(server.keepalive_interval_sec));
    }

    SshSession ssh(std::move(*sock), raw_session, server.io_timeout, cancel);

    for (;;) {
        const int rc =
            libssh2_session_handshake(ssh.raw(), static_cast<libssh2_socket_t>(ssh.socket_fd()));
        if (rc == 0) {
            break;
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            absl::Status wait = WaitBeforeDeadline(ssh, connect_deadline, "SSH handshake");
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return Libssh2SessionError(
            ssh.raw(), absl::StrCat("SSH handshake failed for ", server.host, ":", server.port));
    }

    const char* crypt_cs = libssh2_session_methods(ssh.raw(), LIBSSH2_METHOD_CRYPT_CS);
    const char* crypt_sc = libssh2_session_methods(ssh.raw(), LIBSSH2_METHOD_CRYPT_SC);
    YSFTP_LOG_DEBUG << "Negotiated SSH ciphers for " << server.name
                    << ": cs=" << (crypt_cs != nullptr ? crypt_cs : "<unknown>")
                    << ", sc=" << (crypt_sc != nullptr ? crypt_sc : "<unknown>");

    absl::Status hostkey_status = VerifyHostKey(ssh, server);
    if (!hostkey_status.ok()) {
        return hostkey_status;
    }

    absl::Status auth_status = Authenticate(ssh, server, connect_deadline);
    if (!auth_status.ok()) {
        return auth_status;
    }

    return ssh;
}

}  // namespace ysftp
