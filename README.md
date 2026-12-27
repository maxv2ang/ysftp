# ysftp

English | [简体中文](README.zh-CN.md)

A **C++17** command-line SFTP client for uploading and downloading files across one or more servers using a concise YAML configuration. All runtime dependencies are vendored and statically linked for single-binary distribution on **macOS** and **Linux (`musl`)**.

## Features

- **Beginner-friendly multi-server YAML**: Sensible engineering defaults (timeouts, 512 KiB sliding I/O buffer, `TCP_NODELAY`, SSH keepalive, automatic parent directory creation, POSIX permission preservation) are built in—just specify `servers` and `tasks`.
- **Multi-host broadcast & path templates**: Target a single server (`server: web1`), a list (`servers: [web1, web2]`), or every server (`servers: all`), and avoid filename collisions on download with `{server}`, `{host}`, and `{basename}` placeholders.
- **Flexible authentication & host-key verification**: Supports Ed25519 / RSA / ECDSA private keys (with optional passphrase), `ssh-agent`, plaintext `password`, `password_env`, and `keyboard-interactive` fallback, plus OpenSSH `known_hosts` verification (`accept_new`, `strict`, or `skip`).
- **Modern crypto & high throughput**: Non-blocking POSIX sockets + `libssh2` backed by `LibreSSL` (`ssh-ed25519`, `aes256-gcm@openssh.com`) and `zlib`.
- **Single-binary static builds**: Semi-static on macOS (system libs only) and fully static ELF on Linux via `musl` (`make static`).

## Quick Start

Create a config file (see [configs/example.yaml](configs/example.yaml)):

```yaml
servers:
  web1:
    host: 192.168.1.101
    user: deploy
    key: ~/.ssh/id_ed25519          # Or password: "..." / password_env: WEB1_PASS

  web2:
    host: 192.168.1.102
    port: 2222                      # Optional, defaults to 22
    user: ops
    password_env: WEB2_PASSWORD

tasks:
  - name: upload-release
    servers: [web1, web2]           # Single server: 'server: web1', or 'servers: all'
    action: upload                  # upload | download
    from: ./dist/app.tar.gz
    to: /opt/releases/              # Trailing '/' keeps the source filename

  - name: fetch-log
    servers: all
    action: download
    from: /var/log/app.log
    to: ./logs/{server}/            # Expands to ./logs/web1/app.log, ./logs/web2/app.log
```

Run `ysftp`:

```bash
# Preview transfers without connecting or writing files
./build/ysftp --config=configs/example.yaml --dry_run

# Execute all tasks
./build/ysftp --config=configs/example.yaml

# Filter by task name or server
./build/ysftp --config=configs/example.yaml --task=upload-release --server=web1

# Show version and linked library banner
./build/ysftp --show_version
```

### Exit Codes

| Code | Meaning |
| :---: | :--- |
| `0` | All transfers succeeded (or `--dry_run` / `--show_version`) |
| `1` | Invalid CLI arguments or YAML configuration error |
| `2` | Connection, host-key verification, or authentication failure |
| `3` | One or more file transfers failed |

## Vendored Dependencies

All runtime dependencies live under `third_party/` and are compiled statically into `ysftp`:

| Library | Version | Path | Purpose |
| :--- | :--- | :--- | :--- |
| **libssh2** | `1.11.1` | `third_party/libssh2` | SSH / SFTP protocol core (Ed25519, AES-GCM, zlib) |
| **LibreSSL** | `4.4.1` | `third_party/libressl` | Static `libcrypto.a` backend and cryptographic primitives |
| **zlib** | `1.4` | `third_party/zlib` | Static `libz.a` for SSH compression |
| **yaml-cpp** | `0.9.0` | `third_party/yaml-cpp` | YAML configuration parser |
| **Abseil C++** | `20260817.0` | `third_party/abseil-cpp` | Flags, logging, `Status`/`StatusOr`, strings, time, `Cleanup`, containers |

## Build & Test

Use the top-level `Makefile` (compatible with both macOS and Linux):

```bash
make build          # Build only build/ysftp (does not require GoogleTest)
make test-build     # Build only unit tests (build/ysftp_tests)
make test           # Build and run all unit tests via ctest
make format         # Format include/, src/, and tests/ using .clang-format (4-space indent)
make format-check   # Check code formatting without modifying files
make static         # Full static Linux/musl build (outputs build-musl/ysftp)
make clean          # Remove build directories
```

Or invoke CMake directly:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ysftp
```

## Installing GoogleTest (Optional, Unit Tests Only)

Building the `ysftp` binary (`make build`) does **not** require GoogleTest. To run `make test` locally, install GoogleTest via your package manager:

```bash
# macOS (Homebrew)
brew install googletest

# Ubuntu / Debian
sudo apt install libgtest-dev

# Alpine Linux
apk add gtest-dev

# Fedora / RHEL
sudo dnf install gtest-devel
```

## License

This project is licensed under the [MIT + No Capture License (MITNC-1.1)](LICENSE) (`LicenseRef-MITNC-1.1`). Vendored third-party libraries under `third_party/` remain subject to their respective original open-source licenses.
