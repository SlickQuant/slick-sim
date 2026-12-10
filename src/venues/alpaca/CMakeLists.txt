# alpaca-cpp's models write every reply and read every request body, so the venue speaks what the
# SDK does. 0.3.1 is the first with the server-side JSON. 0.3.2 stops a destroyed stream's callback
# from firing, a crash the end-to-end suite hit. GLOBAL for the same reason as in venues/coinbase:
# slick-sim and slick_sim_tests link this venue from other directories.
set(ALPACA_CPP_MIN_VERSION 0.3.2)

find_package(alpaca-cpp ${ALPACA_CPP_MIN_VERSION} CONFIG QUIET GLOBAL)
if(NOT alpaca-cpp_FOUND)
    # An older install shares its include dir with the other packages, which comes first on the
    # venue's compile line, so a fetched copy would still compile against the old headers.
    if(alpaca-cpp_CONSIDERED_VERSIONS)
        # CMake lists one version per config file it read, so the same install can show up twice.
        set(installed ${alpaca-cpp_CONSIDERED_VERSIONS})
        list(REMOVE_DUPLICATES installed)
        list(JOIN installed ", " installed)
        message(FATAL_ERROR "alpaca-cpp ${installed} is installed, but the Alpaca venue "
            "needs ${ALPACA_CPP_MIN_VERSION} or later: upgrade it (vcpkg upgrade --no-dry-run) or remove it, "
            "or turn the venue off with -DSLICK_SIM_ENABLE_ALPACA=OFF")
    endif()
    message(STATUS "Fetching alpaca-cpp...")
    set(BUILD_ALPACA_BROKER OFF CACHE BOOL "" FORCE)
    set(BUILD_ALPACA_OPTIONS_STREAMING OFF CACHE BOOL "" FORCE)
    set(BUILD_ALPACA_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_ALPACA_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        alpaca-cpp
        SYSTEM
        GIT_REPOSITORY https://github.com/SlickQuant/alpaca-cpp.git
        GIT_TAG v${ALPACA_CPP_MIN_VERSION}
    )
    FetchContent_MakeAvailable(alpaca-cpp)
else()
    message(STATUS "Found alpaca-cpp ${alpaca-cpp_VERSION}: ${alpaca-cpp_DIR}")
endif()
if(NOT TARGET slick::alpaca-cpp)
    message(FATAL_ERROR "alpaca-cpp did not define slick::alpaca-cpp")
endif()
# Named for main.cpp's log bridge, which routes the SDK's slick::net logging into slick-logger.
slick_sim_find_venue_dependency(slick-net slick::net)

slick_sim_require_rest_ws()

slick_sim_add_venue(alpaca
    SOURCES
        alpaca_config.cpp
        alpaca_orders.cpp
        alpaca_accounts.cpp
        alpaca_calendar.cpp
        alpaca_market_data.cpp
        alpaca_order_gateway.cpp
        alpaca_publisher.cpp
        alpaca_exchange.cpp
        alpaca_venue.cpp
    DEPENDS
        slick::alpaca-cpp
        slick::net
        slick_sim_rest_ws
)
