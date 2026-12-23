#pragma once

#include <span>
#include <string_view>

namespace tinylua {

struct EmbeddedModule {
    std::string_view name;
    std::string_view text;
};

}
