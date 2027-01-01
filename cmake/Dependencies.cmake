# ==============================================================================
# Dependencies (via CPM.cmake)
# ==============================================================================
include(CPM)

find_package(OpenSSL 3.0 REQUIRED)

# ---------------------------------------------------------------------------
# OpenSSL QUIC capability detection (QUIC client: 3.2+, test server: 3.5+)
# ---------------------------------------------------------------------------
include(CheckCXXSourceCompiles)
include(CMakePushCheckState)
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES OpenSSL::SSL OpenSSL::Crypto)
check_cxx_source_compiles("
#include <openssl/opensslv.h>
#include <openssl/ssl.h>
#if OPENSSL_VERSION_NUMBER < 0x30200000L || defined(OPENSSL_NO_QUIC)
#error \"OpenSSL QUIC client requires OpenSSL >= 3.2 without OPENSSL_NO_QUIC\"
#endif
int main() {
    const SSL_METHOD* m = OSSL_QUIC_client_method();
    return m != nullptr ? 0 : 1;
}
" YADDNSC_HAS_QUIC)
check_cxx_source_compiles("
#include <openssl/opensslv.h>
#include <openssl/ssl.h>
#if OPENSSL_VERSION_NUMBER < 0x30500000L || defined(OPENSSL_NO_QUIC)
#error \"OpenSSL QUIC server requires OpenSSL >= 3.5 without OPENSSL_NO_QUIC\"
#endif
int main() {
    const SSL_METHOD* m = OSSL_QUIC_server_method();
    return m != nullptr ? 0 : 1;
}
" YADDNSC_HAS_QUIC_SERVER)
cmake_pop_check_state()

# ---------------------------------------------------------------------------
# glaze – JSON/reflection library
# ---------------------------------------------------------------------------
# The installed C++ SDK exposes Glaze through yaddnsc::plugin_sdk. Install its
# headers and metadata only under yaddnsc-owned paths so a distro Glaze package
# cannot collide with the bundled copy. Restore the project install dirs as soon
# as the Glaze subproject has captured its own rules.
set(YADDNSC_GLAZE_VERSION "7.8.2")
set(glaze_INSTALL ON CACHE BOOL "Install Glaze package metadata for the yaddnsc SDK" FORCE)
set(glaze_INSTALL_CMAKEDIR "share/yaddnsc/vendor/glaze" CACHE PATH "Install Glaze metadata under the yaddnsc-private prefix" FORCE)
set(YADDNSC_PROJECT_INSTALL_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
set(YADDNSC_PROJECT_INSTALL_DATADIR "${CMAKE_INSTALL_DATADIR}")
set(CMAKE_INSTALL_INCLUDEDIR "include/yaddnsc/vendor")
set(CMAKE_INSTALL_DATADIR "share/yaddnsc/vendor")
CPMAddPackage(
    NAME glaze
    GITHUB_REPOSITORY stephenberry/glaze
    GIT_TAG v${YADDNSC_GLAZE_VERSION}
    EXCLUDE_FROM_ALL NO
    SYSTEM YES
    OPTIONS "glaze_INSTALL ON"
)
set(CMAKE_INSTALL_INCLUDEDIR "${YADDNSC_PROJECT_INSTALL_INCLUDEDIR}")
set(CMAKE_INSTALL_DATADIR "${YADDNSC_PROJECT_INSTALL_DATADIR}")
unset(YADDNSC_PROJECT_INSTALL_INCLUDEDIR)
unset(YADDNSC_PROJECT_INSTALL_DATADIR)

# ---------------------------------------------------------------------------
# fmt / std::format  (conditional)
# ---------------------------------------------------------------------------
if (YADDNSC_USE_SYSTEM_SPDLOG)
  # System spdlog links against libfmt internally, so we must use the system
  # fmt library too.  std::format (C++23) is deliberately NOT used here because
  # mixing it with libfmt's type system (join_view, etc.) causes silent
  # incompatibilities and build failures.
  if (HAVE_STD_FORMAT)
    message(STATUS "Using system fmt (std::format is available but disabled — "
                "system spdlog requires libfmt)")
  else ()
    message(STATUS "Using system fmt library")
  endif ()
  find_package(fmt REQUIRED)
elseif (HAVE_STD_FORMAT)
  message(STATUS "Using native std::format")
  set(SPDLOG_USE_STD_FORMAT ON)
  set(YADDNSC_USE_STD_FORMAT ON)
else ()
  message(STATUS "Using external fmt library via CPM")
  CPMAddPackage("gh:fmtlib/fmt#12.2.0")
  set(SPDLOG_FMT_EXTERNAL ON)
endif ()

# ---------------------------------------------------------------------------
# spdlog – logging library
# ---------------------------------------------------------------------------
if (YADDNSC_USE_SYSTEM_SPDLOG)
  find_package(spdlog REQUIRED)
  message(STATUS "Using system spdlog (${spdlog_VERSION})")
else ()
  CPMAddPackage("gh:gabime/spdlog@1.17.0")
  set_target_properties(spdlog PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif ()

# ---------------------------------------------------------------------------
# CLI11 – command line parser
# ---------------------------------------------------------------------------
CPMAddPackage("gh:CLIUtils/CLI11@2.7.2")

# ---------------------------------------------------------------------------
# magic_enum – static reflection for enums (header-only)
# ---------------------------------------------------------------------------
CPMAddPackage("gh:Neargye/magic_enum@0.9.8")

# ---------------------------------------------------------------------------
# picohttpparser – HTTP request/response parser (C library)
# ---------------------------------------------------------------------------
CPMAddPackage("gh:h2o/picohttpparser@1.4")
if (picohttpparser_ADDED)
  add_library(picohttpparser STATIC ${picohttpparser_SOURCE_DIR}/picohttpparser.c)
  target_include_directories(picohttpparser PUBLIC ${picohttpparser_SOURCE_DIR})
endif ()

# ---------------------------------------------------------------------------
# BS::thread_pool – header-only, no CMakeLists.txt
# ---------------------------------------------------------------------------
CPMAddPackage(
        URI "gh:bshoshany/thread-pool@5.1.0"
        DOWNLOAD_ONLY YES
)
if (thread-pool_ADDED)
  add_library(BS_thread_pool INTERFACE)
  target_include_directories(BS_thread_pool INTERFACE ${thread-pool_SOURCE_DIR}/include)
endif ()

# ---------------------------------------------------------------------------
# nghttp2 – C headers only (runtime-loaded via dlopen, never linked)
# ---------------------------------------------------------------------------
set(YADDNSC_NGHTTP2_VERSION "1.68.0")
set(YADDNSC_NGHTTP2_VERSION_NUM "0x014400")
CPMAddPackage(
    NAME nghttp2
    VERSION ${YADDNSC_NGHTTP2_VERSION}
    URL https://github.com/nghttp2/nghttp2/releases/download/v${YADDNSC_NGHTTP2_VERSION}/nghttp2-${YADDNSC_NGHTTP2_VERSION}.tar.xz
    URL_HASH SHA256=5511d3128850e01b5b26ec92bf39df15381c767a63441438b25ad6235def902c
    DOWNLOAD_ONLY YES
)
if (nghttp2_ADDED)
  set(PACKAGE_VERSION "${YADDNSC_NGHTTP2_VERSION}")
  set(PACKAGE_VERSION_NUM "${YADDNSC_NGHTTP2_VERSION_NUM}")
  configure_file(
      "${nghttp2_SOURCE_DIR}/lib/includes/nghttp2/nghttp2ver.h.in"
      "${CMAKE_BINARY_DIR}/generated/nghttp2/include/nghttp2/nghttp2ver.h"
      @ONLY
  )
  unset(PACKAGE_VERSION)
  unset(PACKAGE_VERSION_NUM)

  add_library(yaddnsc_nghttp2_headers INTERFACE)
  target_include_directories(yaddnsc_nghttp2_headers SYSTEM INTERFACE
      "${nghttp2_SOURCE_DIR}/lib/includes"
      "${CMAKE_BINARY_DIR}/generated/nghttp2/include"
  )
endif ()
