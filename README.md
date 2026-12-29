# ysftp

English | [简体中文](README.zh-CN.md)

A **C++17** command-line SFTP client for uploading and downloading files and directories across one or more servers using a concise YAML configuration. All runtime dependencies are vendored and statically linked for single-binary distribution on **macOS**, **Linux (`musl`)**, and **Windows (MSVC `/MT`)**.

## Features

- **Beginner-friendly multi-server YAML**: Sensible engineering defaults (timeouts, adaptive sliding I/O buffer up to 4 MiB, `TCP_NODELAY`, SSH keepalive, automatic parent directory creation, POSIX permission & mtime preservation) are built in—just specify `servers` and `tasks`.
- **Automatic file & recursive directory sync**: Detects single files vs. directories automatically, supports glob `include`/`exclude` filtering (`*`, `?`, `**`), directory subtree pruning, empty directory sync, remote `mkdir -p` caching, and symlink-cycle protection.
- **High-throughput reliable transfer engine**: Non-blocking POSIX sockets + adaptive sliding window I/O up to 4 MiB (`libssh2` + `LibreSSL` Ed25519/AES-GCM + `zlib`), atomic `.ysftp.part` writes, conflict policies (`overwrite`, `skip`, `resume`, `newer`), optional streaming SHA-256 verification, live TTY progress bar, and instant `Ctrl+C` cancellation.
- **Concurrent worker pool & retry backoff**: Multi-threaded scheduler respecting both global `--concurrency` and per-server `max_connections`, reusing SSH/SFTP sessions per worker, with exponential backoff retry (1s → 2s → 4s) on transient network failures.
- **Multi-host broadcast & unified logging**: Target a single server (`server: web1`), a list (`servers: [web1, web2]`), or every server (`servers: all`), expand `{server}`, `{host}`, `{basename}` placeholders, and control structured logs via `--log_level` and `--log_file`.
- **Single-binary static builds**: Semi-static on macOS (system libs only), fully static ELF on Linux via Alpine `musl` (`make docker-musl`), and standalone static `/MT` executable on Windows.

## Quick Start

Create a config file (see [configs/example.yaml](configs/example.yaml)):

```yaml
servers:
  web1:
    host: 192.168.1.101
    user: deploy
    key: ~/.ssh/id_ed25519          # Or password: "..." / password_env: WEB1_PASS
    max_connections: 4              # Optional, defaults to 4

  web2:
    host: 192.168.1.102
    port: 2222                      # Optional, defaults to 22
    user: ops
    password_env: WEB2_PASSWORD

tasks:
  - name: upload-release
    servers: [web1, web2]           # Single server: 'server: web1', or 'servers: all'
    action: upload                  # upload | download
    from: ./dist/                   # Automatically syncs files or directories recursively
    to: /opt/releases/
    on_exists: overwrite            # overwrite | skip | resume | newer
    exclude:
      - "*.log"
      - ".git/**"

  - name: fetch-log
    servers: all
    action: download
    from: /var/log/app.log
    to: ./logs/{server}/            # Expands to ./logs/web1/app.log, ./logs/web2/app.log
```

Run `ysftp`:

```bash
# Preview transfers (including matched directory entries) without connecting
./build/ysftp --config=configs/example.yaml --dry_run

# Execute all tasks with 4 concurrent workers and streaming SHA-256 verification
./build/ysftp --config=configs/example.yaml --concurrency=4 --sha256

# Filter by task/server and write verbose logs to a file
./build/ysftp --config=configs/example.yaml --task=upload-release --server=web1 \
  --log_level=debug --log_file=./ysftp.log

# Show help or version banner
./build/ysftp --help
./build/ysftp --version
```

### Exit Codes

| Code | Meaning |
| :---: | :--- |
| `0` | All transfers succeeded (or `--dry_run` / `--help` / `--version`) |
| `1` | Invalid CLI arguments or YAML configuration error |
| `2` | Connection, host-key verification, or authentication failure |
| `3` | One or more file transfers failed |
| `130` | Interrupted cleanly by `SIGINT` / `SIGTERM` (`Ctrl+C`) |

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
make e2e            # Run real OpenSSH end-to-end integration tests via Docker
make format         # Format include/, src/, and tests/ using .clang-format (4-space indent)
make format-check   # Check code formatting without modifying files
make static         # Native Linux/musl static build (outputs build-musl/ysftp)
make docker-musl    # Build full static Linux/musl binary via Alpine Docker (outputs ./dist/ysftp)
make clean          # Remove build and dist directories
```

### Cross-Distro Static Linux Binary (`musl`)

Build a zero-dependency static ELF binary that runs on any Linux distribution (CentOS 7+, Ubuntu, Debian, Alpine, etc.):

```bash
# Native architecture (exports ./dist/ysftp)
make docker-musl

# Or cross-build linux/amd64 on Apple Silicon
docker buildx build --platform linux/amd64 -f docker/Dockerfile.musl \
  --output type=local,dest=./dist .
```

### Static Windows Binary (MSVC `/MT`)

In a Visual Studio 2022 Developer PowerShell (with Ninja):

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYSFTP_STATIC_LINK=ON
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

This project is licensed under the [MIT + No Capture License (MITNC-1.1)](LICENSE) (`LicenseRef-MITNC-1.1`). Vendored third-party libraries statically linked into `ysftp` remain subject to their respective open-source licenses; full copyright notices and license texts are collected in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
