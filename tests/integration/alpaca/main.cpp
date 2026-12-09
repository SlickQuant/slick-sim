#include "alpaca_environment.hpp"

#include <gtest/gtest.h>

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    using namespace slick::sim::integration::alpaca_e2e;
    auto* environment = new AlpacaEnvironment(parse_paths(argc, argv));
    set_environment(environment);
    ::testing::AddGlobalTestEnvironment(environment);
    return RUN_ALL_TESTS();
}
