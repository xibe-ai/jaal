cmake_minimum_required(VERSION 3.29...4.4)   # 3.29: CMAKE_LINKER_TYPE

project(jaal
    VERSION     0.1.0
    DESCRIPTION "A typed Elm runtime and the platform layer it runs on"
    LANGUAGES   CXX)

list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake)

# jaal has no C++ modules. CMake scans every source of a C++20 target for
# them all the same: a clang-scan-deps run per file and a dyndep edge per
# target, for nothing -- and ninja 1.13's dyndep refresh aborts outright
# on an interrupted build's leftovers ("Assertion edge &&
# !edge->outputs_ready()"). Set before any target; a parent project's own
# choice for its targets is untouched (this is directory-scoped).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# ── options ──────────────────────────────────────────────────────────────
option(JAAL_BUILD_TESTS    "Build jaal's tests"                        ${PROJECT_IS_TOP_LEVEL})
option(JAAL_BUILD_EXAMPLES "Build the examples"                        OFF)
option(JAAL_BUILD_BENCH    "Build the benchmarks"                      OFF)
option(JAAL_WERROR         "Treat warnings as errors (CI)"             OFF)

# Build-speed knobs. They only apply when jaal is the top-level project; a
# parent project (maya) keeps control of its own toolchain.
option(JAAL_CCACHE         "Compile through ccache when it's installed" ON)
option(JAAL_FAST_LINKER    "Link with mold or lld when installed"       ON)
option(JAAL_SPLIT_DWARF    "Split debug info out of objects (faster links)" ON)
option(JAAL_UNITY          "Unity build (for CI; slower incremental)"    OFF)

# ── language level ───────────────────────────────────────────────────────
# C++26 where the compiler advertises it, C++23 otherwise (MSVC). The public
# target requires 26 too (23 on MSVC): see target_compile_features below.
# A CMake older than the compiler (e.g. CMake 3.31 with AppleClang 21) doesn't
# list cxx_std_26 even though the compiler takes -std=c++2c; the build then
# silently drops to C++23 and leans on -Wc++26-extensions. For jaal's OWN
# build, probe the flag and pass it directly (JAAL_STD_FLAG). Consumers are
# unaffected: the public target still only requires C++23.
set(JAAL_STD_FLAG "")
if(PROJECT_IS_TOP_LEVEL AND NOT MSVC
   AND NOT "cxx_std_26" IN_LIST CMAKE_CXX_COMPILE_FEATURES)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-std=c++2c" JAAL_HAS_CXX2C)
    if(JAAL_HAS_CXX2C)
        set(JAAL_STD_FLAG "-std=c++2c")
    endif()
endif()
if("cxx_std_26" IN_LIST CMAKE_CXX_COMPILE_FEATURES AND NOT MSVC)
    set(JAAL_CXX_STANDARD 26)
else()
    set(JAAL_CXX_STANDARD 23)
