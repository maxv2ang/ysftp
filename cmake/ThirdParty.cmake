# In-tree static build of all five third-party dependencies:
#   1. zlib-1.4
#   2. libressl-4.4.1 (static libcrypto)
#   3. libssh2-1.11.1 (linked against in-tree LibreSSL + zlib)
#   4. yaml-cpp-0.9.0
#   5. abseil-cpp-20260817.0

set(YSFTP_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party")

# Enforce static builds for all subprojects.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static libraries" FORCE)

# ------------------------------------------------------------------------------
# 1. zlib-1.4
# ------------------------------------------------------------------------------
set(YSFTP_ZLIB_SOURCE_DIR "${YSFTP_THIRD_PARTY_DIR}/zlib")
set(YSFTP_ZLIB_BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/third_party/zlib")

set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE)

add_subdirectory("${YSFTP_ZLIB_SOURCE_DIR}" "${YSFTP_ZLIB_BINARY_DIR}" EXCLUDE_FROM_ALL)

# ------------------------------------------------------------------------------
# 2. libressl-4.4.1
# ------------------------------------------------------------------------------
set(LIBRESSL_APPS OFF CACHE BOOL "" FORCE)
set(LIBRESSL_TESTS OFF CACHE BOOL "" FORCE)
set(LIBRESSL_SKIP_INSTALL ON CACHE BOOL "" FORCE)
set(ENABLE_ASM ON CACHE BOOL "" FORCE)

add_subdirectory(
  "${YSFTP_THIRD_PARTY_DIR}/libressl"
  "${CMAKE_CURRENT_BINARY_DIR}/third_party/libressl"
  EXCLUDE_FROM_ALL
)

# ------------------------------------------------------------------------------
# 3. libssh2-1.11.1 (wired to in-tree LibreSSL + zlib via cmake/shims)
# ------------------------------------------------------------------------------
set(CRYPTO_BACKEND "OpenSSL" CACHE STRING "" FORCE)
set(ENABLE_ZLIB_COMPRESSION ON CACHE BOOL "" FORCE)
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

set(_saved_cmake_module_path "${CMAKE_MODULE_PATH}")
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/shims")

add_subdirectory(
  "${YSFTP_THIRD_PARTY_DIR}/libssh2"
  "${CMAKE_CURRENT_BINARY_DIR}/third_party/libssh2"
  EXCLUDE_FROM_ALL
)

set(CMAKE_MODULE_PATH "${_saved_cmake_module_path}")
unset(_saved_cmake_module_path)

add_dependencies(libssh2_static crypto zlibstatic)

# ------------------------------------------------------------------------------
# 4. yaml-cpp-0.9.0
# ------------------------------------------------------------------------------
set(YAML_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_INSTALL OFF CACHE BOOL "" FORCE)
set(YAML_CPP_FORMAT_SOURCE OFF CACHE BOOL "" FORCE)

add_subdirectory(
  "${YSFTP_THIRD_PARTY_DIR}/yaml-cpp"
  "${CMAKE_CURRENT_BINARY_DIR}/third_party/yaml-cpp"
  EXCLUDE_FROM_ALL
)

# ------------------------------------------------------------------------------
# 5. abseil-cpp-20260817.0
# ------------------------------------------------------------------------------
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
set(ABSL_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(ABSL_USE_SYSTEM_INCLUDES ON CACHE BOOL "" FORCE)

add_subdirectory(
  "${YSFTP_THIRD_PARTY_DIR}/abseil-cpp"
  "${CMAKE_CURRENT_BINARY_DIR}/third_party/abseil"
  EXCLUDE_FROM_ALL
)
