SET(CMAKE_BUILD_TYPE "Debug")

# AddressSanitizer is not available on every target (for example illumos lacks
# the runtime). Detect support so ASan-instrumented tests still build on those
# platforms -- the instrumentation is applied where supported and skipped where
# it is not; the test itself runs either way.
include(CheckCCompilerFlag)
# The check must LINK with the flag too: -fsanitize=address pulls in the ASan
# runtime, so a compile-only probe false-negatives (undefined symbols at link)
# on platforms where ASan actually works. Adding it to the link options makes
# the probe true where the runtime is present and false where it is absent.
set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=address")
check_c_compiler_flag("-fsanitize=address" HAVE_ASAN)
unset(CMAKE_REQUIRED_LINK_OPTIONS)

# A join with a time limit, declared by <pthread.h> (glibc). Where it is not,
# test_svr_loop_nowait waits with a limit of its own.
include(CheckSymbolExists)
set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
set(CMAKE_REQUIRED_LIBRARIES Threads::Threads)
check_symbol_exists(pthread_timedjoin_np "pthread.h" HAVE_PTHREAD_TIMEDJOIN_NP)
unset(CMAKE_REQUIRED_DEFINITIONS)
unset(CMAKE_REQUIRED_LIBRARIES)

#-------------------------------------------------------------------------------
# Test programs
#-------------------------------------------------------------------------------

# Create project C/C++ configuration file
CONFIGURE_FILE( ${CMAKE_CURRENT_SOURCE_DIR}/config.h.in
                ${CMAKE_CURRENT_BINARY_DIR}/config.h )

# valgrind suppressions for the *_leakcheck targets, by absolute path: the
# file lives in the source tree only, and the targets run in the build
# directory, so a cwd-relative name is not found out of source.
set(VWS_VALGRIND_SUPPRESS ${CMAKE_CURRENT_SOURCE_DIR}/valgrind.suppress)

# TLS fixtures. test_async, test_socket_ssl and the util server open
# files/*.pem relative to their working directory, which is this binary
# directory under ctest and the *_leakcheck targets. Copy them there in an
# out-of-source build (configure_file re-copies when a source file changes);
# in an in-source build they are already in place.
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_CURRENT_BINARY_DIR)
  foreach(f cert.pem key.pem localhost-cert.pem localhost-key.pem)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/files/${f}
                   ${CMAKE_CURRENT_BINARY_DIR}/files/${f} COPYONLY)
  endforeach()
endif()

# Per-test time cap in seconds, applied to every add_test entry below (see
# the end of this file). The longest test takes about 7 s serial.
set(VWS_TEST_TIMEOUT 120 CACHE STRING "CTest per-test TIMEOUT (seconds)")

# Tests that need an outside fixture (a live server on port 8181, or the
# WF2_PORT_A/WF2_PORT_B slots) carry the label "live" and are DISABLED unless
# this option is ON, so a plain `ctest` finishes on its own. They stay listed
# ("Not Run (Disabled)"). With the fixture up: cmake -DVWS_TEST_LIVE=ON, then
# ctest -L live.
option(VWS_TEST_LIVE "Enable the ctest entries that need a live fixture" OFF)

# Common code needed for tests
SET(testlib_sources common.c)

# Static Library
add_library(static_test_lib STATIC ${testlib_sources})
set_target_properties(static_test_lib PROPERTIES
  OUTPUT_NAME ${PROJECT_NAME}_test )

add_dependencies(static_test_lib static_lib)

# A list of all targets. A target is exactly one source file which is compiled
# into one standalone test program. e.g:
#
# test_net -> test_net.c -> test_net (exe)

set(test_targets
  test_common
  test_example
  test_json
  test_rpc_server
  test_websocket )

if(BUILD_SERVER)
  list(APPEND test_targets
    test_http_request
    test_server
    test_peering
    test_http_server
    test_ws_server
    test_inetd_server
    test_msg_server
    test_address_pool_generation
    test_svr_peerclose
    test_svr_failstop
    test_svr_splitbody
    test_svr_adopt_wake
    test_svr_sigpipe )
endif()

foreach(x ${test_targets})
  add_executable(${x} ${x}.c)
  target_include_directories(${x} PRIVATE ${PREFIX}/include)
  target_link_libraries(${x} PRIVATE static_test_lib static_lib ${OS_LIBS} -lm)

  if(WIN32)
    target_link_libraries(${x} PRIVATE ws2_32)
  endif()

  add_test(NAME ${x} COMMAND ${x})

  add_custom_target(${x}_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./${x} )
  add_dependencies(${x} static_test_lib)
  add_dependencies(${x} static_lib)
endforeach(x)

# test_svr_sigpipe reads the signal state of its server process. Where
# <procfs.h> describes a thread (illumos), it reads the binary /proc files.
if(TARGET test_svr_sigpipe)
  include(CheckStructHasMember)
  check_struct_has_member(lwpstatus_t pr_lwphold "procfs.h"
    HAVE_PROCFS_LWPSTATUS LANGUAGE C)
  if(HAVE_PROCFS_LWPSTATUS)
    target_compile_definitions(test_svr_sigpipe PRIVATE HAVE_PROCFS_LWPSTATUS)
  endif()
endif()

# test_svr_http_cov: same build as the loop above, plus a countdown --wrap on
# BIO_new (accept-key allocation failure on the upgrade path).
if(BUILD_SERVER)
  add_executable(test_svr_http_cov test_svr_http_cov.c)
  target_include_directories(test_svr_http_cov PRIVATE ${PREFIX}/include)
  target_link_options(test_svr_http_cov PRIVATE -Wl,--wrap=BIO_new)
  target_link_libraries(test_svr_http_cov PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)

  if(WIN32)
    target_link_libraries(test_svr_http_cov PRIVATE ws2_32)
  endif()

  add_test(NAME test_svr_http_cov COMMAND test_svr_http_cov)

  add_custom_target(test_svr_http_cov_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_http_cov )
  add_dependencies(test_svr_http_cov static_test_lib)
  add_dependencies(test_svr_http_cov static_lib)
