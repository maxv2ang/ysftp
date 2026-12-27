# Shim FindZLIB module that routes libssh2 to the in-tree static zlib target
# without modifying third_party/libssh2-1.11.1.

if(NOT TARGET zlibstatic)
  message(FATAL_ERROR "In-tree zlib target 'zlibstatic' must be added before finding ZLIB.")
endif()

set(ZLIB_FOUND TRUE)
set(ZLIB_VERSION_STRING "1.4")
set(ZLIB_INCLUDE_DIRS
  "${YSFTP_ZLIB_SOURCE_DIR}"
  "${YSFTP_ZLIB_BINARY_DIR}"
)
set(ZLIB_LIBRARIES ZLIB::ZLIB)

if(NOT TARGET ZLIB::ZLIB)
  add_library(ZLIB::ZLIB INTERFACE IMPORTED GLOBAL)
  set_target_properties(ZLIB::ZLIB PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${ZLIB_INCLUDE_DIRS}"
    INTERFACE_LINK_LIBRARIES "$<BUILD_INTERFACE:zlibstatic>"
  )
endif()
