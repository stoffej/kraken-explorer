cmake_minimum_required(VERSION 3.24)

# The version is the newest release tag (x.y.z) reachable from HEAD; CI checks out with full
# history so it finds it. Without git or tags: 0.0.0. -DKRAKEN_VERSION=x.y.z overrides.
# ponytail: read at configure time only, re-run cmake after tagging to pick up a new tag.
if(NOT KRAKEN_VERSION)
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND ${GIT_EXECUTABLE} describe --tags --abbrev=0 --match "[0-9]*.[0-9]*.[0-9]*"
                        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                        OUTPUT_VARIABLE KRAKEN_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    if(NOT KRAKEN_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
        set(KRAKEN_VERSION 0.0.0)
    endif()
endif()

# macOS: the oldest release the code is built for (before project(), as CMake requires). 13.3 is
# the first with floating-point std::to_chars in Apple's libc++.
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "Minimum macOS version")

project(kraken_explorer VERSION ${KRAKEN_VERSION} LANGUAGES C CXX)

# ccache when installed, so a rebuild after a branch switch or a header touch reuses unchanged objects.
# A launcher given on the command line (CI: ccache / sccache) wins.
find_program(KRAKEN_CCACHE ccache)
if(KRAKEN_CCACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER ${KRAKEN_CCACHE})
    set(CMAKE_CXX_COMPILER_LAUNCHER ${KRAKEN_CCACHE})
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(KRAKEN_SANITIZE "Build everything with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(KRAKEN_TESTS "Build the doctest unit tests" ON)

# Applied before the dependencies are fetched so third-party code is instrumented too.
if(KRAKEN_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

add_compile_definitions(VERSION_STRING="${PROJECT_VERSION}")

# libc++ up to LLVM 19 (Apple's up to Xcode 16) keeps std::jthread and <stop_token> behind
# _LIBCPP_ENABLE_EXPERIMENTAL. They are header-only there, so the macro is all they need.
include(CheckCXXSourceCompiles)
function(kraken_check_jthread result)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY) # compile only: no thread library to link
    check_cxx_source_compiles("
        #include <stop_token>
        #include <thread>
        void start(std::jthread& t) { t = std::jthread([](std::stop_token stop) { (void)stop.stop_requested(); }); }"
        ${result})
endfunction()
kraken_check_jthread(KRAKEN_HAVE_JTHREAD)
if(NOT KRAKEN_HAVE_JTHREAD)
    set(CMAKE_REQUIRED_DEFINITIONS -D_LIBCPP_ENABLE_EXPERIMENTAL)
    kraken_check_jthread(KRAKEN_HAVE_JTHREAD_EXPERIMENTAL)
    unset(CMAKE_REQUIRED_DEFINITIONS)
    if(NOT KRAKEN_HAVE_JTHREAD_EXPERIMENTAL)
        message(FATAL_ERROR "The C++ standard library has no std::jthread / std::stop_token")
    endif()
    add_compile_definitions(_LIBCPP_ENABLE_EXPERIMENTAL)
endif()

if(WIN32)
    add_compile_definitions(_WIN32_WINNT=0x0A00) # Windows 10 API level (PrefetchVirtualMemory, WSAPoll, inet_pton)
    if(MINGW)
        add_link_options(-static) # libstdc++, libgcc and winpthread into the exe: only python3xx.dll ships beside it
    endif()
endif()

include(cmake/deps.cmake)

# Each module lives in its own src/<module>/CMakeLists.txt (see src/CMakeLists.txt).
add_subdirectory(src)

if(KRAKEN_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
