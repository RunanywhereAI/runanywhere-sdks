/**
 * @file model_assignment_internal.h
 * @brief What the start of the SDK asks of the model assignments.
 */

#ifndef RAC_MODEL_ASSIGNMENT_INTERNAL_H
#define RAC_MODEL_ASSIGNMENT_INTERNAL_H

#include <cstddef>

#include "infrastructure/network/auth_session_internal.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_types.h"
#include "rac/infrastructure/model_management/rac_model_types.h"

namespace rac::infra::model_assignment {

/**
 * rac_model_assignment_fetch() for the account of `session`, from the cache when that is still
 * good. Does not renew the access token.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended, also while another request was running.
 */
rac_result_t fetch(const rac::auth::Session& session, rac_model_info_t*** out_models,
                   size_t* out_count);

}  // namespace rac::infra::model_assignment

#endif  // RAC_MODEL_ASSIGNMENT_INTERNAL_H
