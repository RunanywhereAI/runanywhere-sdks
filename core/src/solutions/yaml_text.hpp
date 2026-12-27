// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <string_view>

namespace rac::solutions {

// Document detection and parsing must start at the same byte.
constexpr std::size_t yaml_content_offset(std::string_view text) {
    constexpr std::string_view bom = "\xEF\xBB\xBF";
    return text.starts_with(bom) ? bom.size() : 0;
}

}  // namespace rac::solutions
