#include "args.hpp"

#include <cstdlib>

namespace slick::sim::integration {

std::string argument_or_env(int argc, char** argv, std::string_view flag, const char* env_name) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (flag == argv[i]) {
            return argv[i + 1];
        }
    }
#if defined(_WIN32)
    // _dupenv_s: plain getenv trips MSVC's C4996.
    char* value = nullptr;
    size_t size = 0;
    std::string result;
    if (_dupenv_s(&value, &size, env_name) == 0 && value != nullptr) {
        result = value;
    }
    std::free(value);
    return result;
#else
    const char* value = std::getenv(env_name);
    return value == nullptr ? std::string{} : std::string(value);
#endif
}

}  // namespace slick::sim::integration
