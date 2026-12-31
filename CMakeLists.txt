cmake_minimum_required(VERSION 3.20)
project(game_suspend VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
option(GAME_SUSPEND_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})

# The consumer's own zstd is used when it exists.
if(NOT TARGET zstd::libzstd)
    find_package(zstd CONFIG REQUIRED)
endif()
find_package(Threads REQUIRED)

add_library(game_suspend STATIC src/store.cpp src/keeper.cpp)
add_library(game_suspend::game_suspend ALIAS game_suspend)
target_compile_features(game_suspend PUBLIC cxx_std_20)
target_include_directories(game_suspend PUBLIC include)
target_link_libraries(game_suspend PRIVATE zstd::libzstd PUBLIC Threads::Threads)
if(NOT MSVC)
    target_compile_options(game_suspend PRIVATE -Wall -Wextra -Wshadow)
endif()

if(GAME_SUSPEND_TESTS)
    enable_testing()
    add_executable(suspend_test tests/suspend_test.cpp)
    target_link_libraries(suspend_test PRIVATE game_suspend)
    add_test(NAME suspend_test COMMAND suspend_test)
endif()
