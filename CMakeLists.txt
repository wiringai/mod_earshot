cmake_minimum_required(VERSION 3.16)
project(earshot LANGUAGES C)

# ---------------------------------------------------------------------------
# Earshot / mod_earshot — FreeSWITCH audio-stream module.
#
# Two things build here:
#   * the FreeSWITCH module  (needs FreeSWITCH dev headers)
#   * the unit tests         (pure C, no FreeSWITCH — always buildable)
#
#   cmake -S . -B build && cmake --build build && ctest --test-dir build
#   sudo cmake --install build        # -> $FS_MOD_DIR/mod_earshot.so
# ---------------------------------------------------------------------------

set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(EARSHOT_TESTS "Build the unit tests" ON)
option(EARSHOT_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer (tests)" OFF)
if(EARSHOT_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

# Portable core (codec + protobuf + control-channel guards + Opus) shared by the module and
# tests. Nothing here needs FreeSWITCH.
set(EARSHOT_CORE_SOURCES src/es_codec.c src/es_pb.c src/es_cmdguard.c src/es_opus.c src/es_turn.c)

# Opus on the WebSocket (codec=opus) is built in when libopus is installed. Without it the
# module still builds and refuses codec=opus with a message that says why.
option(EARSHOT_OPUS "Build codec=opus (needs libopus)" ON)
find_package(PkgConfig)
if(EARSHOT_OPUS AND PkgConfig_FOUND)
  pkg_check_modules(OPUS opus)
endif()
if(OPUS_FOUND)
  message(STATUS "Earshot: codec=opus enabled (libopus ${OPUS_VERSION})")
else()
  message(STATUS "Earshot: codec=opus disabled (libopus-dev not found, or EARSHOT_OPUS=OFF)")
endif()
# Give a target that compiles src/es_opus.c what it needs.
function(earshot_use_opus target)
  if(OPUS_FOUND)
    target_compile_definitions(${target} PRIVATE ES_HAVE_OPUS)
    target_include_directories(${target} PRIVATE ${OPUS_INCLUDE_DIRS})
    target_link_directories(${target} PRIVATE ${OPUS_LIBRARY_DIRS})
    target_link_libraries(${target} PRIVATE ${OPUS_LIBRARIES})
  endif()
endfunction()

# --- unit tests (no FreeSWITCH) --------------------------------------------
if(EARSHOT_TESTS)
  enable_testing()

  add_executable(test_codec test/test_codec.c src/es_codec.c)
  add_test(NAME codec COMMAND test_codec)

  add_executable(test_pb test/test_pb.c src/es_pb.c)
  add_test(NAME pb COMMAND test_pb)

  add_executable(test_cmdguard test/test_cmdguard.c src/es_cmdguard.c)
  add_test(NAME cmdguard COMMAND test_cmdguard)

  # Opus: what goes out decodes to the same sound, at every rate and for any chunking of the
  # input; damaged packets are refused. Without libopus it checks the refusals only.
  add_executable(test_opus test/test_opus.c src/es_opus.c)
  earshot_use_opus(test_opus)
  target_link_libraries(test_opus PRIVATE m)
  add_test(NAME opus COMMAND test_opus)

  # The caller's wait for the agent, from a timeline of who was audible when.
  add_executable(test_turn test/test_turn.c src/es_turn.c)
  target_link_libraries(test_turn PRIVATE m)
  add_test(NAME turn COMMAND test_turn)

  add_executable(test_util test/test_util.c)
  add_test(NAME util COMMAND test_util)

  # Integration test: drives the REAL control-channel dispatch (command JSON ->
  # es_proto_on_text -> es_dispatch_command -> es_cmdguard -> sink) without FreeSWITCH,
  # via a test-only <switch.h> stub + minimal cJSON in test/support (scoped to this target
  # only). Proves legitimate commands are unchanged and every attack payload is blocked.
  add_executable(test_command_dispatch
    test/test_command_dispatch.c
    test/support/command_dispatch_stubs.c
    src/es_proto.c src/es_cmdguard.c src/es_codec.c src/es_pb.c src/es_opus.c)
  target_include_directories(test_command_dispatch PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/test/support
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
  earshot_use_opus(test_command_dispatch)
  add_test(NAME command_dispatch COMMAND test_command_dispatch)

  # Inbound agent audio of any frame size reaches the sink whole (native/deepgram binary,
  # pipecat protobuf); same stub harness.
  add_executable(test_proto_audio
    test/test_proto_audio.c
    test/support/command_dispatch_stubs.c
    src/es_proto.c src/es_cmdguard.c src/es_codec.c src/es_pb.c src/es_opus.c)
  target_include_directories(test_proto_audio PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/test/support
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
  earshot_use_opus(test_proto_audio)
  add_test(NAME proto_audio COMMAND test_proto_audio)

  # What each vendor adapter sends and how it reads the vendor's replies (Twilio sequence
  # numbers, Gemini's setup wait, ElevenLabs' announced format, Deepgram's KeepAlive).
  add_executable(test_adapters
    test/test_adapters.c
    test/support/command_dispatch_stubs.c
    src/es_proto.c src/es_cmdguard.c src/es_codec.c src/es_pb.c src/es_opus.c)
  target_include_directories(test_adapters PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/test/support
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
  earshot_use_opus(test_adapters)
  add_test(NAME adapters COMMAND test_adapters)

  # Damaged and hostile agent messages into every adapter: no crash, no read or write out of
  # bounds. Means the most when built with EARSHOT_SANITIZE=ON.
  add_executable(test_fuzz
    test/test_fuzz.c
    test/support/command_dispatch_stubs.c
    src/es_proto.c src/es_cmdguard.c src/es_codec.c src/es_pb.c src/es_opus.c)
  target_include_directories(test_fuzz PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/test/support
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
  earshot_use_opus(test_fuzz)
  add_test(NAME fuzz COMMAND test_fuzz)

  # The WebSocket transport on a context with one stream and no traffic: teardown and
  # reconnect must not depend on other streams' socket events. Needs libwebsockets (an
  # in-process loopback server plays the agent); skipped where it is not installed.
  find_package(PkgConfig)
  if(PkgConfig_FOUND)
    pkg_check_modules(LWS_TEST libwebsockets)
  endif()
  if(LWS_TEST_FOUND)
    find_package(Threads REQUIRED)
    add_executable(test_ws_idle test/test_ws_idle.c src/es_ws.c)
    target_include_directories(test_ws_idle PRIVATE ${LWS_TEST_INCLUDE_DIRS})
    target_link_directories(test_ws_idle PRIVATE ${LWS_TEST_LIBRARY_DIRS})
    target_link_libraries(test_ws_idle PRIVATE ${LWS_TEST_LIBRARIES} Threads::Threads)
    add_test(NAME ws_idle COMMAND test_ws_idle)

    # What a connection carries first (the protocol preamble, never audio queued for a
    # connection that was lost) and how long a URL it can be opened with.
    add_executable(test_ws_reconnect test/test_ws_reconnect.c src/es_ws.c)
    target_include_directories(test_ws_reconnect PRIVATE ${LWS_TEST_INCLUDE_DIRS})
    target_link_directories(test_ws_reconnect PRIVATE ${LWS_TEST_LIBRARY_DIRS})
    target_link_libraries(test_ws_reconnect PRIVATE ${LWS_TEST_LIBRARIES} Threads::Threads)
    add_test(NAME ws_reconnect COMMAND test_ws_reconnect)

    # Connect timeout, liveness window and their defaults, against a far end that never
    # answers or goes silent after the handshake. Takes about 45 s: one case waits past
    # libwebsockets' own 20-second limit on purpose.
    add_executable(test_ws_timeouts test/test_ws_timeouts.c src/es_ws.c)
    target_include_directories(test_ws_timeouts PRIVATE ${LWS_TEST_INCLUDE_DIRS})
    target_link_directories(test_ws_timeouts PRIVATE ${LWS_TEST_LIBRARY_DIRS})
    target_link_libraries(test_ws_timeouts PRIVATE ${LWS_TEST_LIBRARIES} Threads::Threads)
    add_test(NAME ws_timeouts COMMAND test_ws_timeouts)

    # A stop ends the connection cleanly (queued message delivered, Close 1000) and
    # promptly, even against an agent that has stopped reading.
    add_executable(test_ws_close test/test_ws_close.c src/es_ws.c)
    target_include_directories(test_ws_close PRIVATE ${LWS_TEST_INCLUDE_DIRS})
    target_link_directories(test_ws_close PRIVATE ${LWS_TEST_LIBRARY_DIRS})
    target_link_libraries(test_ws_close PRIVATE ${LWS_TEST_LIBRARIES} Threads::Threads)
    add_test(NAME ws_close COMMAND test_ws_close)

    # The pool started and shut down many times with streams in between: what a module
    # reload does. libwebsockets 4.3 used to abort on its own reference count here.
    add_executable(test_ws_pool test/test_ws_pool.c src/es_ws.c)
    target_include_directories(test_ws_pool PRIVATE ${LWS_TEST_INCLUDE_DIRS})
    target_link_directories(test_ws_pool PRIVATE ${LWS_TEST_LIBRARY_DIRS})
    target_link_libraries(test_ws_pool PRIVATE ${LWS_TEST_LIBRARIES} Threads::Threads)
    add_test(NAME ws_pool COMMAND test_ws_pool)
  endif()
endif()

# --- the FreeSWITCH module (skipped gracefully if FS headers are absent) ----
find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(FS freeswitch)
  pkg_check_modules(LWS  libwebsockets)   # WebSocket transport
endif()

if(NOT FS_FOUND AND EXISTS "/usr/include/freeswitch/switch.h")
  set(FS_FOUND TRUE)
  set(FS_INCLUDE_DIRS "/usr/include/freeswitch")
  set(FS_MOD_DIR      "/usr/lib/freeswitch/mod")
elseif(FS_FOUND)
  pkg_get_variable(FS_MOD_DIR freeswitch modulesdir)
endif()

if(FS_FOUND)
  add_library(mod_earshot SHARED
    src/mod_earshot.c
    ${EARSHOT_CORE_SOURCES}
    src/es_ws.c          # WebSocket transport (needs libwebsockets)
    src/es_proto.c       # protocol adapters: native/twilio/openai/deepgram/elevenlabs/gemini/pipecat
  )
  if(NOT LWS_FOUND)
    message(WARNING "libwebsockets not found — install libwebsockets-dev to build es_ws.c")
  endif()
  set_target_properties(mod_earshot PROPERTIES PREFIX "" OUTPUT_NAME "mod_earshot")
  target_include_directories(mod_earshot PRIVATE ${FS_INCLUDE_DIRS} ${LWS_INCLUDE_DIRS})
  # FreeSWITCH built from source lives under its own prefix (/usr/local/freeswitch/lib)
  target_link_directories(mod_earshot PRIVATE ${FS_LIBRARY_DIRS} ${LWS_LIBRARY_DIRS})
  target_link_libraries(mod_earshot PRIVATE ${FS_LIBRARIES} ${LWS_LIBRARIES} m)
  earshot_use_opus(mod_earshot)
  install(TARGETS mod_earshot LIBRARY DESTINATION "${FS_MOD_DIR}")
  message(STATUS "Earshot: building mod_earshot (FreeSWITCH found)")

  # --- .deb packaging (cpack --config build/CPackConfig.cmake -G DEB) ---------
  set(CPACK_PACKAGE_NAME "mod-earshot")
  set(CPACK_PACKAGE_VERSION "0.4.5")
  set(CPACK_PACKAGE_CONTACT "Varun Pratap Singh")
  set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Earshot — FreeSWITCH <-> AI-agent audio bridge (mod_earshot)")
  set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/wiringai/mod_earshot")
  set(CPACK_GENERATOR "DEB")
  set(CPACK_DEBIAN_PACKAGE_SECTION "comm")
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)   # auto-detect libwebsockets runtime deps
  set(CPACK_DEBIAN_FILE_NAME "DEB-DEFAULT")
  include(CPack)
else()
  message(STATUS "Earshot: FreeSWITCH headers not found — building tests only. "
                 "Install freeswitch-dev on a build box to compile the module.")
endif()
