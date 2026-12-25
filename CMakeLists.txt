#
# LiteBlob WebDAV plugin - Stores LiteBlob objects on a WebDAV server.
# Copyright (C) 2026 Fabrika Charvat s.r.o. All rights reserved.
# Developed by Partoska Laboratory team, <https://lab.partoska.com>
#
# MIT License
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to
# deal in the Software without restriction, including without limitation the
# rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
# sell copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
# FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
# IN THE SOFTWARE.
#
# You can contact the author(s) via email at ask <at> partoska.com.
#

cmake_minimum_required(VERSION 3.20)
project(liteblob-webdav VERSION 1.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(WITH_TESTS "Build the tests" OFF)
option(WITH_SANITIZERS "Use address and undefined behaviour sanitizers" OFF)

if(MSVC)
    set(PL_WARNINGS /W4 /WX /permissive-)
else()
    set(PL_WARNINGS -Wall -Wextra -Werror -pedantic -Wshadow -Wconversion
        -Wno-sign-conversion)
    set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g3 -D_DEBUG=1")
    set(CMAKE_CXX_FLAGS_RELEASE "-Os -g0 -DNDEBUG")
    # -Os merges constructor variants, and GCC 16 on MinGW then refers to a
    # merged std::string constructor that libstdc++ does not export.
    if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        string(APPEND CMAKE_CXX_FLAGS_RELEASE " -fno-declone-ctor-dtor")
    endif()
endif()
if(UNIX AND NOT APPLE)
    # Spool files over 2 GiB on 32-bit systems, too.
    add_compile_definitions(_FILE_OFFSET_BITS=64)
endif()
if(WITH_SANITIZERS AND NOT MSVC)
    add_compile_options(-fno-omit-frame-pointer -fsanitize=address,undefined
        -fno-sanitize-recover=all)
    add_link_options(-fsanitize=address,undefined)
endif()

# The plugin builds against the plugin interface of LiteBlob only
# (LiteBlob::plugin: headers, nothing to link) and libcurl.
find_package(LiteBlob 2 REQUIRED)
find_package(CURL 7.68 REQUIRED)
find_package(Threads REQUIRED)

# WebDAV and HTTP code shared by the plugin and the tests.
add_library(webdav_core STATIC
    src/dav.hpp
    src/dav.cpp
    src/http.hpp
    src/http.cpp)
target_include_directories(webdav_core PUBLIC src)
target_compile_options(webdav_core PRIVATE ${PL_WARNINGS})
target_compile_definitions(webdav_core PUBLIC
    LB_WEBDAV_VERSION="${PROJECT_VERSION}")
target_link_libraries(webdav_core PUBLIC CURL::libcurl Threads::Threads)
set_target_properties(webdav_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

# The plugin: libwebdav-liteblob.so / .dylib, webdav-liteblob.dll.
add_library(webdav-liteblob MODULE src/webdav.cpp)
target_compile_options(webdav-liteblob PRIVATE ${PL_WARNINGS})
target_link_libraries(webdav-liteblob PRIVATE LiteBlob::plugin webdav_core)
set_target_properties(webdav-liteblob PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME webdav-liteblob)
if(WIN32)
    set_target_properties(webdav-liteblob PROPERTIES PREFIX "")
elseif(APPLE)
    # LiteBlob looks for lib<name>-liteblob.dylib on macOS.
    set_target_properties(webdav-liteblob PROPERTIES SUFFIX ".dylib")
endif()

include(GNUInstallDirs)
# LiteBlob looks beside the executable on Windows and in lib beside bin
# elsewhere. CMake installs a MODULE as a LIBRARY even on Windows.
if(WIN32)
    install(TARGETS webdav-liteblob LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}")
else()
    install(TARGETS webdav-liteblob LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
endif()
install(FILES LICENSE.txt DESTINATION "${CMAKE_INSTALL_DOCDIR}")

# CPack makes the Debian package, which puts the plugin where the liteblob
# package looks for it. The release workflow makes the other archives.
if(UNIX AND NOT APPLE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
        set(CPACK_ARCH "arm64")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "arm")
        set(CPACK_ARCH "armhf")
    else()
        set(CPACK_ARCH "amd64")
    endif()
    set(CPACK_GENERATOR "DEB")
    set(CPACK_PACKAGE_NAME "liteblob-webdav")
    set(CPACK_PACKAGE_VENDOR "Partoska Laboratory")
    set(CPACK_PACKAGE_CONTACT "ask@partoska.com")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "WebDAV storage plugin for LiteBlob")
    set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/partoska/liteblob-webdav")
    set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
    set(CPACK_PACKAGE_FILE_NAME "liteblob-webdav_${PROJECT_VERSION}_linux_${CPACK_ARCH}")
    set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
    set(CPACK_OUTPUT_FILE_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/dist")
    set(CPACK_STRIP_FILES TRUE)
    set(CPACK_DEBIAN_PACKAGE_SECTION "net")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
    # The next major version may change the plugin interface.
    math(EXPR LB_NEXT_MAJOR "${LiteBlob_VERSION_MAJOR} + 1")
    set(CPACK_DEBIAN_PACKAGE_DEPENDS
        "liteblob (>= ${LiteBlob_VERSION}), liteblob (<< ${LB_NEXT_MAJOR})")
    include(CPack)
endif()

if(WITH_TESTS)
    enable_testing()
    add_executable(liteblob_webdav test/test_webdav.cpp)
    target_compile_options(liteblob_webdav PRIVATE ${PL_WARNINGS})
    target_compile_definitions(liteblob_webdav PRIVATE
        LB_WEBDAV_PLUGIN="$<TARGET_FILE:webdav-liteblob>")
    target_link_libraries(liteblob_webdav PRIVATE LiteBlob::liteblob webdav_core)
    add_dependencies(liteblob_webdav webdav-liteblob)
    # Without WEBDAV_TEST_URL only the offline tests run.
    add_test(NAME webdav COMMAND liteblob_webdav)
endif()
