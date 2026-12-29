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
option(YSFTP_WARNINGS_AS_ERRORS "Treat compiler warnings as errors for ysftp targets" OFF)
option(YSFTP_ENABLE_LTO "Enable Link-Time Optimization (IPO/LTO) for Release builds" OFF)
set(YSFTP_SANITIZER "OFF" CACHE STRING "Sanitizer mode: OFF, ASAN_UBSAN, or TSAN")
set_property(CACHE YSFTP_SANITIZER PROPERTY STRINGS "OFF" "ASAN_UBSAN" "TSAN")

# Enable PIC/PIE for normal builds (Linux ASLR + shared-safe static libs);
# skip forced PIC for pure -static musl builds to preserve maximum old-kernel compatibility.
if(NOT YSFTP_STATIC_LINK)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

# Sanitizers change Abseil's ABI (e.g. SwissTable generation pointers under ASan and
# Mutex annotations under TSan), so sanitizer flags must apply consistently across both
# third_party/ and ysftp C/C++ targets (never ASM files). Warning flags stay ysftp-only.
if(YSFTP_SANITIZER STREQUAL "ASAN_UBSAN")
  add_compile_options(
    $<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=address,undefined>
    $<$<COMPILE_LANGUAGE:C,CXX>:-fno-omit-frame-pointer>
  )
  add_link_options(-fsanitize=address,undefined)
elseif(YSFTP_SANITIZER STREQUAL "TSAN")
  add_compile_options(
    $<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=thread>
    $<$<COMPILE_LANGUAGE:C,CXX>:-fno-omit-frame-pointer>
  )
  add_link_options(-fsanitize=thread)
elseif(NOT YSFTP_SANITIZER STREQUAL "OFF")
  message(FATAL_ERROR "Unsupported YSFTP_SANITIZER='${YSFTP_SANITIZER}'. Expected OFF, ASAN_UBSAN, or TSAN.")
endif()

# Build all third-party dependencies statically from third_party/.
include(cmake/ThirdParty.cmake)

function(ysftp_apply_target_options target_name)
  target_compile_options(${target_name} PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wformat=2
    -Wimplicit-fallthrough
    -Wnull-dereference
    -Wundef
    -Wdouble-promotion
    -fstack-protector-strong
    -ffunction-sections
    -fdata-sections
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(${target_name} PRIVATE -Wthread-safety)
  endif()
  if(YSFTP_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
  endif()
  if(YSFTP_SANITIZER STREQUAL "OFF")
    target_compile_options(${target_name} PRIVATE
      $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:-D_FORTIFY_SOURCE=2>
    )
  endif()
endfunction()

function(ysftp_apply_executable_link_options target_name)
  if(APPLE)
    target_link_options(${target_name} PRIVATE -Wl,-dead_strip)
  else()
    target_link_options(${target_name} PRIVATE
      -Wl,--gc-sections
      -Wl,-z,noexecstack
    )
    if(NOT YSFTP_STATIC_LINK)
      target_link_options(${target_name} PRIVATE -Wl,-z,relro -Wl,-z,now)
    endif()
  endif()
endfunction()

# ------------------------------------------------------------------------------
# Core library (shared by ysftp CLI and unit tests)
# ------------------------------------------------------------------------------
add_library(ysftp_core STATIC
  src/config/config.cpp
  src/net/tcp_socket.cpp
  src/ssh/auth_chain.cpp
  src/ssh/libssh2_error.cpp
  src/ssh/sftp_client.cpp
  src/ssh/ssh_session.cpp
  src/transfer/conflict.cpp
  src/transfer/connection.cpp
  src/transfer/file_transfer_template.cpp
  src/transfer/planner.cpp
  src/transfer/progress.cpp
  src/transfer/retry_policy.cpp
  src/transfer/scheduler.cpp
  src/transfer/transfer_observer.cpp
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

ysftp_apply_target_options(ysftp_core)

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
    absl::flags_usage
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

ysftp_apply_target_options(ysftp)
ysftp_apply_executable_link_options(ysftp)

if(YSFTP_ENABLE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT ysftp_ipo_supported OUTPUT ysftp_ipo_error)
  if(ysftp_ipo_supported)
    set_property(TARGET ysftp_core ysftp PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    message(WARNING "YSFTP_ENABLE_LTO requested but IPO/LTO is not supported: ${ysftp_ipo_error}")
  endif()
endif()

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
    tests/auth_chain_test.cpp
    tests/checksum_test.cpp
    tests/config_test.cpp
    tests/conflict_test.cpp
    tests/glob_test.cpp
    tests/libssh2_error_test.cpp
    tests/local_walk_test.cpp
    tests/logger_test.cpp
    tests/path_util_test.cpp
    tests/planner_test.cpp
    tests/progress_test.cpp
    tests/scheduler_test.cpp
    tests/smoke_test.cpp
    tests/transfer_observer_test.cpp
  )
  target_link_libraries(ysftp_tests
    PRIVATE
      ysftp_core
      GTest::gtest_main
  )
  ysftp_apply_target_options(ysftp_tests)
  ysftp_apply_executable_link_options(ysftp_tests)

  include(GoogleTest)
  gtest_discover_tests(ysftp_tests)
endif()
