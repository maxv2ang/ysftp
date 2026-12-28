BUILD_DIR ?= build
STATIC_BUILD_DIR ?= build-musl
BUILD_TYPE ?= Release
PYTHON ?= python3

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    JOBS ?= $(shell sysctl -n hw.ncpu)
else
    JOBS ?= $(shell nproc)
endif

NINJA := $(shell command -v ninja 2>/dev/null)
ifneq ($(NINJA),)
    CMAKE_GEN := -G Ninja
else
    CMAKE_GEN :=
endif

.PHONY: all build test-build test e2e format format-check tidy tidy-check static docker-musl clean help

all: build

help: ## Show available targets
	@echo "ysftp Makefile targets:"
	@echo "  make build        - Build only the ysftp binary ($(BUILD_DIR)/ysftp)"
	@echo "  make test-build   - Build only the unit test binary ($(BUILD_DIR)/ysftp_tests)"
	@echo "  make test         - Build and run all unit tests via ctest"
	@echo "  make e2e          - Run Docker OpenSSH end-to-end integration tests"
	@echo "  make format       - Format C/C++ files in include/, src/, and tests/"
	@echo "  make format-check - Verify code formatting without modifying files"
	@echo "  make tidy         - Run clang-tidy static analysis on src/"
	@echo "  make tidy-check   - Run clang-tidy with warnings treated as errors (CI gate)"
	@echo "  make static       - Build full static Linux/musl binary ($(STATIC_BUILD_DIR)/ysftp)"
	@echo "  make docker-musl  - Build static Linux/musl binary via Docker (exports ./dist/ysftp)"
	@echo "  make clean        - Remove build and dist directories"

build: ## Build only the ysftp CLI binary (does not require GoogleTest)
	@if [ ! -f "$(BUILD_DIR)/CMakeCache.txt" ]; then \
		cmake -S . -B "$(BUILD_DIR)" $(CMAKE_GEN) \
			-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
			-DYSFTP_BUILD_TESTS=OFF; \
	fi
	cmake --build "$(BUILD_DIR)" --target ysftp -j"$(JOBS)"

test-build: ## Build only the unit test executable (requires GoogleTest)
	@if [ ! -f "$(BUILD_DIR)/CMakeCache.txt" ] || ! grep -q '^YSFTP_BUILD_TESTS:BOOL=ON$$' "$(BUILD_DIR)/CMakeCache.txt"; then \
		cmake -S . -B "$(BUILD_DIR)" $(CMAKE_GEN) \
			-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
			-DYSFTP_BUILD_TESTS=ON; \
	fi
	cmake --build "$(BUILD_DIR)" --target ysftp_tests -j"$(JOBS)"

test: test-build ## Build and run all unit tests
	ctest --test-dir "$(BUILD_DIR)" --output-on-failure

e2e: build ## Run real OpenSSH end-to-end integration tests via Docker
	bash scripts/e2e_test.sh

format: ## Format C/C++ sources under include/, src/, and tests/
	$(PYTHON) scripts/format.py

format-check: ## Check formatting without modifying files
	$(PYTHON) scripts/format.py --check

tidy: ## Run clang-tidy static analysis across src/ (skips third_party/)
	@if [ ! -f "$(BUILD_DIR)/compile_commands.json" ]; then \
		cmake -S . -B "$(BUILD_DIR)" $(CMAKE_GEN) \
			-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
			-DYSFTP_BUILD_TESTS=OFF; \
	fi
	$(PYTHON) scripts/tidy.py --build-dir "$(BUILD_DIR)" -j "$(JOBS)"

tidy-check: ## Run clang-tidy treating all warnings as errors
	@if [ ! -f "$(BUILD_DIR)/compile_commands.json" ]; then \
		cmake -S . -B "$(BUILD_DIR)" $(CMAKE_GEN) \
			-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
			-DYSFTP_BUILD_TESTS=OFF; \
	fi
	$(PYTHON) scripts/tidy.py --build-dir "$(BUILD_DIR)" --warnings-as-errors -j "$(JOBS)"

static: ## Full static build for Linux/musl
	cmake -S . -B "$(STATIC_BUILD_DIR)" $(CMAKE_GEN) \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
		-DYSFTP_STATIC_LINK=ON \
		-DYSFTP_BUILD_TESTS=OFF
	cmake --build "$(STATIC_BUILD_DIR)" --target ysftp -j"$(JOBS)"

docker-musl: ## Build full static Linux/musl binary via Alpine Docker into ./dist/ysftp
	docker build -f docker/Dockerfile.musl --output type=local,dest=./dist .

clean: ## Clean build artifacts
	rm -rf "$(BUILD_DIR)" "$(STATIC_BUILD_DIR)" dist