endif()

# The RPC client test brings its own server: mongoose with the test certificate
# of the shared SSL harness, so it builds outside the loop above.
add_executable(test_rpc_client test_rpc_client.c ssl_test_util.c
  util/mongoose.c)
target_include_directories(test_rpc_client PRIVATE ${PREFIX}/include)
target_link_libraries(test_rpc_client PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_rpc_client PRIVATE ws2_32)
endif()

add_test(NAME test_rpc_client COMMAND test_rpc_client)
add_dependencies(test_rpc_client static_test_lib static_lib)

add_custom_target(test_rpc_client_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_rpc_client )

# The async reactor test needs the shared SSL test harness (ssl_test_util.c:
# D1 localhost-cert trust + the BIO-pair / real-fd TLS control servers) and the
# mongoose ws/wss echo peer, so it builds outside the single-source loop above.
add_executable(test_async test_async.c ssl_test_util.c util/mongoose.c ../async.c)
target_include_directories(test_async PRIVATE ${PREFIX}/include)
target_link_libraries(test_async PRIVATE static_test_lib static_lib ${OS_LIBS} -lm)
# Fault injection (literal-100% coverage of async.c's error/defensive arms): the
# test binary wraps libc primitives; arms are one-shot + default pass-through.
target_link_options(test_async PRIVATE
  -Wl,--wrap=calloc -Wl,--wrap=socketpair
  -Wl,--wrap=recv -Wl,--wrap=send -Wl,--wrap=poll)
# --wrap replaces calls to the plain libc names only. _FORTIFY_SOURCE can turn
# some of them into checked variants (poll -> __poll_chk), which the wraps do
# not see. So this binary, and the copy of async.c compiled into it above
# (linked ahead of libvws.a), are built without it.
target_compile_options(test_async PRIVATE -U_FORTIFY_SOURCE)

if(WIN32)
  target_link_libraries(test_async PRIVATE ws2_32)
elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID MATCHES "Clang")
  target_compile_options(test_async PRIVATE -Wno-error=implicit-function-declaration)
endif()

add_test(NAME test_async COMMAND test_async)
add_dependencies(test_async static_test_lib static_lib)

add_custom_target(test_async_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_async )

# Sync socket.c SSL coverage — reuses the shared SSL harness (no mongoose).
add_executable(test_socket_ssl test_socket_ssl.c ssl_test_util.c)
target_include_directories(test_socket_ssl PRIVATE ${PREFIX}/include)
target_link_libraries(test_socket_ssl PRIVATE static_test_lib static_lib ${OS_LIBS} -lm)
# The TLS setup cells wrap the server-name call (SSL_ctrl), the host-name
# call and SSL_connect: pass-through unless a cell arms them (one-shot).
target_link_options(test_socket_ssl PRIVATE -Wl,--wrap=poll
  -Wl,--wrap=SSL_ctrl -Wl,--wrap=X509_VERIFY_PARAM_set1_host
  -Wl,--wrap=SSL_connect)

if(WIN32)
  target_link_libraries(test_socket_ssl PRIVATE ws2_32)
endif()

add_test(NAME test_socket_ssl COMMAND test_socket_ssl)
add_dependencies(test_socket_ssl static_test_lib static_lib)

add_custom_target(test_socket_ssl_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_socket_ssl )

# TLS client context setup with a failing minimum-version call. The context is
# made once per process, so the cell needs a process of its own. One-shot
# --wrap on SSL_CTX_ctrl, pass-through otherwise.
add_executable(test_socket_ssl_init test_socket_ssl_init.c ssl_test_util.c)
target_include_directories(test_socket_ssl_init PRIVATE ${PREFIX}/include)
target_link_libraries(test_socket_ssl_init PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)
target_link_options(test_socket_ssl_init PRIVATE -Wl,--wrap=SSL_CTX_ctrl)

if(WIN32)
  target_link_libraries(test_socket_ssl_init PRIVATE ws2_32)
endif()

add_test(NAME test_socket_ssl_init COMMAND test_socket_ssl_init)
add_dependencies(test_socket_ssl_init static_test_lib static_lib)

# Connect with a time limit (vws_socket_connect_timeout / vws_connect_timeout):
# TCP, TLS and WebSocket-upgrade limits on loopback, plus a characterisation
# cell for the old (unlimited) connect. Uses the shared SSL harness for the
# TLS listener and mongoose for an in-process ws echo server. NOT linked with
# --wrap=poll: the timed path uses poll. Self-bounded (60 s watchdog). Build
# with -DCT_OLD_ONLY for the characterisation cell alone (base tree).
add_executable(test_connect_timeout test_connect_timeout.c ssl_test_util.c
  util/mongoose.c)
target_include_directories(test_connect_timeout PRIVATE ${PREFIX}/include)
target_link_libraries(test_connect_timeout PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)
# One name is looked up in a stub, so that no name server is asked.
target_link_options(test_connect_timeout PRIVATE -Wl,--wrap=getaddrinfo)

if(WIN32)
  target_link_libraries(test_connect_timeout PRIVATE ws2_32)
elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID MATCHES "Clang")
  target_compile_options(test_connect_timeout PRIVATE
    -Wno-error=implicit-function-declaration)
endif()

add_test(NAME test_connect_timeout COMMAND test_connect_timeout)
add_dependencies(test_connect_timeout static_test_lib static_lib)

add_custom_target(test_connect_timeout_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --child-silent-after-fork=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_connect_timeout )

# PERMANENT regression gate: the SSL-SIGPIPE seam. Asserts every
# raw SSL_read/SSL_write in socket.c + async.c lives ONLY inside the shared
# ssl_read_nosigpipe / ssl_write_nosigpipe guards; FAILS THE BUILD if a future
# edit re-adds a raw SSL op that bypasses the SIGPIPE guard. Comment/string
# robust. The keeper is a build-time custom target (ALL) that the SSL test
# targets depend on, so a regression fails `make`; the same check is also an
# add_test entry, run by `ctest`.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
  add_custom_target(ssl_sigpipe_guard_check ALL
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/ssl_sigpipe_guard.py
            ${CMAKE_CURRENT_SOURCE_DIR}/..
    COMMENT "SSL-SIGPIPE gate: no raw SSL ops outside the guards")
  add_dependencies(test_socket_ssl ssl_sigpipe_guard_check)
  add_dependencies(test_async ssl_sigpipe_guard_check)
  add_test(NAME ssl_sigpipe_guard
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/ssl_sigpipe_guard.py
                   ${CMAKE_CURRENT_SOURCE_DIR}/..)
