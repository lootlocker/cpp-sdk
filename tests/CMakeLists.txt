# Tests are built with the same no-exceptions, no-RTTI contract as the library, because a
# test that only passes with exceptions enabled is not testing what ships (D7).
#
# One executable per area, so a failure names the area and the suites stay independent.


add_executable(test_version test_version.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_version ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_version PRIVATE LootLocker::core lootlocker_compile_options)
# The expected version comes from CMake, not from the generated header, so a stale header
# fails the test instead of agreeing with itself.
target_compile_definitions(test_version PRIVATE
    LOOTLOCKER_EXPECTED_MAJOR=${PROJECT_VERSION_MAJOR}
    LOOTLOCKER_EXPECTED_MINOR=${PROJECT_VERSION_MINOR}
    LOOTLOCKER_EXPECTED_PATCH=${PROJECT_VERSION_PATCH})
add_test(NAME version COMMAND test_version)

# **The curl runtime DLL has to sit beside the test executables, not just the library.**
#
# Windows resolves a DLL from the executable's own directory first, and a test binary lives in
# `tests/` - so the copy in the build root is not enough. Without this every test fails to
# start with `STATUS_DLL_NOT_FOUND` (0xc0000135), which surfaces as a modal "libcurl-x64.dll
# was not found" dialog per test rather than as a test failure.
#
# **A shared target every test depends on, not a hook on one of them.** Attaching the copy to
# `test_version` meant `cmake --build build --target test_auth` never ran it - CMake does not
# make the other tests depend on `test_version` - so the common IDE workflow of building one
# target still produced a binary that could not start.
#
# **`$<TARGET_FILE_DIR:...>`, not `${CMAKE_CURRENT_BINARY_DIR}`.** On a multi-config generator
# the executable lands in `tests/Debug/`, not `tests/`, so a configure-time path puts the DLL
# one directory too high and Windows still cannot find it.
if(LOOTLOCKER_WITH_CURL AND CURL_FOUND AND WIN32)
    get_target_property(curl_imported_location CURL::libcurl IMPORTED_IMPLIB)
    if(NOT curl_imported_location)
        get_target_property(curl_imported_location CURL::libcurl IMPORTED_LOCATION)
    endif()
    if(NOT curl_imported_location)
        set(curl_imported_location "${CURL_LIBRARY}")
    endif()

    if(curl_imported_location)
        get_filename_component(curl_lib_dir "${curl_imported_location}" DIRECTORY)
        file(GLOB curl_runtime_dlls "${curl_lib_dir}/libcurl*.dll")

        if(curl_runtime_dlls)
            # A custom target with no output, so it always runs. `test_version` is the anchor
            # only because it is declared first; every test below depends on this target, so
            # building any one of them copies the DLL.
            add_custom_target(copy_curl_runtime ALL
                COMMENT "Copying the curl runtime DLL next to the test executables"
                VERBATIM)

            foreach(dll IN LISTS curl_runtime_dlls)
                get_filename_component(dll_name "${dll}" NAME)
                add_custom_command(TARGET copy_curl_runtime POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${dll}" "$<TARGET_FILE_DIR:test_version>"
                    COMMENT "Copying ${dll_name}"
                    VERBATIM)
            endforeach()

            set(LOOTLOCKER_TEST_DLL_DEP copy_curl_runtime)
        endif()
    endif()
endif()

add_executable(test_result test_result.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_result ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_result PRIVATE LootLocker::core lootlocker_compile_options)
add_test(NAME result COMMAND test_result)

add_executable(test_config test_config.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_config ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_config PRIVATE LootLocker::core lootlocker_compile_options)
add_test(NAME config COMMAND test_config)

add_executable(test_timezone test_timezone.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_timezone ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_timezone PRIVATE LootLocker::core lootlocker_compile_options)
add_test(NAME timezone COMMAND test_timezone)

add_executable(test_transport test_transport.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_transport ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_transport PRIVATE LootLocker::core lootlocker_compile_options)
add_test(NAME transport COMMAND test_transport)

add_executable(test_config_obfuscation test_config_obfuscation.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_config_obfuscation ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_config_obfuscation PRIVATE LootLocker::core lootlocker_compile_options)
add_test(NAME config_obfuscation COMMAND test_config_obfuscation)

add_executable(test_text test_text.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_text ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_text PRIVATE LootLocker::core lootlocker_compile_options)
# core::text is internal, so src/ is not on the adopter's include path. A test that
# exercises it has to reach in deliberately.
target_include_directories(test_text PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME text COMMAND test_text)

add_executable(test_log test_log.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_log ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_log PRIVATE LootLocker::core lootlocker_compile_options)
add_test(NAME log COMMAND test_log)

