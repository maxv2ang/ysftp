# Contributing to ysftp

Thank you for your interest in contributing to `ysftp`! This guide covers setting up a local development environment, running quality checks, and submitting pull requests.

## Prerequisites

- **C++17 compiler**: Clang, GCC (`clang++` / `g++`), or MSVC (Visual Studio 2022 on Windows)
- **CMake** (>= 3.20) and **Ninja** (recommended; falls back to Make)
- **Python 3** (for `scripts/format.py` and `scripts/tidy.py`)
- **GoogleTest** (only required for building and running unit tests):
  - macOS: `brew install googletest`
  - Ubuntu / Debian: `sudo apt-get install libgtest-dev`
- **LLVM tools** (for formatting and static analysis):
  - macOS: `brew install llvm` (`scripts/tidy.py` auto-discovers Homebrew's keg-only `clang-tidy`)
  - Ubuntu / Debian: `sudo apt-get install clang-format clang-tidy`
- **Docker** (optional, for E2E OpenSSH tests and Linux musl static builds)

All runtime C/C++ dependencies (`libssh2`, `LibreSSL`, `zlib`, `yaml-cpp`, `abseil-cpp`) are vendored under `third_party/`. Do not modify files inside `third_party/` unless intentionally upgrading a vendored dependency.

## Common Development Commands

```bash
# Build only the ysftp binary (no GoogleTest required)
make build

# Build and run all unit tests
make test

# Auto-format C/C++ sources (include/, src/, tests/)
make format

# Verify formatting without modifying files (CI gate)
make format-check

# Run clang-tidy static analysis treating all warnings as errors (CI gate)
make tidy-check

# Run real OpenSSH end-to-end tests in an ephemeral Docker container
make e2e

# Build a fully static Linux musl binary into ./dist/ysftp via Docker
make docker-musl
```

### Running Sanitizers Locally

To build and test with AddressSanitizer + UndefinedBehaviorSanitizer (or ThreadSanitizer), configure a dedicated build directory:

```bash
cmake -S . -B build-asan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DYSFTP_BUILD_TESTS=ON \
  -DYSFTP_WARNINGS_AS_ERRORS=ON \
  -DYSFTP_SANITIZER=ASAN_UBSAN
cmake --build build-asan --target ysftp_tests
ctest --test-dir build-asan --output-on-failure
```

Replace `ASAN_UBSAN` with `TSAN` for ThreadSanitizer.

## Code Style & Architecture Guidelines

- **Language standard**: C++17 (`-Wall -Wextra -Wpedantic -Wshadow -Wthread-safety` with `-Werror` in CI).
- **Formatting**: 4-space indentation enforced by `.clang-format` via `make format`.
- **Static analysis**: `.clang-tidy` checks must pass cleanly via `make tidy-check`.
- **Error handling**: Use `absl::Status` / `absl::StatusOr<T>` across internal APIs (no exceptions across module boundaries).
- **Logging**: Always use `YSFTP_LOG_{DEBUG,INFO,WARN,ERROR}` from `ysftp/util/logger.h` for runtime output (only CLI flag/help/version messages in `src/cli.cpp` and pre-logger startup errors in `src/main.cpp` use `absl::PrintF` / `absl::FPrintF`); never write directly to `std::cout` / `std::cerr`.
- **Dependency layering**: Keep lower layers (`util/`, `config/`, `ssh/`) independent of higher layers (`transfer/`).
- **Headers**: Include standard headers explicitly for Linux/musl GCC portability (do not rely on macOS libc++ transitive includes).

## Commit Message Convention

We follow [Conventional Commits](https://www.conventionalcommits.org/) with clear semantic scopes:

```text
<type>(<scope>): <short imperative summary>
```

Common types: `feat`, `fix`, `refactor`, `perf`, `test`, `docs`, `ci`, `chore`, `build`.

Examples:
- `feat(transfer): add bandwidth rate limit decorator`
- `fix(ssh): handle EAGAIN during known_hosts lookup`
- `refactor(scheduler): extract job dispatcher monitor object`
- `docs(readme): document dry-run filtering behavior`

## Pull Request Workflow

1. Fork the repository and create a topic branch from `main`.
2. Make focused, well-tested changes and add unit tests under `tests/`.
3. Run the local quality gates before pushing:
   ```bash
   make format && make format-check && make build && make test && make tidy-check
   ```
4. Open a pull request against `main` and fill out the PR template.
5. Ensure all CI gates (`format-check`, `clang-tidy`, `build-and-test (ubuntu)`, `build-and-test (windows)`, `sanitizers`, `e2e`, `musl-static`) are green.

## License

By contributing to `ysftp`, you agree that your contributions will be licensed under the project's [MIT + No Capture License (MITNC-1.1)](LICENSE).
