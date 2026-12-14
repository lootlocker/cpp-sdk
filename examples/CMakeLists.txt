add_executable(example_version version.cpp)
target_link_libraries(example_version PRIVATE LootLocker::core lootlocker_compile_options)

# Steam auth (T16). Links the auth module, because the point is to show the module's public
# surface being used from outside the library.
#
# **It does not link Steamworks.** The SDK takes a ticket and never obtains one (D6), so the
# example compiles and runs anywhere - the Steamworks calls are shown as comments. An example
# that only builds on a machine with Steamworks installed is not an example.
if(TARGET LootLocker::auth)
    add_executable(example_steam_auth steam_auth.cpp)
    target_link_libraries(example_steam_auth PRIVATE LootLocker::auth lootlocker_compile_options)
endif()