# The executor's state machine. Driven by a fake clock and the public fake transport, so
# nothing sleeps and every timing assertion is exact.
#
# `src/core` is on the include path because the executor is internal (D18): an adopter
# cannot reach it, and a test that exercises it has to reach in deliberately.
add_executable(test_executor test_executor.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_executor ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_executor PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_executor PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME executor COMMAND test_executor)

# The rate limiter (T11a). Driven by a fake clock, so nothing sleeps.
add_executable(test_rate_limiter test_rate_limiter.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_rate_limiter ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_rate_limiter PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_rate_limiter PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME rate_limiter COMMAND test_rate_limiter)

# The JSON layer (T13b). `src/core` is on the include path because `ParseJson` is internal
# (D18) - an adopter sees only `JsonValue`.
add_executable(test_json test_json.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_json ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_json PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_json PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME json COMMAND test_json)

# The endpoint definition layer (T13). `src/core` is on the include path because the
# definition type and `Send<Definition>()` are internal (D18) - an adopter reaches them
# through a module's typed wrapper, not directly.
add_executable(test_definition test_definition.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_definition ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_definition PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_definition PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME definition COMMAND test_definition)

# Malformed-response handling (T9b, D23). `src/core` is on the include path because the
# definition layer and `Send<Definition>()` are internal (D18).
#
# Links `core` only, deliberately: the failure shapes are the generic layer's, and a test
# that needed a module could not run under `-DLOOTLOCKER_MODULE_ONLY=core`.
add_executable(test_malformed test_malformed.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_malformed ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_malformed PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_malformed PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME malformed COMMAND test_malformed)

# The StateWriter seam (T12a). Public surface, so no `src/` include path is needed - except
# for the store-follows-the-writer test, which reaches the store because that is what actually
# persists a session.
add_executable(test_state_writer test_state_writer.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_state_writer ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_state_writer PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_state_writer PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME state_writer COMMAND test_state_writer)

# The per-player state store (T12b). `src/core` is on the include path because the store is
# internal (D18) - an adopter reaches it through `Client`.
add_executable(test_player_store test_player_store.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_player_store ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_player_store PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_player_store PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME player_store COMMAND test_player_store)

# Session validity (T14a). `src/core` is on the include path because the check is internal
# (D18) - an adopter reaches it through `Player::CheckSession()`.
add_executable(test_session_validity test_session_validity.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_session_validity ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_session_validity PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_session_validity PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME session_validity COMMAND test_session_validity)

