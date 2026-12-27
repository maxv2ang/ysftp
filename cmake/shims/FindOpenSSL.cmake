# Shim FindOpenSSL module that routes libssh2 to the in-tree static LibreSSL
# crypto target without modifying third_party/libssh2-1.11.1.

if(NOT TARGET crypto)
  message(FATAL_ERROR "In-tree LibreSSL target 'crypto' must be added before finding OpenSSL.")
endif()

set(OPENSSL_FOUND TRUE)
set(OPENSSL_VERSION "4.4.1")
set(OPENSSL_INCLUDE_DIR "${CMAKE_BINARY_DIR}/include")
set(OPENSSL_CRYPTO_LIBRARY OpenSSL::Crypto)
set(OPENSSL_LIBRARIES OpenSSL::Crypto)

if(NOT TARGET OpenSSL::Crypto)
  add_library(OpenSSL::Crypto INTERFACE IMPORTED GLOBAL)
  set_target_properties(OpenSSL::Crypto PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_BINARY_DIR}/include"
    INTERFACE_LINK_LIBRARIES "$<BUILD_INTERFACE:crypto>"
  )
endif()
