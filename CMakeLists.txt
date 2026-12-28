cmake_minimum_required(VERSION 3.16)

project(ysftp VERSION 0.1.0 LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
endif()

option(YSFTP_BUILD_TESTS "Build unit tests (requires system GoogleTest)" OFF)
option(YSFTP_STATIC_LINK "Enable full static linking (for Linux musl builds)" OFF)

# Build all third-party dependencies statically from third_party/.
include(cmake/ThirdParty.cmake)

# ------------------------------------------------------------------------------
# Core library (shared by ysftp CLI and unit tests)
# ------------------------------------------------------------------------------
add_library(ysftp_core STATIC
  src/config/config.cpp
  src/net/tcp_socket.cpp
  src/ssh/libssh2_error.cpp
  src/ssh/sftp_client.cpp
  src/ssh/ssh_session.cpp
  src/transfer/conflict.cpp
  src/transfer/connection.cpp
  src/transfer/progress.cpp
  src/transfer/scheduler.cpp
  src/util/checksum.cpp
  src/util/glob.cpp
  src/util/local_walk.cpp
  src/util/logger.cpp
  src/util/path_util.cpp
  src/util/signal_handler.cpp
  src/version.cpp
)

target_include_directories(ysftp_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_compile_features(ysftp_core PUBLIC cxx_std_17)

target_compile_options(ysftp_core PRIVATE
  -Wall -Wextra -Wpedantic
)

target_link_libraries(ysftp_core
  PUBLIC
    libssh2::libssh2_static
    OpenSSL::Crypto
    ZLIB::ZLIB
    yaml-cpp::yaml-cpp
    absl::base
    absl::cleanup
    absl::flags
    absl::flags_parse
    absl::flat_hash_map
    absl::flat_hash_set
    absl::inlined_vector
    absl::log
    absl::log_globals
    absl::log_initialize
    absl::log_sink
    absl::log_sink_registry
    absl::span
    absl::status
    absl::statusor
    absl::str_format
    absl::strings
    absl::synchronization
    absl::time
)

# ------------------------------------------------------------------------------
# CLI executable
# ------------------------------------------------------------------------------
add_executable(ysftp
  src/main.cpp
)

target_compile_options(ysftp PRIVATE
  -Wall -Wextra -Wpedantic
)

target_link_libraries(ysftp PRIVATE ysftp_core)

if(YSFTP_STATIC_LINK)
  if(APPLE)
    message(WARNING "macOS does not support full -static linking against libSystem; "
                    "all third-party dependencies are already linked statically.")
  else()
    # Full static ELF on Linux/musl + raise default thread stack to 2 MiB (musl default is 128 KiB).
    target_link_options(ysftp PRIVATE
      -static
      -Wl,-z,stack-size=2097152
    )
  endif()
endif()

# ------------------------------------------------------------------------------
# Optional unit tests (never linked into the distributed ysftp binary)
# ------------------------------------------------------------------------------
if(YSFTP_BUILD_TESTS)
  enable_testing()
  find_package(GTest REQUIRED)

  add_executable(ysftp_tests
    tests/checksum_test.cpp
    tests/config_test.cpp
    tests/conflict_test.cpp
    tests/glob_test.cpp
    tests/libssh2_error_test.cpp
    tests/local_walk_test.cpp
    tests/logger_test.cpp
    tests/path_util_test.cpp
    tests/progress_test.cpp
    tests/scheduler_test.cpp
    tests/smoke_test.cpp
  )
  target_link_libraries(ysftp_tests
    PRIVATE
      ysftp_core
      GTest::gtest_main
  )

  include(GoogleTest)
  gtest_discover_tests(ysftp_tests)
endif()