# Guest auth (T14). Links the auth module, so it exercises the real module target rather
# than reaching into `core` directly.
if(TARGET LootLocker::auth)
    add_executable(test_auth test_auth.cpp)
    if(LOOTLOCKER_TEST_DLL_DEP)
        add_dependencies(test_auth ${LOOTLOCKER_TEST_DLL_DEP})
    endif()
    target_link_libraries(test_auth PRIVATE LootLocker::auth lootlocker_compile_options)
    add_test(NAME auth COMMAND test_auth)

    # End session and session recovery (T18). Links the auth module because recovery is
    # installed by it, and reaches into `core` for the definition layer the probe uses.
    add_executable(test_session_recovery test_session_recovery.cpp)
    if(LOOTLOCKER_TEST_DLL_DEP)
        add_dependencies(test_session_recovery ${LOOTLOCKER_TEST_DLL_DEP})
    endif()
    target_link_libraries(test_session_recovery PRIVATE LootLocker::auth lootlocker_compile_options)
    target_include_directories(test_session_recovery PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
    add_test(NAME session_recovery COMMAND test_session_recovery)

    # White label auth (T15). The two-step flow: the white-label token, then the exchange.
    add_executable(test_white_label test_white_label.cpp)
    target_link_libraries(test_white_label PRIVATE LootLocker::auth lootlocker_compile_options)
    add_test(NAME white_label COMMAND test_white_label)

    # Steam auth (T16).
    add_executable(test_steam test_steam.cpp)
    target_link_libraries(test_steam PRIVATE LootLocker::auth lootlocker_compile_options)
    add_test(NAME steam COMMAND test_steam)

    # The central event system (T11c). Links the auth module because the headline verification
    # is a 401-triggered refresh, which only the auth module's recovery hook can produce - and
    # reaches into `core` for the definition layer the probe uses.
    add_executable(test_events test_events.cpp)
    if(LOOTLOCKER_TEST_DLL_DEP)
        add_dependencies(test_events ${LOOTLOCKER_TEST_DLL_DEP})
    endif()
    target_link_libraries(test_events PRIVATE LootLocker::auth lootlocker_compile_options)
    target_include_directories(test_events PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
    add_test(NAME events COMMAND test_events)
endif()

# The built-in scheduler (T11b).
#
# **Outside the auth guard, deliberately.** The scheduler lives in `core`, so a core-only
# configuration is exactly where a thread, teardown or driver-gate regression would go
# unnoticed - and that is the configuration the module-boundary CI validates. The suite links
# `auth` only when it exists, and the one test that drives the auth flow end to end is
# compiled out when it does not.
#
# **Threads, because the test starts and counts them.** Counting the process's threads is how
# "constructing a client without a scheduler starts no thread" is asserted as a fact rather
# than as agreement with a flag, and that needs the platform's thread library on toolchains
# where `std::thread` is not free (glibc before 2.34).
add_executable(test_scheduler test_scheduler.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_scheduler ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_scheduler PRIVATE LootLocker::core lootlocker_compile_options)
target_link_libraries(test_scheduler PRIVATE Threads::Threads)
# `src/core` is on the include path because the serialisation test has to queue a request for
# the transport to be polled at all, and the executor is internal (D18) - the same reason
# `test_executor` reaches in.
target_include_directories(test_scheduler PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
if(TARGET LootLocker::auth)
    target_link_libraries(test_scheduler PRIVATE LootLocker::auth)
    target_compile_definitions(test_scheduler PRIVATE LOOTLOCKER_TEST_HAVE_AUTH)
endif()
add_test(NAME scheduler COMMAND test_scheduler)

# A scheduler test that hangs must fail the job rather than block CI: this suite waits on a
# condition variable for a thread to do something, which is exactly the shape that hangs when
# the thread is broken.
set_tests_properties(scheduler PROPERTIES TIMEOUT 120)

# Broadcasts (T17). Links the broadcasts module, so it exercises the real module target -
# including the facade, which is the part of this task that was previously a link error.
#
# Gated on the module being declared, for the same reason the auth tests are: with
# -DLOOTLOCKER_MODULE_ONLY=core there is no LootLocker::broadcasts to link, and an
# unconditional link makes `cmake` fail at configure time with a target-not-found error.
# Module-only configurations must still configure cleanly, because that is how the
# module-boundary CI proves isolation.
if(TARGET LootLocker::broadcasts)
    add_executable(test_broadcasts test_broadcasts.cpp)
    target_link_libraries(test_broadcasts PRIVATE LootLocker::broadcasts lootlocker_compile_options)
    add_test(NAME broadcasts COMMAND test_broadcasts)
endif()

# The end-to-end transport test (T11, owner 2026-11-13): a real round trip through the real
# curl transport against a loopback server, plus the proof that `Config::transport` is
# actually consulted.
#
# The loopback server needs the platform socket library, which is why this target links
# ws2_32 on Windows. The curl half is compiled only when curl was built in; the injection
# half always runs.
add_executable(test_transport_e2e test_transport_e2e.cpp)
if(LOOTLOCKER_TEST_DLL_DEP)
    add_dependencies(test_transport_e2e ${LOOTLOCKER_TEST_DLL_DEP})
endif()
target_link_libraries(test_transport_e2e PRIVATE LootLocker::core lootlocker_compile_options)
target_include_directories(test_transport_e2e PRIVATE ${CMAKE_SOURCE_DIR}/src/core)

# The loopback server runs on its own thread, so this target needs the platform's thread
# library. On Windows that is ws2_32; on POSIX it is Threads::Threads, which is not folded
# into libc everywhere (glibc before 2.34 needs -lpthread explicitly). Linking only the
# socket library would fail to link on those toolchains.
find_package(Threads REQUIRED)
target_link_libraries(test_transport_e2e PRIVATE Threads::Threads)
if(WIN32)
    target_link_libraries(test_transport_e2e PRIVATE ws2_32)
endif()
add_test(NAME transport_e2e COMMAND test_transport_e2e)

# A timeout on every test, so a hang fails the job instead of blocking CI until someone
# notices. This is not hypothetical: the loopback server's `Stop()` hung on Linux because
# closing a listening socket does not unblock `accept()` there, and the job sat in the test
# step for twenty minutes before anyone could see why.
set_tests_properties(transport_e2e executor PROPERTIES TIMEOUT 120)

# Tier 2 (D14): a tiny consumer that links only one module, proving the target graph and
# the headers work from outside the library. It deliberately does NOT link broadcasts.
#
# Registered as a test as well as built, so the smoke check actually runs the binary. A
# compile-only check would pass even if the program crashed on startup.
#
# Gated on the module being declared: with -DLOOTLOCKER_MODULE_ONLY=core there is no
# LootLocker::auth to link, and an unconditional link makes `cmake` fail at configure time
# with a target-not-found error. Module-only configurations must still configure cleanly,
# because that is how the module-boundary CI proves isolation.
if(TARGET LootLocker::auth)
    add_executable(lootlocker_consumer_auth consumer_auth.cpp)
    target_link_libraries(lootlocker_consumer_auth PRIVATE LootLocker::auth lootlocker_compile_options)
    add_test(NAME consumer_auth COMMAND lootlocker_consumer_auth)
endif()
