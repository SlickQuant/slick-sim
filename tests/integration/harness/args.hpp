#pragma once

#include <string>
#include <string_view>

namespace slick::sim::integration {

/// The value after `flag` in the arguments gtest left behind, else the environment variable
/// `env_name`, so a suite runs under ctest and by hand alike. Empty when neither is set.
std::string argument_or_env(int argc, char** argv, std::string_view flag, const char* env_name);

}  // namespace slick::sim::integration