endif()
set(CMAKE_CXX_STANDARD          ${JAAL_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS        OFF)

if(PROJECT_IS_TOP_LEVEL)
    include(JaalFastBuild)
endif()
include(JaalWarnings)

# ── the library ──────────────────────────────────────────────────────────
# core/ and kernel/ are header-only templates over the user's Msg. The
# platform backends are compiled: OS headers (<poll.h>, <windows.h>) live
# ONLY in src/platform/<os>/, so they never leak into user code. The
# library is STATIC; there's no stable ABI to promise yet.
set(JAAL_PLATFORM_SOURCES "")
# Which backend this OS runs is decided ONCE, in C++
# (include/jaal/platform/backend.hpp, which platform/select.hpp reads too).
# The source list asks that header -- it never re-derives the answer from
# WIN32 / APPLE / CMAKE_SYSTEM_NAME, which is how a list drifts from the
# header (this one compiled kqueue for every "*BSD" while the header chose
# poll on DragonFly).
include(${PROJECT_SOURCE_DIR}/cmake/JaalTarget.cmake)
jaal_target_is(JAAL_PLATFORM_WINDOWS JAAL_PLATFORM_WINDOWS)
jaal_target_is(JAAL_PLATFORM_POSIX   JAAL_PLATFORM_POSIX)
jaal_target_is(JAAL_PLATFORM_EPOLL   JAAL_PLATFORM_EPOLL)
jaal_target_is(JAAL_PLATFORM_KQUEUE  JAAL_PLATFORM_KQUEUE)
jaal_target_is(JAAL_OS_LINUX         JAAL_OS_LINUX)
jaal_target_is(JAAL_OS_APPLE         JAAL_OS_APPLE)
if(JAAL_PLATFORM_WINDOWS)
    list(APPEND JAAL_PLATFORM_SOURCES
         src/platform/windows/wait_reactor.cpp
         src/platform/windows/display_clock.cpp
         src/platform/windows/console_signals.cpp
         src/platform/windows/file_lock.cpp
         src/platform/windows/handle.cpp
         src/platform/windows/process.cpp
         src/platform/windows/pty.cpp
         src/platform/windows/local_socket.cpp
         src/platform/windows/wait_once.cpp
         src/platform/windows/session.cpp)
elseif(JAAL_PLATFORM_POSIX)
    list(APPEND JAAL_PLATFORM_SOURCES
         src/platform/posix/poll_reactor.cpp
         src/platform/posix/display_clock.cpp
         src/platform/posix/signals.cpp
         src/platform/posix/handle.cpp
         src/platform/posix/process.cpp
         src/platform/posix/pty.cpp
         src/platform/posix/local_socket.cpp
         src/platform/posix/wait_once.cpp
         src/platform/posix/session.cpp
         src/platform/posix/file_lock.cpp
         src/platform/sim/process.cpp
         src/platform/sim/file_lock.cpp)
    if(JAAL_PLATFORM_EPOLL)
        list(APPEND JAAL_PLATFORM_SOURCES src/platform/linux/epoll_reactor.cpp)
    elseif(JAAL_PLATFORM_KQUEUE)
        list(APPEND JAAL_PLATFORM_SOURCES src/platform/darwin/kqueue_reactor.cpp)
    endif()
else()
    message(FATAL_ERROR "jaal: no platform backend for this OS (include/jaal/platform/backend.hpp)")
endif()

add_library(jaal STATIC ${JAAL_PLATFORM_SOURCES})
add_library(jaal::jaal ALIAS jaal)

# jaal::target -- jaal/meta/target.hpp alone, the one decision of what the
# platform is. It depends on nothing (meta/), needs no C++26 and pulls in
# no runtime, so a library that is NOT built on jaal (maya's view layer)
# can still read the platform from the one place instead of re-deriving it.
# jaal itself links it too, so there is one include path and one answer.
add_library(jaal_target INTERFACE)
add_library(jaal::target ALIAS jaal_target)
target_include_directories(jaal_target INTERFACE
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(jaal PUBLIC jaal_target)

file(GLOB_RECURSE JAAL_HEADERS CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/include/jaal/*.hpp)
target_sources(jaal PUBLIC
    FILE_SET HEADERS
    BASE_DIRS ${PROJECT_SOURCE_DIR}/include
    FILES     ${JAAL_HEADERS})
# Consumers need what jaal's headers need. The Sendable/Frozen checks read a
# struct's fields with C++26 structured binding packs; below C++26 they can't,
# so a consumer at C++23 compiled every program into a wall of "not Sendable"
# errors about its own messages. Require 26 where the compiler has it, so a
# consumer's target is raised to it automatically. MSVC keeps 23 (it has no
# binding packs yet and jaal runs it on shallow rules).
if(NOT MSVC AND "cxx_std_26" IN_LIST CMAKE_CXX_COMPILE_FEATURES)
    target_compile_features(jaal PUBLIC cxx_std_26)
elseif(NOT MSVC)
    # A CMake older than the compiler (CMake 3.31 with AppleClang 21) doesn't
    # know cxx_std_26, and REQUIRING a feature it doesn't know is a hard
    # configure error for every consumer (maya's MAYA_WITH_JAAL build broke on
    # exactly this). Require 23, and hand consumers the flag the compiler
    # takes instead, so they still compile jaal's headers as C++26.
    target_compile_features(jaal PUBLIC cxx_std_23)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-std=c++2c" JAAL_CONSUMER_HAS_CXX2C)
    if(JAAL_CONSUMER_HAS_CXX2C)
        target_compile_options(jaal PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++2c>)
    else()
        message(WARNING "jaal: this compiler has no C++26 (-std=c++2c): consumers "
                        "will fail Sendable checks on their messages")
    endif()
else()
    target_compile_features(jaal PUBLIC cxx_std_23)
endif()
find_package(Threads REQUIRED)
target_link_libraries(jaal PUBLIC Threads::Threads)
if(JAAL_PLATFORM_WINDOWS)
    # winmm: timeBeginPeriod/timeEndPeriod, used by the wait_reactor to raise
    # the process timer resolution to 1 ms so sub-frame timers are honoured.
    target_link_libraries(jaal PUBLIC winmm)
    # ws2_32: local sockets (AF_UNIX) and the reactor's socket waits.
    # shell32/ole32: SHGetKnownFolderPath, CoTaskMemFree (session.cpp).
    # wbemuuid/oleaut32: WMI, to start a daemon outside a job (session.cpp).
    target_link_libraries(jaal PUBLIC ws2_32 shell32 ole32 oleaut32 wbemuuid)
endif()
# jaal's own sources get the strict warnings. Taken as a genex over the
# private target's options rather than linking it: a PRIVATE link on a
# STATIC library still lands in the install export set.
target_compile_options(jaal PRIVATE
    $<TARGET_PROPERTY:jaal_warnings,INTERFACE_COMPILE_OPTIONS>)
# A static library with no sources on some platform is still valid.
set_target_properties(jaal PROPERTIES LINKER_LANGUAGE CXX)

# ── tests / examples / bench ─────────────────────────────────────────────
if(JAAL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(JAAL_BUILD_EXAMPLES AND EXISTS ${PROJECT_SOURCE_DIR}/examples/CMakeLists.txt)
    add_subdirectory(examples)
endif()
if(JAAL_BUILD_BENCH AND EXISTS ${PROJECT_SOURCE_DIR}/bench/CMakeLists.txt)
    add_subdirectory(bench)
endif()

# ── install ──────────────────────────────────────────────────────────────
option(JAAL_INSTALL "Install jaal (off when a project above vendors it)" ${PROJECT_IS_TOP_LEVEL})
if(JAAL_INSTALL)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS jaal jaal_target EXPORT jaalTargets FILE_SET HEADERS)
install(EXPORT jaalTargets
        NAMESPACE   jaal::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/jaal)
configure_package_config_file(
    cmake/jaal-config.cmake.in
    ${PROJECT_BINARY_DIR}/jaal-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/jaal)
write_basic_package_version_file(
    ${PROJECT_BINARY_DIR}/jaal-config-version.cmake
    COMPATIBILITY SameMinorVersion)   # 0.x: minor bumps may break
install(FILES
        ${PROJECT_BINARY_DIR}/jaal-config.cmake
        ${PROJECT_BINARY_DIR}/jaal-config-version.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/jaal)
endif()
