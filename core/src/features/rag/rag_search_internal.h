/**
 * @file rag_search_internal.h
 * @brief Retrieval-only RAG search for in-process callers that need the
 *        retrieved context as one string.
 */

#ifndef RUNANYWHERE_RAG_SEARCH_INTERNAL_H
#define RUNANYWHERE_RAG_SEARCH_INTERNAL_H

#if defined(RAC_HAVE_PROTOBUF)

#include <string>

#include "rac/core/rac_types.h"

#include "rag.pb.h"

namespace runanywhere::rag {

/**
 * @brief Search a RAG session without generating an answer.
 *
 * Runs the same retrieval as `rac_rag_search_proto` and fills `out_response`
 * the same way. When `out_context` is given, it also receives the hits joined
 * as a query joins them for its prompt (`build_context` with the session's
 * `max_context_tokens`), which is the text a query returns as
 * `RAGResult.context_used`. Like that text, the context is empty when nothing
 * was retrieved or when the first hit alone is over the budget.
 *
 * @return RAC_SUCCESS, or the failure code with the reason in `out_error`
 *         (when given).
 */
rac_result_t search_context(rac_handle_t session, const runanywhere::v1::RAGSearchRequest& request,
                            runanywhere::v1::RAGSearchResponse* out_response,
                            std::string* out_context, std::string* out_error);

}  // namespace runanywhere::rag

#endif  // RAC_HAVE_PROTOBUF

#endif  // RUNANYWHERE_RAG_SEARCH_INTERNAL_H
