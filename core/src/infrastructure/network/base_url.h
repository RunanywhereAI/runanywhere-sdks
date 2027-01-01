/**
 * @file base_url.h
 * @brief The one rule for which backend URL a configuration talks to.
 */

#pragma once

#include "rac/infrastructure/network/rac_environment.h"

namespace rac::network {

/**
 * Resolve the backend URL for `env` from what the caller supplied.
 *
 * Development without a URL uses the backend URL baked into the binary. The
 * bindings' development placeholder host counts as "no URL": it does not
 * exist, so using it would drop every request. When no usable URL was baked,
 * the result is empty and the SDK works offline. Every other input is returned
 * unchanged, for validation to judge.
 *
 * @return `base_url`, the baked URL, or "". Never NULL.
 */
const char* resolve_base_url(rac_environment_t env, const char* base_url);

}  // namespace rac::network