endif()

# url.c coverage (item-4 BATCH-1). test_url.c #includes url.c directly (reaches
# the static helpers + isolates coverage to url.c), so it must NOT link
# static_lib -- that would duplicate url's symbols. url.c is self-contained
# (pure libc). One-shot ld --wrap on malloc/calloc drives the allocation-failure
# arms.
add_executable(test_url test_url.c)
target_include_directories(test_url PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_options(test_url PRIVATE -Wl,--wrap=malloc -Wl,--wrap=calloc)
target_link_libraries(test_url PRIVATE ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_url PRIVATE ws2_32)
endif()

add_test(NAME test_url COMMAND test_url)

# regression guard. url_get_protocol must
# not overflow its fixed 32-byte buffer on a long scheme prefix. Built with ASan
# and url.c compiled in-tree so the buffer is an instrumented allocation; on the
# buggy source ASan aborts on the overflow write, on the fixed source it exits 0.
add_executable(test_url_overflow test_url_overflow.c ../url.c)
target_include_directories(test_url_overflow PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
if(HAVE_ASAN)
  target_compile_options(test_url_overflow PRIVATE -fsanitize=address)
  target_link_options(test_url_overflow PRIVATE -fsanitize=address)
endif()

add_test(NAME test_url_overflow COMMAND test_url_overflow)

add_custom_target(test_url_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_url )

# http_message.c coverage (item-4 BATCH-1, module 2). test_http_message.c
# #includes http_message.c (reaches the static callbacks + process_header/lcase
# + isolates coverage to http_message.c); the #included symbols shadow
# static_lib's http_message.o (never pulled), so no duplicate definition and
# libvws stays non-instrumented. One-shot --wrap=llhttp_execute forces the
# abnormal-pause arm (a real WS upgrade does not reliably produce it).
add_executable(test_http_message test_http_message.c)
target_include_directories(test_http_message PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_options(test_http_message PRIVATE -Wl,--wrap=llhttp_execute)
target_link_libraries(test_http_message PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_http_message PRIVATE ws2_32)
endif()

add_test(NAME test_http_message COMMAND test_http_message)

add_custom_target(test_http_message_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_http_message )
add_dependencies(test_http_message static_test_lib static_lib)

# message.c coverage (item-4 BATCH-1, module 3). test_message.c #includes
# message.c (reaches the static mpack parsers + isolates coverage); the
# #included symbols shadow static_lib's message.o (never pulled). One-shot
# --wrap drives the writer/reader-destroy + frame-send + msg-recv arms.
add_executable(test_message test_message.c)
target_include_directories(test_message PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_options(test_message PRIVATE
  -Wl,--wrap=mpack_writer_destroy -Wl,--wrap=mpack_reader_destroy
  -Wl,--wrap=mpack_expect_array
  -Wl,--wrap=vws_frame_send_binary -Wl,--wrap=vws_msg_recv)
target_link_libraries(test_message PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_message PRIVATE ws2_32)
endif()

add_test(NAME test_message COMMAND test_message)

# regression guard. vrtql_msg_deserialize
# must reject a JSON message with a non-string routing/header value instead of
# crashing on strlen(NULL) in vws_kvs_set_cstring.
add_executable(test_msg_json_nonstr test_msg_json_nonstr.c)
target_include_directories(test_msg_json_nonstr PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_libraries(test_msg_json_nonstr PRIVATE static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_msg_json_nonstr PRIVATE ws2_32)
endif()

add_test(NAME test_msg_json_nonstr COMMAND test_msg_json_nonstr)

# an empty-content JSON message must round-trip: serialize always emits the
# third (content) element so the root is an array of size 3 in every case.
add_executable(test_msg_json_empty test_msg_json_empty.c)
target_include_directories(test_msg_json_empty PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_libraries(test_msg_json_empty PRIVATE static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_msg_json_empty PRIVATE ws2_32)
endif()

add_test(NAME test_msg_json_empty COMMAND test_msg_json_empty)

# MessagePack content of either tag type (bin, str) must deserialize with the
# mpack asserts live: msg_parse_content takes the length with the accessor for
# the tag's own type. This target compiles message.c and the mpack sources
# itself with MPACK_DEBUG=1 on this target only, so static_lib's message.o and
# mpack objects are never pulled. Read and write tracking stay off: this
# test is about the length accessor only.
add_executable(test_msg_mpack_assert test_msg_mpack_assert.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../message.c ${mpack_files})
target_compile_definitions(test_msg_mpack_assert PRIVATE
  MPACK_DEBUG=1 MPACK_READ_TRACKING=0 MPACK_WRITE_TRACKING=0)
target_include_directories(test_msg_mpack_assert PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_libraries(test_msg_mpack_assert PRIVATE static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_msg_mpack_assert PRIVATE ws2_32)
endif()

add_test(NAME test_msg_mpack_assert COMMAND test_msg_mpack_assert)

# Empty payloads must be copied without a NULL memcpy argument: an empty
# unmasked frame through vws_serialize, an empty MessagePack content through
# vrtql_msg_serialize, a zero-length vws_buffer_append onto a new buffer, and
# an empty JSON content through vrtql_msg_deserialize. This target compiles
# websocket.c, message.c, vws.c and the mpack sources itself, with UBSan on
# this target only where the compiler and runtime support it (the probe links,
# as for ASan above). static_lib's websocket.o, message.o, vws.o and mpack
# objects are never pulled. Without UBSan the test still checks the results.
set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=undefined")
check_c_compiler_flag("-fsanitize=undefined" HAVE_UBSAN)
unset(CMAKE_REQUIRED_LINK_OPTIONS)

add_executable(test_null_copy test_null_copy.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../websocket.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../message.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../vws.c ${mpack_files})
target_include_directories(test_null_copy PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
if(HAVE_UBSAN)
  target_compile_options(test_null_copy PRIVATE
    -fsanitize=undefined -fno-sanitize-recover=undefined)
  target_link_options(test_null_copy PRIVATE -fsanitize=undefined)
endif()
target_link_libraries(test_null_copy PRIVATE static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_null_copy PRIVATE ws2_32)
endif()

add_test(NAME test_null_copy COMMAND test_null_copy)

# the flag helpers must be atomic under concurrent set/clear (reactor vs
# worker-pool flag words); the deterministic race gate is an external TSan
# build of the same drive.
add_executable(test_flags_atomic test_flags_atomic.c)
target_include_directories(test_flags_atomic PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_libraries(test_flags_atomic PRIVATE static_lib ${OS_LIBS} -lm -lpthread)

if(WIN32)
  target_link_libraries(test_flags_atomic PRIVATE ws2_32)
endif()

add_test(NAME test_flags_atomic COMMAND test_flags_atomic)

add_custom_target(test_message_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_message )
add_dependencies(test_message static_test_lib static_lib)

# websocket.c NON-SSL coverage (item-4 BATCH-1, module 4). test_ws_frame.c
# #includes websocket.c (statics + isolated coverage); the #included symbols
# shadow static_lib's websocket.o (never pulled). One-shot --wrap on RAND_bytes
# (masking + key gen) and vws_socket_write (the process_frame + send responses).
# Countdown --wrap on BIO_new / BIO_new_mem_buf (base64 allocation failure).
# test_svr_http_cov also wraps BIO_new (its own block above).
# Covers the non-transport surface (framing / dispatch / msg assembly /
# generators / key helpers); the SSL/socket transport is out of scope.
add_executable(test_ws_frame test_ws_frame.c)
target_include_directories(test_ws_frame PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_options(test_ws_frame PRIVATE
  -Wl,--wrap=RAND_bytes -Wl,--wrap=vws_socket_write
  -Wl,--wrap=BIO_new -Wl,--wrap=BIO_new_mem_buf)
target_link_libraries(test_ws_frame PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_ws_frame PRIVATE ws2_32)
endif()

add_test(NAME test_ws_frame COMMAND test_ws_frame)

add_custom_target(test_ws_frame_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_ws_frame )
add_dependencies(test_ws_frame static_test_lib static_lib)

# rpc.c coverage (item-4 BATCH-1, module 5). test_rpc_cov.c #includes rpc.c
# (statics + isolated coverage); the #included symbols shadow static_lib's
# rpc.o. The network is removed by --wrap on the message layer (vrtql_msg_send/
# recv + vws_reconnect) so exec/invoke/dispatch run deterministically.
add_executable(test_rpc_cov test_rpc_cov.c)
target_include_directories(test_rpc_cov PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_options(test_rpc_cov PRIVATE
  -Wl,--wrap=RAND_bytes -Wl,--wrap=vrtql_msg_send
  -Wl,--wrap=vrtql_msg_recv -Wl,--wrap=vws_reconnect)
target_link_libraries(test_rpc_cov PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_rpc_cov PRIVATE ws2_32)
endif()

add_test(NAME test_rpc_cov COMMAND test_rpc_cov)

# regression guard. vrtql_rpc_exec must
# not crash on a reply carrying no tag routing entry; the recv wrap returns one
# tagless reply then times out so the fixed retry loop drains and returns NULL.
add_executable(test_rpc_notag test_rpc_notag.c)
target_include_directories(test_rpc_notag PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_options(test_rpc_notag PRIVATE
  -Wl,--wrap=vrtql_msg_send -Wl,--wrap=vrtql_msg_recv)
target_link_libraries(test_rpc_notag PRIVATE static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_rpc_notag PRIVATE ws2_32)
endif()

add_test(NAME test_rpc_notag COMMAND test_rpc_notag)

# Regression guard: vrtql_rpc_invoke must not treat the peer "m" reply header as
# a printf format string (drives a hostile "%s..." header through the real path).
add_executable(test_rpc_fmt test_rpc_fmt.c)
target_include_directories(test_rpc_fmt PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_options(test_rpc_fmt PRIVATE
  -Wl,--wrap=vrtql_msg_send -Wl,--wrap=vrtql_msg_recv)
target_link_libraries(test_rpc_fmt PRIVATE static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_rpc_fmt PRIVATE ws2_32)
endif()

add_test(NAME test_rpc_fmt COMMAND test_rpc_fmt)

# Regression guard: vws_kvs_set must replace an existing key in place rather than
# append a duplicate (the map is single-valued: get/remove use bsearch).
add_executable(test_kvs_dupset test_kvs_dupset.c)
target_include_directories(test_kvs_dupset PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_libraries(test_kvs_dupset PRIVATE static_lib ${OS_LIBS} -lm)

if(WIN32)
  target_link_libraries(test_kvs_dupset PRIVATE ws2_32)
endif()

add_test(NAME test_kvs_dupset COMMAND test_kvs_dupset)

add_custom_target(test_rpc_cov_leakcheck
  COMMAND valgrind --leak-check=full --show-reachable=yes
          --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_rpc_cov )
add_dependencies(test_rpc_cov static_test_lib static_lib)

# server.c coverage (item-4 module 6) -- needs libuv (BUILD_SERVER).
if(BUILD_SERVER)
  # SP1: reactor lifecycle / accept-read-close / worker-pool+queue. #includes
  # server.c (statics + isolated coverage); the #included symbols shadow
  # static_lib's server.o. --wrap=calloc for the alloc-fail arms. SELF-BOUNDING
  # harness (bounded live-server + watchdog + stop/join each cell).
  add_executable(test_svr_sp1 test_svr_sp1.c)
  target_include_directories(test_svr_sp1 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_options(test_svr_sp1 PRIVATE -Wl,--wrap=calloc)
  target_link_libraries(test_svr_sp1 PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_sp1 COMMAND test_svr_sp1)
  add_custom_target(test_svr_sp1_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_sp1 )
  add_dependencies(test_svr_sp1 static_test_lib static_lib)

  # SP2: peering (mock-peer lifecycle). #include-server.c isolation; WS server.
  add_executable(test_svr_sp2 test_svr_sp2.c)
  target_include_directories(test_svr_sp2 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_sp2 PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_sp2 COMMAND test_svr_sp2)
  add_dependencies(test_svr_sp2 static_test_lib static_lib)

  # Monotonic-clock liveness deadlines (NTP-step robustness). #include-server.c
  # isolation; the clock seam vws_now_ms_fn drives the RED jump deterministically.
  add_executable(test_svr_heartbeat_monotonic test_svr_heartbeat_monotonic.c)
  target_include_directories(test_svr_heartbeat_monotonic PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_heartbeat_monotonic PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_heartbeat_monotonic COMMAND test_svr_heartbeat_monotonic)
  add_dependencies(test_svr_heartbeat_monotonic static_test_lib static_lib)

  # The result of a peer dial stored by a worker is kept by the sweep. A
  # one-shot --wrap on uv_mutex_unlock (pass-through unless a cell arms it)
  # holds the loop thread once after it queues the dial request.
  add_executable(test_svr_peer_dial_order test_svr_peer_dial_order.c)
  target_include_directories(test_svr_peer_dial_order PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_peer_dial_order PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  target_link_options(test_svr_peer_dial_order PRIVATE
    -Wl,--wrap=uv_mutex_unlock)
  add_test(NAME test_svr_peer_dial_order COMMAND test_svr_peer_dial_order)
  add_dependencies(test_svr_peer_dial_order static_test_lib static_lib)

  # SP3: inetd mode (adopted fd over a loopback pair, auto-stop).
  add_executable(test_svr_sp3 test_svr_sp3.c)
  target_include_directories(test_svr_sp3 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_sp3 PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_sp3 COMMAND test_svr_sp3)
  add_dependencies(test_svr_sp3 static_test_lib static_lib)

  # SP4: race-arms (run under VWS_TSAN=ON for the TSan gate; K>=15 stress).
  add_executable(test_svr_sp4 test_svr_sp4.c)
  target_include_directories(test_svr_sp4 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_sp4 PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_sp4 COMMAND test_svr_sp4)
  add_dependencies(test_svr_sp4 static_test_lib static_lib)

  # SP5: deferred error/leak arms (the SP4-leftover --wrap coverage). One-shot
  # ld --wrap on the libuv primitives drives svr_on_connect's accept failure
  # paths + the inetd-adoption failure arm; default pass-through so the live
  # server still starts/serves. Self-bounding harness (watchdog + stop/join).
  add_executable(test_svr_sp5 test_svr_sp5.c)
  target_include_directories(test_svr_sp5 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_options(test_svr_sp5 PRIVATE
    -Wl,--wrap=uv_tcp_init -Wl,--wrap=uv_read_start)
  target_link_libraries(test_svr_sp5 PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_sp5 COMMAND test_svr_sp5)
  # Leak-surfacing target: SP5 cells DRIVE unmodified server.c error paths that
  # leak on the SUBJECT side (accept c/cinfo + the queue shutdown-drain payload)
  # -- this target is the candidate EVIDENCE, not a zero-leak gate.
  add_custom_target(test_svr_sp5_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_sp5 )
  add_dependencies(test_svr_sp5 static_test_lib static_lib)

  # SP6: teardown-safety regression (FIX-NOW #1 double uv_close + #3 accept-fail
  # fall-through, ticket 7247dcc924). #include-server.c isolation; one-shot ld
  # --wrap=uv_accept drives svr_on_connect's accept-failure arm. Self-bounding
  # harness (own-loop unit for #1 + bounded live server, watchdog, stop/join).
  add_executable(test_svr_sp6 test_svr_sp6.c)
  target_include_directories(test_svr_sp6 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_options(test_svr_sp6 PRIVATE -Wl,--wrap=uv_accept)
  target_link_libraries(test_svr_sp6 PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_sp6 COMMAND test_svr_sp6)
  add_custom_target(test_svr_sp6_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_sp6 )
  add_dependencies(test_svr_sp6 static_test_lib static_lib)

  # shutdown must drain the requests queue before destroy. RED
  # #includes server.c (statics shadow static_lib's server.o); queues one
  # request resident at shutdown and drives svr_shutdown. Functional cell is
  # the ctest gate; the leak is surfaced by the _leakcheck evidence target
  # (valgrind reports 264 bytes leaked against the pre-fix source).
  add_executable(test_svr_reqleak test_svr_reqleak.c)
  target_include_directories(test_svr_reqleak PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_reqleak PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_reqleak COMMAND test_svr_reqleak)
  add_custom_target(test_svr_reqleak_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_reqleak )
  add_dependencies(test_svr_reqleak static_test_lib static_lib)

  # A request block that never reaches a worker (server stop) must release the
  # message object it carries: vws_msg* and vws_http_msg* payloads, through
  # both stop-time release sites (svr_shutdown drain, queue_push on a queue
  # that is no longer running). #includes server.c; no sockets, no threads.
  # Running the program plainly checks the functional asserts only. The lost
  # memory is visible to valgrind alone, so the gate is the memcheck run:
  #
  #   make test_svr_stoprelease_memcheck
  #
  # runs the program under valgrind with an error exit code and FAILS (make
  # stops with an error) on any lost block. Before the fix: 14 loss records;
  # the two control cells lose nothing either way. The *_leakcheck targets
  # elsewhere in this file print a report and cannot fail; this one can.
  # The same command is registered with add_test, so `ctest` runs it too.
  # Without valgrind there is no memcheck target and the add_test entry is
  # DISABLED ("Not Run"), never a pass; configure prints a warning.
  add_executable(test_svr_stoprelease test_svr_stoprelease.c)
  target_include_directories(test_svr_stoprelease PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_stoprelease PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_stoprelease COMMAND test_svr_stoprelease)
  add_dependencies(test_svr_stoprelease static_test_lib static_lib)

  find_program(VWS_VALGRIND valgrind)
  if(VWS_VALGRIND)
    add_custom_target(test_svr_stoprelease_memcheck
      COMMAND ${VWS_VALGRIND} --quiet --leak-check=full --error-exitcode=9
              $<TARGET_FILE:test_svr_stoprelease>
      COMMENT "memcheck gate: stop-time release of queued message blocks")
    add_dependencies(test_svr_stoprelease_memcheck test_svr_stoprelease)
    add_test(NAME test_svr_stoprelease_memcheck
      COMMAND ${VWS_VALGRIND} --quiet --leak-check=full --error-exitcode=9
              $<TARGET_FILE:test_svr_stoprelease>)
  else()
    message(WARNING
      "valgrind not found: test_svr_stoprelease_memcheck is DISABLED. "
      "The stop-time release of queued message blocks is NOT checked.")
    add_test(NAME test_svr_stoprelease_memcheck COMMAND test_svr_stoprelease)
    set_tests_properties(test_svr_stoprelease_memcheck PROPERTIES DISABLED TRUE)
  endif()

  # The same release, end to end on loopback (127.0.0.1:8238): a real server
  # with one worker held by the application, two further client messages seen
  # resident in the requests queue, then vws_tcp_svr_stop(). Links the library
  # as built. Gate: make test_svr_stoprelease_e2e_memcheck (fails on any lost
  # block; before the fix: 2 loss records, one per resident message).
  add_executable(test_svr_stoprelease_e2e test_svr_stoprelease_e2e.c)
  target_include_directories(test_svr_stoprelease_e2e PRIVATE
    ${PREFIX}/include)
  target_link_libraries(test_svr_stoprelease_e2e PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_stoprelease_e2e COMMAND test_svr_stoprelease_e2e)
  add_dependencies(test_svr_stoprelease_e2e static_test_lib static_lib)

  if(VWS_VALGRIND)
    add_custom_target(test_svr_stoprelease_e2e_memcheck
      COMMAND ${VWS_VALGRIND} --quiet --leak-check=full --error-exitcode=9
              $<TARGET_FILE:test_svr_stoprelease_e2e>
      COMMENT "memcheck gate: stop with messages queued, end to end")
    add_dependencies(test_svr_stoprelease_e2e_memcheck test_svr_stoprelease_e2e)
    add_test(NAME test_svr_stoprelease_e2e_memcheck
      COMMAND ${VWS_VALGRIND} --quiet --leak-check=full --error-exitcode=9
              $<TARGET_FILE:test_svr_stoprelease_e2e>)
  else()
    add_test(NAME test_svr_stoprelease_e2e_memcheck
      COMMAND test_svr_stoprelease_e2e)
    set_tests_properties(test_svr_stoprelease_e2e_memcheck
      PROPERTIES DISABLED TRUE)
  endif()

  # vws_tcp_svr_stop() with a worker probing a peer that does not
  # answer: the listener's accept queue is full, so the probe connect
  # stays unanswered. Loopback only. The program ends itself after 30 s.
  add_executable(test_svr_stop_dial test_svr_stop_dial.c)
  target_include_directories(test_svr_stop_dial PRIVATE
    ${PREFIX}/include)
  target_link_libraries(test_svr_stop_dial PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_stop_dial COMMAND test_svr_stop_dial)
  set_tests_properties(test_svr_stop_dial PROPERTIES TIMEOUT 90)
  add_dependencies(test_svr_stop_dial static_test_lib static_lib)

  # The free functions on a server that vws_tcp_svr_stop() stopped
  # waiting for (state VS_HALTING), and stop on a server that was never
  # run. Both cells wait out the 15 s stop budget. Loopback only.
  add_executable(test_svr_free_halting test_svr_free_halting.c)
  target_include_directories(test_svr_free_halting PRIVATE
    ${PREFIX}/include)
  target_link_libraries(test_svr_free_halting PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_free_halting COMMAND test_svr_free_halting)
  set_tests_properties(test_svr_free_halting PROPERTIES TIMEOUT 120)
  add_dependencies(test_svr_free_halting static_test_lib static_lib)

  add_custom_target(test_svr_free_halting_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --error-exitcode=9
            --suppressions=${VWS_VALGRIND_SUPPRESS}
            ./test_svr_free_halting )
  add_dependencies(test_svr_free_halting_leakcheck test_svr_free_halting)

  # vws_tcp_svr_stop() called before vws_tcp_svr_run() reaches VS_RUNNING:
  # a stop still waiting, a stop that has given up (waits out the 15 s stop
  # budget), a stop still waiting with a failed bind, and the normal order
  # as control. Three give-up cells (give_up_before_loop,
  # give_up_before_worker_test, give_up_before_shutdown): a waiting stop gives
  # up while run is held at one point, and the server must still end; each
  # waits out the 15 s stop budget. Loopback only.
  add_executable(test_svr_stop_before_run test_svr_stop_before_run.c)
  target_include_directories(test_svr_stop_before_run PRIVATE
    ${PREFIX}/include)
  target_link_libraries(test_svr_stop_before_run PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_stop_before_run COMMAND test_svr_stop_before_run)
  set_tests_properties(test_svr_stop_before_run PROPERTIES TIMEOUT 180)
  add_dependencies(test_svr_stop_before_run static_test_lib static_lib)

  add_custom_target(test_svr_stop_before_run_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --error-exitcode=9
            --suppressions=${VWS_VALGRIND_SUPPRESS}
            ./test_svr_stop_before_run )
  add_dependencies(test_svr_stop_before_run_leakcheck test_svr_stop_before_run)

  # borrowed-peer DOUBLE-FREE at the shutdown drain. #includes server.c
  # (statics shadow static_lib's server.o); queues a residual PEER_CONNECT
  # block borrowing the kvs peer and drives svr_shutdown (frees the peer) then
  # tcp_svr_dtor (double-frees it). ASan is the primary, self-observing gate:
  # unpatched the cell ABORTS with heap-use-after-free (peer->host read) at
  # server.c:2210; patched it passes. Deterministic (no reactor, no race).
  add_executable(test_svr_peeruaf test_svr_peeruaf.c)
  target_include_directories(test_svr_peeruaf PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  if(HAVE_ASAN)
    target_compile_options(test_svr_peeruaf PRIVATE -fsanitize=address)
    target_link_options(test_svr_peeruaf PRIVATE -fsanitize=address)
  endif()
  target_link_libraries(test_svr_peeruaf PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_peeruaf COMMAND test_svr_peeruaf)
  add_dependencies(test_svr_peeruaf static_test_lib static_lib)

  # Non-ASan twin for the valgrind cross-check (ASan and valgrind cannot share
  # a binary). Same source; valgrind is the observer via the _leakcheck target
  # (unpatched: Invalid read @server.c:2210 + Invalid free @server.c:2213;
  # patched: 0 errors, 0 leaks — the block struct is still reclaimed).
  add_executable(test_svr_peeruaf_vg test_svr_peeruaf.c)
  target_include_directories(test_svr_peeruaf_vg PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_peeruaf_vg PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_custom_target(test_svr_peeruaf_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes --error-exitcode=99
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_peeruaf_vg )
  add_dependencies(test_svr_peeruaf_vg static_test_lib static_lib)

  # adoption error arms must uv_close, not bare-free, a registered
  # handle. RED #includes server.c; one-shot --wrap=uv_tcp_open forces the
  # inetd adopt to fail after uv_tcp_init, then the real dtor uv_walk trips the
  # UAF on the freed handle. Functional cell is the ctest gate; the UAF is
  # surfaced by the _leakcheck evidence target (valgrind reports an invalid
  # read/write in uv_walk against pre-fix -- the fault is inside libuv, so
  # valgrind, not ASan, is the observer).
  add_executable(test_svr_uafopen test_svr_uafopen.c)
  target_include_directories(test_svr_uafopen PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_options(test_svr_uafopen PRIVATE -Wl,--wrap=uv_tcp_open)
  target_link_libraries(test_svr_uafopen PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_uafopen COMMAND test_svr_uafopen)
  add_custom_target(test_svr_uafopen_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_uafopen )
  add_dependencies(test_svr_uafopen static_test_lib static_lib)

  # the bind/listen fail arm must uv_close the registered listen
  # handle (freeing handle + its ci via svr_on_close_discard) not leak both.
  # RED #includes server.c; drives the bind-fail arm (held port) then the real
  # dtor teardown so only genuine orphans remain. Functional cell is the ctest
  # gate; the leak is surfaced by the _leakcheck evidence target (LSan/valgrind
  # reports 424 bytes -- 248 handle + 176 ci -- against the pre-fix source).
  add_executable(test_svr_cileak test_svr_cileak.c)
  target_include_directories(test_svr_cileak PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_cileak PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_cileak COMMAND test_svr_cileak)
  add_custom_target(test_svr_cileak_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_cileak )
  add_dependencies(test_svr_cileak static_test_lib static_lib)

  # bind/listen failure must expose VS_FAILED, not leave the ctor
  # VS_HALTED (indistinguishable from not-started -> caller spins forever).
  # RED #includes server.c; holds a port then runs a second server on it so
  # the bind fails synchronously, and asserts the post-fail state is VS_FAILED.
  # A plain functional gate -- RED on the pre-fix source, GREEN after.
  add_executable(test_svr_bindfail test_svr_bindfail.c)
  target_include_directories(test_svr_bindfail PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_bindfail PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_bindfail COMMAND test_svr_bindfail)
  add_dependencies(test_svr_bindfail static_test_lib static_lib)

  add_custom_target(test_svr_bindfail_leakcheck
    COMMAND valgrind --quiet --leak-check=full
            --errors-for-leak-kinds=definite --error-exitcode=9
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_bindfail )
  add_dependencies(test_svr_bindfail_leakcheck test_svr_bindfail)

  # Message-reassembly cap: a peer must not grow the per-connection reassembly
  # queue without bound (fin-less continuation flood). RED #includes server.c;
  # floods ws_svr_process_frame past the aggregate cap and requires a 1009 close
  # + bounded queue, plus an under-cap control that still assembles + delivers.
  add_executable(test_svr_msgflood test_svr_msgflood.c)
  target_include_directories(test_svr_msgflood PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_msgflood PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  target_link_options(test_svr_msgflood PRIVATE -Wl,--wrap=RAND_bytes)
  add_test(NAME test_svr_msgflood COMMAND test_svr_msgflood)
  add_dependencies(test_svr_msgflood static_test_lib static_lib)

  # Frame-count bound on one fragmented message: a flood of zero-length
  # non-final frames gets a 1009 close at frame VWS_MAX_MESSAGE_FRAMES on both
  # the server path (#includes server.c) and the client path (libvws
  # process_frame), plus controls that still deliver.
  add_executable(test_ws_msgframes test_ws_msgframes.c)
  target_include_directories(test_ws_msgframes PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_ws_msgframes PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_ws_msgframes COMMAND test_ws_msgframes)
  add_dependencies(test_ws_msgframes static_test_lib static_lib)

  # SV1 regression pin: the server-side frame handler (ws_svr_process_frame) must
  # bump last_active on any inbound frame and clear ping_outstanding on a PONG,
  # else the uv_thread heartbeat sweep closes HEALTHY peer links ~every 30s on the
  # defaults. RED #includes server.c; drives a PONG through ws_svr_process_frame
  # and asserts the field updates + that the sweep's close predicate (server.c
  # :1338-1340) then evaluates false, with a non-vacuous control.
  add_executable(test_svr_heartbeat_pong test_svr_heartbeat_pong.c)
  target_include_directories(test_svr_heartbeat_pong PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_heartbeat_pong PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_heartbeat_pong COMMAND test_svr_heartbeat_pong)
  add_dependencies(test_svr_heartbeat_pong static_test_lib static_lib)

  # Header field/value pairing across empty values and split callbacks: an
  # empty-valued header must not clobber the next header, and split field names
  # / values must still pair correctly.
  add_executable(test_http_hdrpair test_http_hdrpair.c)
  target_include_directories(test_http_hdrpair PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_http_hdrpair PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_http_hdrpair COMMAND test_http_hdrpair)
  add_dependencies(test_http_hdrpair static_test_lib static_lib)

  # Total HTTP request-size cap (url + headers + body): oversized request line
  # -> 414, oversized headers or body -> 431, close before the handshake; a
  # normal under-cap request still upgrades. RED #includes server.c.
  add_executable(test_http_reqcap test_http_reqcap.c)
  target_include_directories(test_http_reqcap PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_http_reqcap PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_http_reqcap COMMAND test_http_reqcap)
  add_dependencies(test_http_reqcap static_test_lib static_lib)

  # The loop thread never waits on a queue (aec5f2bce9: close from the HTTP
  # read path; aacc293ad2: requests to the workers, vws_svr_send_irq), and a
  # stop lets go a worker waiting on a full responses queue (e4420d3e9e). A
  # real server, real connections, jobs run on the loop thread. #includes
  # server.c.
  add_executable(test_svr_loop_nowait test_svr_loop_nowait.c)
  target_include_directories(test_svr_loop_nowait PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_loop_nowait PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  if(HAVE_PTHREAD_TIMEDJOIN_NP)
    target_compile_definitions(test_svr_loop_nowait PRIVATE
      HAVE_PTHREAD_TIMEDJOIN_NP)
  endif()
  add_test(NAME test_svr_loop_nowait COMMAND test_svr_loop_nowait)
  add_dependencies(test_svr_loop_nowait static_test_lib static_lib)

  # fd-adoption seam: vws_tcp_svr_run_adopt (no-listen mode) +
  # vws_tcp_svr_adopt (any-thread fd hand-off) + the FD_ADOPT drain arms.
  # #includes server.c (statics + isolated coverage); white-box cells drive
  # svr_shutdown / queue_push drains directly and assert the carried fd is
  # CLOSED (EBADF), not merely freed. Self-bounding (watchdog + stop/join).
  add_executable(test_svr_adopt test_svr_adopt.c)
  target_include_directories(test_svr_adopt PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_adopt PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm -lpthread)
  add_test(NAME test_svr_adopt COMMAND test_svr_adopt)
  # Evidence target: 0 definite/indirect + FILE DESCRIPTORS 0/1/2-only proves
  # every adopted/drained fd is closed. (The detached watchdog's TLS shows as
  # "possibly lost" like every watchdog cell in this suite -- not gated.)
  add_custom_target(test_svr_adopt_leakcheck
    COMMAND valgrind --leak-check=full --show-reachable=yes --track-fds=yes
            --suppressions=${VWS_VALGRIND_SUPPRESS} ./test_svr_adopt )
  add_dependencies(test_svr_adopt static_test_lib static_lib)

  # Pipelined second HTTP request buffered in the SAME read event must be
  # served in that event (re-parse loop composes with the done-gate: a
  # partial tail still falls to the drain arm). #includes server.c.
  add_executable(test_svr_pipeline test_svr_pipeline.c)
  target_include_directories(test_svr_pipeline PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_pipeline PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm)
  add_test(NAME test_svr_pipeline COMMAND test_svr_pipeline)
  add_dependencies(test_svr_pipeline static_test_lib static_lib)

  # Connection clocks + connection limit: real ws
  # servers on loopback, raw TCP clients, alarm(240) self-bound. #includes
  # server.c (helpers + cnx state). Built with -DVWS_P1_ON_A on commit A only
  # (leaves out T11/C5, which call commit-B helpers).
  add_executable(test_svr_limits test_svr_limits.c)
  target_include_directories(test_svr_limits PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_limits PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm -lpthread)
  add_test(NAME test_svr_limits COMMAND test_svr_limits)
  add_dependencies(test_svr_limits static_test_lib static_lib)

  # The count of writes a server connection has with libuv (writes_pending):
  # back to 0 when every write completed; no write entry left when the peer
  # drops the connection or the server closes it with writes queued. Names
  # vws_svr_cnx.writes_pending, so it is kept out of test_svr_limits.
  add_executable(test_svr_writecharge test_svr_writecharge.c)
  target_include_directories(test_svr_writecharge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
  target_link_libraries(test_svr_writecharge PRIVATE
    static_test_lib static_lib ${OS_LIBS} -lm -lpthread)
  add_test(NAME test_svr_writecharge COMMAND test_svr_writecharge)
  add_dependencies(test_svr_writecharge static_test_lib static_lib)
endif()

# client/server test programs
set(test_utils client server)

foreach(x ${test_utils})
  add_executable(${x} ${x}.c util/mongoose.c)
  target_link_libraries(${x} PRIVATE ${OS_LIBS})

  if(WIN32)
    target_link_libraries(${x} PRIVATE ws2_32)
  elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_options(${x} PRIVATE -Wno-error=implicit-function-declaration)
  endif()

  add_test(NAME ${x} COMMAND ${x})
endforeach(x)

# client and server are hand-run mongoose utilities, not self-checking tests:
# server is an echo server on ws://localhost:8181 that runs until stopped;
# client talks to it.
# Listed under the label "util", always DISABLED; run them by hand from this
# binary directory (./server &, then ./client).
set_tests_properties(client server PROPERTIES LABELS util DISABLED TRUE)

# Live-fixture tests (see VWS_TEST_LIVE above): test_example and
# test_websocket need a server on ws://localhost:8181; test_svr_peerclose
# needs WF2_PORT_A and WF2_PORT_B set.
set(live_tests test_example test_websocket)
if(BUILD_SERVER)
  list(APPEND live_tests test_svr_peerclose)
endif()
set_tests_properties(${live_tests} PROPERTIES LABELS live)
if(NOT VWS_TEST_LIVE)
  set_tests_properties(${live_tests} PROPERTIES DISABLED TRUE)
endif()

# Every test in this directory gets the per-test cap.
get_property(all_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${all_tests} PROPERTIES TIMEOUT ${VWS_TEST_TIMEOUT})
