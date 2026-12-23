#pragma once

#include <span>
#include <string_view>

namespace swiftpal::lua {

struct EmbeddedModule {
    std::string_view name;
    std::string_view text;
};

}
