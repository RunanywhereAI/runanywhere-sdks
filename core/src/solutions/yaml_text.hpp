// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "pipeline.pb.h"
#include "solutions.pb.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <variant>

#include "rac/core/rac_error.h"

namespace rac::solutions {

// The C API accepts either document shape. Select it from the parsed mapping.
using YamlConfig = std::variant<runanywhere::v1::PipelineSpec, runanywhere::v1::SolutionConfig>;
rac_result_t load_yaml_config(const std::string& yaml, YamlConfig& config);

constexpr std::size_t yaml_content_offset(std::string_view text) {
    constexpr std::string_view bom = "\xEF\xBB\xBF";
    return text.starts_with(bom) ? bom.size() : 0;
}

}  // namespace rac::solutions
