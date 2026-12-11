# End-to-end tests that drive the real `slick-sim` executable over its ports, one suite per venue.
# They share the harness: process control, config generation, the CLI protocol and raw HTTP probes.

# The Alpaca suite drives the simulator with the real alpaca-cpp SDK, which the venue already
# links (src/venues/alpaca). The harness's HTTP probes need slick::net even with every
# slick::net venue off.
if(NOT TARGET slick::net)
    find_package(slick-net CONFIG REQUIRED)
endif()

add_library(slick_sim_integration_harness STATIC
    harness/args.cpp
    harness/process.cpp
    harness/sim_harness.cpp
    harness/rest_probe.cpp
)
# slick::sim_core carries src/ as an include root and the header-only core types
# (common/control_messages.hpp is parsed straight out of the tree).
target_link_libraries(slick_sim_integration_harness PUBLIC
    slick::sim_core
    slick::net
    GTest::gtest
    nlohmann_json::nlohmann_json
)
target_include_directories(slick_sim_integration_harness PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(slick_sim_integration_harness PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

# Each run chooses its ports, and tests needing isolation start their own simulator. Two copies of
# a suite would share its clients and work directory, so each runs serially in one process.
function(slick_sim_add_integration_test name)
    set_tests_properties(${name} PROPERTIES
        TIMEOUT 900
        RUN_SERIAL TRUE
        LABELS integration
    )
endfunction()

if(TARGET slick_sim_venue_coinbase)
    # The clients are separate processes running the real coinbase-advanced-cpp SDK: the SDK caches
    # COINBASE_API_KEY / COINBASE_API_SECRET in function-static locals, and the simulator routes
    # execution reports by the JWT `sub`, so three trading users need three processes.
    add_executable(slick_sim_coinbase_client coinbase/coinbase_client.cpp)
    target_link_libraries(slick_sim_coinbase_client PRIVATE
        slick::coinbase-advanced-cpp
        slick::net
        nlohmann_json::nlohmann_json
    )
    set_target_properties(slick_sim_coinbase_client PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )

    add_executable(slick_sim_integration_tests
        coinbase/main.cpp
        coinbase/coinbase_environment.cpp
        coinbase/coinbase_integration_test.cpp
        coinbase/coinbase_lifecycle_test.cpp
        coinbase/client_driver.cpp
    )
    target_link_libraries(slick_sim_integration_tests PRIVATE
        slick_sim_integration_harness
        slick::sim_version
    )
    set_target_properties(slick_sim_integration_tests PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    # `ctest` does not build; make the test target carry the two executables it spawns.
    add_dependencies(slick_sim_integration_tests slick-sim slick_sim_coinbase_client)

    add_test(NAME coinbase_integration
        COMMAND slick_sim_integration_tests
            --sim $<TARGET_FILE:slick-sim>
            --client $<TARGET_FILE:slick_sim_coinbase_client>
            --config ${PROJECT_SOURCE_DIR}/config/coinbase_self_contained.json
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
    slick_sim_add_integration_test(coinbase_integration)
endif()

if(TARGET slick_sim_venue_alpaca)
    # alpaca-cpp takes credentials per client, so every user runs in this one process.
    add_executable(slick_sim_alpaca_integration_tests
        alpaca/main.cpp
        alpaca/alpaca_environment.cpp
        alpaca/alpaca_trading_test.cpp
        alpaca/alpaca_market_data_test.cpp
        alpaca/harness_test.cpp
    )
    target_link_libraries(slick_sim_alpaca_integration_tests PRIVATE
        slick_sim_integration_harness
        slick::alpaca-cpp
    )
    set_target_properties(slick_sim_alpaca_integration_tests PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    add_dependencies(slick_sim_alpaca_integration_tests slick-sim)

    add_test(NAME alpaca_integration
        COMMAND slick_sim_alpaca_integration_tests
            --sim $<TARGET_FILE:slick-sim>
            --config ${PROJECT_SOURCE_DIR}/config/alpaca_self_contained.json
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
    slick_sim_add_integration_test(alpaca_integration)
endif()
