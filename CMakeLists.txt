cmake_minimum_required(VERSION 3.15)
mark_as_advanced(CMAKE_BACKWARDS_COMPATIBILITY)
set(CMAKE_ALLOW_LOOSE_LOOP_CONSTRUCTS TRUE)

project(vws)

include(config/platform.cmake)

#-------------------------------------------------------------------------------
# Project / Files
#-------------------------------------------------------------------------------

set(PROJECT_NAME vws)

# Version
set(VERSION_MAJ      2)
set(VERSION_MIN      0)
set(VERSION_CL       0)
set(VERSION_PL       0)
set(VERSION_BN       0)
set(VERSION ${VERSION_MAJ}.${VERSION_MIN}.${VERSION_PL})

string(TIMESTAMP RELEASE_DATE)
message(STATUS "RELEASE_DATE: ${RELEASE_DATE}")
message(STATUS "VERSION:      ${VERSION}")

configure_file( ${CMAKE_CURRENT_SOURCE_DIR}/src/common.h.in
                ${CMAKE_CURRENT_BINARY_DIR}/src/common.h )

configure_file( ${CMAKE_CURRENT_SOURCE_DIR}/doc/xml/doc.mod.in
                ${CMAKE_CURRENT_BINARY_DIR}/doc/xml/doc.mod )

configure_file( ${CMAKE_CURRENT_SOURCE_DIR}/src/ruby/config/version.rb.in
                ${CMAKE_CURRENT_BINARY_DIR}/src/ruby/lib/vrtql/ws/version.rb )

configure_file( ${CMAKE_CURRENT_SOURCE_DIR}/src/ruby/config/vrtql-ws.gemspec.in
                ${CMAKE_CURRENT_SOURCE_DIR}/src/ruby/config/vrtql-ws.gemspec )

configure_file( ${CMAKE_CURRENT_SOURCE_DIR}/src/ruby/scripts/common.sh.in
                ${CMAKE_CURRENT_SOURCE_DIR}/src/ruby/scripts/common.sh )

# Debug is the default; a build type given on the command line
# (-DCMAKE_BUILD_TYPE=Release) is kept.
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

# Register the add_test entries under src/test with CTest, so `ctest` in the
# build directory runs the suite (in-source and out-of-source builds alike).
enable_testing()

add_subdirectory(src)
