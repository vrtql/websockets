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

# TLS fixtures. test_async, test_socket_ssl and others open
# files/*.pem relative to their working directory, which is this binary
# directory under ctest and the *_leakcheck targets. Copy them there in an
# out-of-source build (configure_file re-copies when a source file changes);
# in an in-source build they are already in place.
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_CURRENT_BINARY_DIR)
  foreach(f localhost-cert.pem localhost-key.pem)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/files/${f}
                   ${CMAKE_CURRENT_BINARY_DIR}/files/${f} COPYONLY)
  endforeach()
endif()

# Per-test time cap in seconds, applied to every add_test entry below (see
# the end of this file). The longest test takes about 7 s serial.
set(VWS_TEST_TIMEOUT 120 CACHE STRING "CTest per-test TIMEOUT (seconds)")

# Tests that need an outside fixture (a live server on port 8181) carry the
# label "live" and are DISABLED unless this option is ON, so a plain `ctest` finishes on its own. They stay listed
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
  test_http_request
  test_json
  test_websocket )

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

# The RPC client test brings its own server: util/ws_echo with the test
# certificate of the shared SSL harness, so it builds outside the loop above.
add_executable(test_rpc_client test_rpc_client.c ssl_test_util.c
  util/ws_echo.c)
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
# ws/wss echo peer (util/ws_echo), so it builds outside the single-source loop
# above.
add_executable(test_async test_async.c ssl_test_util.c util/ws_echo.c ../async.c)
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

# Sync socket.c SSL coverage — reuses the shared SSL harness.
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
# TLS listener and util/ws_echo for an in-process ws echo server. NOT linked with
# --wrap=poll: the timed path uses poll. Self-bounded (60 s watchdog). Build
# with -DCT_OLD_ONLY for the characterisation cell alone (base tree).
add_executable(test_connect_timeout test_connect_timeout.c ssl_test_util.c
  util/ws_echo.c)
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

# url.c coverage. test_url.c #includes url.c directly (reaches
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

# http_message.c coverage. test_http_message.c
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

# message.c coverage. test_message.c #includes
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

# websocket.c NON-SSL coverage. test_ws_frame.c
# #includes websocket.c (statics + isolated coverage); the #included symbols
# shadow static_lib's websocket.o (never pulled). One-shot --wrap on RAND_bytes
# (masking + key gen) and vws_socket_write (the process_frame + send responses).
# Countdown --wrap on BIO_new / BIO_new_mem_buf (base64 allocation failure).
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

# rpc.c coverage. test_rpc_cov.c #includes rpc.c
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

# Frame-count bound on one fragmented message: a flood of zero-length
# non-final frames gets a 1009 close at frame VWS_MAX_MESSAGE_FRAMES,
# plus controls that still deliver.
add_executable(test_ws_msgframes test_ws_msgframes.c)
target_include_directories(test_ws_msgframes PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/.. ${PREFIX}/include)
target_link_libraries(test_ws_msgframes PRIVATE
  static_test_lib static_lib ${OS_LIBS} -lm)
add_test(NAME test_ws_msgframes COMMAND test_ws_msgframes)
add_dependencies(test_ws_msgframes static_test_lib static_lib)

# Hand-run echo server on ws://localhost:8181 for the live-fixture tests below.
# It runs until it is stopped, so it is no ctest entry. Run it from this binary
# directory: ./echo_server
add_executable(echo_server echo_server.c util/ws_echo.c)
target_link_libraries(echo_server PRIVATE static_lib ${OS_LIBS})

if(WIN32)
  target_link_libraries(echo_server PRIVATE ws2_32)
endif()

# Live-fixture tests (see VWS_TEST_LIVE above): test_example and
# test_websocket need a server on ws://localhost:8181.
set(live_tests test_example test_websocket)
set_tests_properties(${live_tests} PROPERTIES LABELS live)
if(NOT VWS_TEST_LIVE)
  set_tests_properties(${live_tests} PROPERTIES DISABLED TRUE)
endif()

# Every test in this directory gets the per-test cap.
get_property(all_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${all_tests} PROPERTIES TIMEOUT ${VWS_TEST_TIMEOUT})
