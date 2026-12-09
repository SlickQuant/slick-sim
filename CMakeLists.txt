cmake_minimum_required(VERSION 3.25)

project(ExchangeSimulator VERSION 0.11.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(BUILD_EXCH_SIMULATOR_TESTING "Build tests" ON)

# End-to-end suites spawn the simulator and drive its ports. They can be disabled while working on
# unit tests. The Coinbase suite also requires the Coinbase adapter and the CLI (TCP gateway).
option(SLICK_SIM_BUILD_INTEGRATION_TESTS "Build the end-to-end integration suites" ON)

# Each venue builds as a separate target under src/venues/<name>/.
# Disabling one removes its sources, tests and vendor SDK. All default to ON.
option(SLICK_SIM_ENABLE_COINBASE    "Build the Coinbase venue adapter"    ON)
option(SLICK_SIM_ENABLE_HYPERLIQUID "Build the Hyperliquid venue adapter" ON)
option(SLICK_SIM_ENABLE_ALPACA      "Build the Alpaca venue adapter"      ON)

# The transport base for venues on a binary session protocol (TcpOrderGateway, over
# slick-socket). Needs nothing but slick-socket.
option(SLICK_SIM_ENABLE_TCP_GATEWAY "Build the TCP order gateway base" ON)
option(SLICK_SIM_ENABLE_PCAP_FEED "Build the pcap replay feed support (needs zstd and zlib)" ON)

# The generic FIX/JSON message parsers. Nothing constructs them at runtime, and they
# are the only reason QuickFIX would be a dependency, so they are off by default.
option(SLICK_SIM_ENABLE_FIX_JSON_PARSERS "Build the unused FIX/JSON message parsers (needs QuickFIX)" OFF)

# -march=native bakes the build machine's instruction set into the binary.
#
# That is wrong for anything CI builds, because ci.yml uploads the Release
# binaries and release.yml attaches them to GitHub Releases: a runner with
# AVX-512 produces a binary that dies with SIGILL on any older user CPU.
#
# It is also unreliable on cloud VMs even when build and run happen on the same
# machine — the hypervisor can mask features off via XCR0 that the compiler's
# native detection still sees in CPUID, so the binary faults on instructions
# the CPU advertised but will not execute.
#
# Off by default so distributed binaries are portable. Turn it on for local or
# self-hosted production builds, where the target CPU is the build CPU:
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_NATIVE_ARCH=ON
option(ENABLE_NATIVE_ARCH "Optimise for the build machine's CPU (-march=native)" OFF)

if (CMAKE_BUILD_TYPE MATCHES Debug)
    add_definitions(-DDEBUG)
endif()

if (CMAKE_BUILD_TYPE MATCHES Release)
    add_definitions(-DNDEBUG)
endif()

include(FetchContent)

set(SLICK_QUEUE_MIN_VERSION 2.4.0)
set(SLICK_LOGGER_MIN_VERSION 2.4.0)
set(SLICK_OBJECT_POOL_MIN_VERSION 0.2.0)
set(SLICK_ORDERBOOK_MIN_VERSION 1.1.0)
set(SLICK_SOCKET_MIN_VERSION 1.4.0)

# slick_sim_core links slick::queue by name, so it is resolved here rather than left
# to arrive through slick-logger. Arriving that way only works while slick-logger
# comes from find_package, whose config finds slick-queue in this scope. On the FetchContent
# path slick-logger's own CMakeLists finds it instead, and an imported target is
# visible only in the directory that found it and below - so src/ fails at generate
# time with:
#
#   The link interface of target "slick_sim_core" contains: slick::queue
#   but the target was not found.
#
# Keep the version no lower than the one slick-logger asks for: if both have to
# fetch, the first FetchContent_Declare wins and this is the first.
find_package(slick-queue ${SLICK_QUEUE_MIN_VERSION} CONFIG QUIET)
if (NOT slick-queue_FOUND)
    message(STATUS "Fetching slick-queue...")
    set(BUILD_SLICK_QUEUE_TESTS OFF CACHE BOOL "" FORCE)
    # OVERRIDE_FIND_PACKAGE: getting here usually means an older slick-queue IS
    # installed, just below the version asked for - and slick-net, slick-logger and
    # the Coinbase SDK each call find_package(slick-queue) themselves, slick-net with
    # no version at all. Without the override that call picks up the installed
    # package on top of this fetched one, and its config dies on the alias the
    # fetched tree already defines:
    #
    #   _add_library cannot create ALIAS target "slick::slick-queue" because target
    #   "slick::queue" is itself an ALIAS.
    #
    # The override answers every later find_package(slick-queue) with this tree.
    FetchContent_Declare(
        slick-queue
        SYSTEM
        GIT_REPOSITORY https://github.com/SlickQuant/slick-queue.git
        GIT_TAG v${SLICK_QUEUE_MIN_VERSION}
        OVERRIDE_FIND_PACKAGE
    )
    FetchContent_MakeAvailable(slick-queue)
    # An older slick-queue installed beside it (vcpkg) is on the include path ahead of this one,
    # and a translation unit that reaches both fails on the definitions they share. Put the
    # fetched headers first so that every <slick/queue.hpp> is this one.
    include_directories(BEFORE SYSTEM ${slick-queue_SOURCE_DIR}/include)
else()
    message(STATUS "Found slick-queue ${slick-queue_VERSION}: ${slick-queue_DIR}")
endif()

set(SLICK_LOGGER_ENABLE_SOURCE_LOCATION OFF CACHE BOOL "" FORCE)
find_package(slick-logger ${SLICK_LOGGER_MIN_VERSION} CONFIG QUIET)
if (NOT slick-logger_FOUND)
    message(STATUS "Fetching slick-logger...")
    # Disable examples, tests, and benchmarks for slick_logger
    set(BUILD_SLICK_LOGGER_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_LOGGER_TESTING OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_LOGGER_BENCHMARKS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-logger
        SYSTEM
        GIT_REPOSITORY https://github.com/SlickQuant/slick-logger.git
        GIT_TAG v${SLICK_LOGGER_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-logger)
else()
    message(STATUS "Found slick-logger ${slick-logger_VERSION}: ${slick-logger_DIR}")
endif()

find_package(slick-object-pool ${SLICK_OBJECT_POOL_MIN_VERSION} CONFIG QUIET)
if (NOT slick-object-pool_FOUND)
    message(STATUS "Fetching slick-object-pool...")
    set(BUILD_SLICK_OBJECTPOOL_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-object-pool
        SYSTEM
        GIT_REPOSITORY https://github.com/SlickQuant/slick-object-pool.git
        GIT_TAG v${SLICK_OBJECT_POOL_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-object-pool)
else()
    message(STATUS "Found slick-object-pool ${slick-object-pool_VERSION}: ${slick-object-pool_DIR}")
endif()

# Declares slick_sim_add_venue()/slick_sim_find_venue_dependency() for the venue
# directories and slick_sim_link_venues() for src/ and tests/.
#
# Each adapter resolves its SDK and networking libraries in its own
# src/venues/<name>/CMakeLists.txt. That directory is added only when the venue
# is enabled, keeping disabled venues' dependencies out of the build.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/slick_sim_venue.cmake)

find_package(slick-orderbook ${SLICK_ORDERBOOK_MIN_VERSION} CONFIG QUIET)
if (NOT slick-orderbook_FOUND)
    message(STATUS "Fetching slick-orderbook...")
    set(SLICK_ORDERBOOK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SLICK_ORDERBOOK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    # slick-orderbook builds a static library with -march=native on by default.
    # That library is linked into slick-sim, so its flags end up in the same binary.
    # Follow ENABLE_NATIVE_ARCH here, or the portable Release build is portable
    # everywhere except the order book. Apple clang on arm64 can also reject
    # -march=native outright. ci.yml asserts the flag is absent.
    set(SLICK_ORDERBOOK_ENABLE_NATIVE_ARCH ${ENABLE_NATIVE_ARCH} CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-orderbook
        SYSTEM
        GIT_REPOSITORY https://github.com/SlickQuant/slick-orderbook.git
        GIT_TAG v${SLICK_ORDERBOOK_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-orderbook)
else()
    message(STATUS "Found slick-orderbook ${slick-orderbook_VERSION}: ${slick-orderbook_DIR}")
endif()

# slick-socket is the TCP order gateway's server, and the multicast transport for a
# venue that publishes market data over UDP. The TCP gateway is a core target, so this
# is resolved here rather than in a venue directory, but only when that option is on.
#
# 1.2.0 is the first version with TCPServerBase::onPoll() (how the gateway drains
# engine responses on the server thread) and the pointer+size send_data() overloads.
if(SLICK_SIM_ENABLE_TCP_GATEWAY)
    find_package(slick-socket ${SLICK_SOCKET_MIN_VERSION} CONFIG QUIET)
    if (NOT slick-socket_FOUND)
        message(STATUS "Fetching slick-socket...")
        # Disable slick-socket example, and tests
        set(BUILD_SLICK_SOCKET_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(BUILD_SLICK_SOCKET_TESTING OFF CACHE BOOL "" FORCE)
        set(BUILD_SLICK_SOCKET_SHARED_LIBS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            slick-socket
            SYSTEM
            GIT_REPOSITORY https://github.com/SlickQuant/slick-socket.git
            GIT_TAG v${SLICK_SOCKET_MIN_VERSION}
        )
        FetchContent_MakeAvailable(slick-socket)
    else()
        message(STATUS "Found slick-socket ${slick-socket_VERSION}: ${slick-socket_DIR}")
    endif()
endif()

# QuickFIX is needed only by the FIX/JSON message parsers (prefer vcpkg installation).
if(SLICK_SIM_ENABLE_FIX_JSON_PARSERS)
    find_package(quickfix CONFIG REQUIRED)
endif()
# Venues resolve uWebSockets through slick_sim_require_rest_ws(); Coinbase
# resolves jwt-cpp for its two signing gateways. Core-only builds need neither.
find_package(nlohmann_json CONFIG REQUIRED)
#find_package(foonathan_memory CONFIG REQUIRED)
find_package(Boost CONFIG REQUIRED COMPONENTS uuid multiprecision)

if(MSVC)
    add_definitions(-D_WIN32_WINNT=0x0601)
    add_compile_options(
        /W4
        /wd4324  # Suppress C4324: structure was padded due to alignment specifier (intentional for cache alignment)
        /wd4200 
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:Release>:/GL>  # Whole program optimization
    )
    add_link_options(
        $<$<CONFIG:Release>:/LTCG>  # Link-time code generation (required with /GL)
    )
else()
    add_compile_options(
        -Wall -Wextra -Wpedantic
        $<$<CONFIG:Release>:-O3>
        $<$<CONFIG:Release>:-flto>

        # The market-data path reads and writes packed structs through a
        # byte queue (reinterpret_cast<MarketDataUpdate*>(md_queue_[i]), then
        # the data[0] flexible-array payload) in ~30 places. That is a strict
        # aliasing violation, and -O3 with -flto is exactly where GCC starts
        # acting on the assumption that those accesses cannot alias.
        # Debug (-O0) and MSVC (conservative by default) do not, which matches
        # where the failures show up. Keep aliasing analysis off here.
        $<$<CONFIG:Release>:-fno-strict-aliasing>

        # Negligible cost, and without it a release backtrace from the CI
        # gdb step is often unusable.
        $<$<CONFIG:Release>:-fno-omit-frame-pointer>
    )
    if(ENABLE_NATIVE_ARCH)
        message(STATUS "Building for the local CPU (-march=native) - binary is NOT portable")
        add_compile_options($<$<CONFIG:Release>:-march=native>)
    endif()
endif()

if(ENABLE_ASAN)
  if(MSVC)
    # MSVC AddressSanitizer (requires Visual Studio 2022 17.7+)
    if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "19.37")
      add_compile_options(/fsanitize=address)
      add_link_options(/INCREMENTAL:NO)

      # Additional MSVC ASan flags for better compatibility
      add_compile_definitions(_DISABLE_VECTOR_ANNOTATION)
      add_compile_definitions(_DISABLE_STRING_ANNOTATION)

      message(STATUS "AddressSanitizer enabled for MSVC ${CMAKE_CXX_COMPILER_VERSION}")
    else()
      message(WARNING "AddressSanitizer requires Visual Studio 2022 17.7+ (current: ${CMAKE_CXX_COMPILER_VERSION})")
      set(ENABLE_ASAN OFF CACHE BOOL "ASan disabled - compiler too old" FORCE)
    endif()
  else()
    # GCC/Clang AddressSanitizer.
    # Release flags stay portable here too; see ENABLE_NATIVE_ARCH above.
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -flto")
    set(CMAKE_CXX_FLAGS_DEBUG "-g -O0 -fsanitize=address,undefined -fno-omit-frame-pointer")
    set(CMAKE_EXE_LINKER_FLAGS_DEBUG "-fsanitize=address,undefined")
  endif()
endif()

add_subdirectory(src)

# Tests
if(BUILD_EXCH_SIMULATOR_TESTING)
  find_package(GTest CONFIG REQUIRED)
  enable_testing()
  add_subdirectory(tests)
endif()

# Doxygen API documentation.
#
# Convenience target for local use: `cmake --build build --target docs`.
# CI does not use it — .github/workflows/documentation.yml runs doxygen
# directly so the docs build does not depend on the full vcpkg/FetchContent
# configure. Output lands in doxygen-out/html (see Doxyfile.in).
find_package(Doxygen QUIET)
if(DOXYGEN_FOUND)
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/Doxyfile.in
        ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile
        @ONLY
    )
    add_custom_target(docs
        COMMAND ${DOXYGEN_EXECUTABLE} ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Generating API documentation with Doxygen (version ${PROJECT_VERSION})"
        VERBATIM
    )
else()
    message(STATUS "Doxygen not found - `docs` target unavailable")
endif()

message(STATUS "slick-sim: ${PROJECT_VERSION}")
