/*
 * Copyright (c) 2025 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define USING_LOG_PREFIX SQL_ENG
#include "ob_expr_ai_embed.h"
#include "query/ai/ob_ai_endpoint_resolver.h"
#include "share/rc/ob_server_runtime.h"
#include "sql/engine/expr/ob_expr_json_func_helper.h"
#include "common/json_type/ob_json_base.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase 
{
namespace sql 
{
namespace
{
constexpr int64_t AI_EMBED_CONTENT_ARG_IDX = 1;

bool is_typed_embedding_kind(const ObString &kind)
{
  return 0 == kind.case_compare("text") || 0 == kind.case_compare("image_uri");
}

// Typed image/text payloads carry the required content under the field named by
// their "type". Missing or empty content is a missing model input, not an error:
// the derivation evaluates to NULL and no model request is issued.
bool typed_content_missing(ObIJsonBase *content_node)
{
  bool missing = true;
  if (OB_NOT_NULL(content_node)) {
    const ObJsonNodeType type = content_node->json_type();
    if (ObJsonNodeType::J_NULL == type) {
      missing = true;
    } else if (ObJsonNodeType::J_STRING == type) {
      missing = ObAIFuncJsonUtils::string_value(content_node).empty();
    } else {
      missing = false;
    }
  }
  return missing;
}

int get_typed_payload_kind(ObIJsonBase *payload, ObString &kind, ObIJsonBase *&content_node)
{
  int ret = OB_SUCCESS;
  kind.reset();
  content_node = nullptr;
  if (OB_NOT_NULL(payload) && ObJsonNodeType::J_OBJECT == payload->json_type()) {
    ObIJsonBase *type_node = ObAIFuncJsonUtils::get_value(payload, "type");
    if (OB_NOT_NULL(type_node) && ObJsonNodeType::J_STRING == type_node->json_type()) {
      const ObString type_str = ObAIFuncJsonUtils::string_value(type_node);
      if (is_typed_embedding_kind(type_str)) {
        kind = type_str;
        content_node = ObAIFuncJsonUtils::get_value(payload, type_str);
      }
    }
  }
  return ret;
}

// Reads the content argument. String values stay provider text. JSON values are
// interpreted as typed image/text payloads, which are forwarded verbatim; JSON
// payloads without a typed marker fall back to their text representation.
// null_input reports a typed payload whose required content is absent, and
// is_typed reports a valid typed payload handed back through payload.
int read_ai_embed_content(const ObExpr &expr,
                          ObEvalCtx &ctx,
                          ObIAllocator &allocator,
                          const ObDatum &arg_content,
                          ObString &content,
                          ObIJsonBase *&payload,
                          bool &is_typed,
                          bool &null_input)
{
  int ret = OB_SUCCESS;
  is_typed = false;
  null_input = false;
  payload = nullptr;
  content.reset();
  const ObObjType content_type = expr.args_[AI_EMBED_CONTENT_ARG_IDX]->datum_meta_.type_;
  if (ObJsonType == content_type) {
    ObString json_bytes;
    if (OB_FAIL(ObTextStringHelper::read_real_string_data(
          ctx.exec_ctx_, allocator, arg_content,
          expr.args_[AI_EMBED_CONTENT_ARG_IDX]->datum_meta_,
          expr.args_[AI_EMBED_CONTENT_ARG_IDX]->obj_meta_.has_lob_header(), json_bytes))) {
      LOG_WARN("failed to read typed AI embedding input", K(ret));
    } else if (json_bytes.empty()) {
      // JSON null/empty input is a missing model input.
      null_input = true;
    } else {
      ObIJsonBase *json_payload = nullptr;
      if (OB_FAIL(ObJsonBaseFactory::get_json_base(
            &allocator, json_bytes, ObJsonInType::JSON_BIN, json_payload))) {
        LOG_WARN("failed to parse typed AI embedding input", K(ret));
      } else {
        ObString kind;
        ObIJsonBase *content_node = nullptr;
        if (OB_FAIL(get_typed_payload_kind(json_payload, kind, content_node))) {
        } else if (!kind.empty()) {
          if (typed_content_missing(content_node)) {
            null_input = true;
          } else {
            is_typed = true;
            payload = json_payload;
          }
        } else if (OB_FAIL(ObAIFuncJsonUtils::print_json_to_str(
                     allocator, json_payload, content))) {
          LOG_WARN("failed to print AI embedding input", K(ret));
        }
      }
    }
  } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(
               ctx.exec_ctx_, allocator, arg_content,
               expr.args_[AI_EMBED_CONTENT_ARG_IDX]->datum_meta_,
               expr.args_[AI_EMBED_CONTENT_ARG_IDX]->obj_meta_.has_lob_header(),
               content))) {
    LOG_WARN("failed to read AI embedding input", K(ret));
  }
  return ret;
}

int build_embedding_config(ObIAllocator &allocator, const int64_t dimension,
                           ObIJsonBase *&config)
{
  int ret = OB_SUCCESS;
  config = nullptr;
  if (dimension > 0) {
    ObIJsonBase *dim_json = nullptr;
    if (OB_FAIL(ObAIFuncJsonUtils::get_json_object(allocator, config))) {
    } else if (OB_FAIL(ObAIFuncJsonUtils::get_json_int(allocator, dimension, dim_json))) {
    } else if (OB_FAIL(ObAIFuncJsonUtils::object_set(
                   allocator, config, "dimensions", dim_json))) {
    }
  }
  return ret;
}

int resolve_embedding_model(ObIAllocator &allocator,
                            const ObString &model_id,
                            ObAIFuncExprInfo *&info,
                            share::ObAiModelEndpointInfo &endpoint_info,
                            query::ObIAiEndpointResolver *&endpoint_resolver)
{
  int ret = OB_SUCCESS;
  endpoint_resolver =
      ::oceanbase::share::server_service<::oceanbase::query::ObIAiEndpointResolver>();
  if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(allocator, model_id, info))) {
  } else if (OB_ISNULL(endpoint_resolver)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(endpoint_resolver->resolve_by_model_name(
                 model_id, allocator, endpoint_info))) {
  }
  return ret;
}
} // namespace

ObExprAIEmbed::ObExprAIEmbed(common::ObIAllocator &alloc)
    : ObFuncExprOperator(alloc, 
                        T_FUN_SYS_AI_EMBED, 
                        N_AI_EMBED, 
                        MORE_THAN_ZERO,
                        NOT_VALID_FOR_GENERATED_COL, 
                        NOT_ROW_DIMENSION) 
{
}

ObExprAIEmbed::~ObExprAIEmbed() 
{
}

int ObExprAIEmbed::calc_result_typeN(ObExprResType &type,
                                     ObExprResType *types_stack,
                                     int64_t param_num,
                                     common::ObExprTypeCtx &type_ctx) const 
{
  UNUSED(type_ctx);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3 || param_num < 2)) {
    ObString func_name_(get_name());
    ret = OB_ERR_PARAM_SIZE;
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    types_stack[MODEL_IDX].set_calc_type(ObVarcharType);
    types_stack[MODEL_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    const ObObjType content_type = types_stack[CONTENT_IDX].get_type();
    if (ob_is_string_type(content_type)) {
      types_stack[CONTENT_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    } else if (ObNullType == content_type || ObJsonType == content_type) {
      // A NULL value is a missing model input. A JSON value carries a typed
      // image/text payload; both are handled by the evaluation path.
    } else {
      ret = OB_ERR_INVALID_TYPE_FOR_OP;
    }
    if (OB_SUCC(ret) && param_num == 3) {
      if (ob_is_integer_type(types_stack[DIM_IDX].get_type())) {
        types_stack[DIM_IDX].set_calc_type(ObIntType);
        types_stack[DIM_IDX].set_precision(10);
        types_stack[DIM_IDX].set_scale(0);
      } else {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, dimension parameter must be an integer, not a decimal or float");
      }
    }
    type.set_varchar();
    type.set_collation_type(CS_TYPE_UTF8MB4_BIN);
    type.set_collation_level(CS_LEVEL_COERCIBLE);
  }
  return ret;
}

int ObExprAIEmbed::eval_ai_embed(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res) 
{
  INIT_SUCC(ret);
  ObDatum *arg_model_id = nullptr;
  ObDatum *arg_content = nullptr;
  ObDatum *arg_dim = nullptr;
  if (expr.arg_cnt_ == 3 ? OB_FAIL(expr.eval_param_value(ctx, arg_model_id, arg_content, arg_dim))
                         : OB_FAIL(expr.eval_param_value(ctx, arg_model_id, arg_content))) {
  } else if (arg_model_id->is_null() || arg_content->is_null()
             || (OB_NOT_NULL(arg_dim) && arg_dim->is_null())) {
    res.set_null();
  } else {
    ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
    MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
    lib::ObMallocHookAttrGuard malloc_guard(lib::ObMemAttr(N_AI_EMBED));
    ObAIFuncExprInfo *info = nullptr;
    share::ObAiModelEndpointInfo resolved_endpoint;
    const share::ObAiModelEndpointInfo *endpoint_info = &resolved_endpoint;
    query::ObIAiEndpointResolver *endpoint_resolver = nullptr;
    ObString model_id = arg_model_id->get_string();
    ObString content;
    ObIJsonBase *typed_payload = nullptr;
    bool is_typed = false;
    bool null_input = false;
    if (OB_FAIL(read_ai_embed_content(expr, ctx, temp_allocator,
                                      *arg_content, content, typed_payload,
                                      is_typed, null_input))) {
    } else if (null_input) {
      res.set_null();
    } else if (model_id.empty() || (!is_typed && content.empty())) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, model id or input is empty");
      res.set_null();
    }
    int64_t dim = 0;
    ObIJsonBase *config = nullptr;
    if (OB_FAIL(ret) || null_input) {
    } else if (OB_NOT_NULL(arg_dim)) {
      dim = arg_dim->get_int();
      if (dim <= 0) {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, dimension parameter must be a positive integer");
        res.set_null();
      } else if (OB_FAIL(build_embedding_config(temp_allocator, dim, config))) {
      }
    }
    ObArray<ObString> results;
    if (OB_FAIL(ret) || null_input) {
    } else if (OB_FAIL(resolve_embedding_model(temp_allocator, model_id,
                                               info, resolved_endpoint,
                                               endpoint_resolver))) {
    } else {
      ObAIFuncModel model(temp_allocator, *info, *endpoint_info);
      if (is_typed) {
        ObArray<ObIJsonBase *> payloads;
        if (OB_FAIL(payloads.push_back(typed_payload))) {
        } else if (OB_FAIL(model.call_dense_embedding_typed(
                       payloads, config, results))) {
        } else if (results.count() != 1) {
          ret = OB_ERR_UNEXPECTED;
        }
      } else {
        ObString result;
        if (OB_FAIL(model.call_dense_embedding(content, config, result))) {
        } else if (OB_FAIL(results.push_back(result))) {
        }
      }
      if (OB_SUCC(ret)) {
        if (results.count() != 1) {
          ret = OB_ERR_UNEXPECTED;
        } else if (OB_FAIL(ObAIFuncUtils::set_string_result(expr, ctx, res, results.at(0)))) {
        }
      }
    }
  }
  return ret;
}

int ObExprAIEmbed::eval_ai_embed_batch(const ObExpr &expr,
                                       ObEvalCtx &ctx,
                                       const ObBitVector &skip,
                                       int64_t batch_size)
{
  INIT_SUCC(ret);
  ObDatumVector result_datums = expr.locate_expr_datumvector(ctx);
  ObBitVector &eval_flags = expr.get_evaluated_flags(ctx);
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
  lib::ObMallocHookAttrGuard malloc_guard(lib::ObMemAttr(N_AI_EMBED));
  bool *processed = nullptr;
  query::ObIAiEndpointResolver *endpoint_resolver =
      ::oceanbase::share::server_service<::oceanbase::query::ObIAiEndpointResolver>();

  for (int64_t i = 0; OB_SUCC(ret) && i < expr.arg_cnt_; ++i) {
    if (OB_FAIL(expr.args_[i]->eval_batch(ctx, skip, batch_size))) {
    }
  }
  ObDatumVector model_datums;
  ObDatumVector content_datums;
  ObDatumVector dim_datums;
  if (OB_FAIL(ret)) {
  } else if (OB_ISNULL(processed = static_cast<bool *>(
                         temp_allocator.alloc(sizeof(bool) * batch_size)))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else {
    MEMSET(processed, 0, sizeof(bool) * batch_size);
    model_datums = expr.args_[MODEL_IDX]->locate_expr_datumvector(ctx);
    content_datums = expr.args_[CONTENT_IDX]->locate_expr_datumvector(ctx);
    if (expr.arg_cnt_ == 3) {
      dim_datums = expr.args_[DIM_IDX]->locate_expr_datumvector(ctx);
    }
  }

  for (int64_t seed = 0; OB_SUCC(ret) && seed < batch_size; ++seed) {
    if (skip.at(seed) || eval_flags.at(seed) || processed[seed]) {
      continue;
    }
    ObDatum *model_datum = model_datums.at(seed);
    ObDatum *content_datum = content_datums.at(seed);
    ObDatum *dim_datum = expr.arg_cnt_ == 3 ? dim_datums.at(seed) : nullptr;
    if (model_datum->is_null() || content_datum->is_null()
        || (OB_NOT_NULL(dim_datum) && dim_datum->is_null())) {
      processed[seed] = true;
      eval_flags.set(seed);
      result_datums.at(seed)->set_null();
      continue;
    }

    const ObString model_id = model_datum->get_string();
    const int64_t dimension = OB_NOT_NULL(dim_datum) ? dim_datum->get_int() : 0;
    ObArray<int64_t> row_indices;
    ObArray<ObString> contents;
    if (model_id.empty()) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, model id is empty");
    } else if (OB_NOT_NULL(dim_datum) && dimension <= 0) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT,
                     "ai_embed, dimension parameter must be a positive integer");
    } else {
      for (int64_t row = seed; OB_SUCC(ret) && row < batch_size; ++row) {
        if (skip.at(row) || eval_flags.at(row) || processed[row]
            || model_datums.at(row)->is_null() || content_datums.at(row)->is_null()
            || (expr.arg_cnt_ == 3 && dim_datums.at(row)->is_null())) {
          continue;
        }
        const int64_t row_dimension = expr.arg_cnt_ == 3
            ? dim_datums.at(row)->get_int() : 0;
        if (model_datums.at(row)->get_string() == model_id
            && row_dimension == dimension) {
          ObString content;
          ObIJsonBase *typed_payload = nullptr;
          bool is_typed = false;
          bool null_input = false;
          if (OB_FAIL(read_ai_embed_content(expr, ctx, temp_allocator,
                                            *content_datums.at(row), content,
                                            typed_payload, is_typed, null_input))) {
          } else if (null_input) {
            processed[row] = true;
            eval_flags.set(row);
            result_datums.at(row)->set_null();
          } else if (is_typed) {
            // Typed payloads are evaluated row by row: the provider receives the
            // JSON object unchanged instead of a flattened string.
            ObIJsonBase *config = nullptr;
            ObArray<ObIJsonBase *> payloads;
            ObArray<ObString> results;
            ObAIFuncExprInfo *info = nullptr;
            share::ObAiModelEndpointInfo endpoint_info;
            if (OB_FAIL(build_embedding_config(temp_allocator,
                                               dimension, config))) {
            } else if (OB_FAIL(payloads.push_back(typed_payload))) {
            } else if (OB_FAIL(resolve_embedding_model(
                         temp_allocator, model_id, info,
                         endpoint_info, endpoint_resolver))) {
            } else {
              ObAIFuncModel model(temp_allocator, *info, endpoint_info);
              if (OB_FAIL(model.call_dense_embedding_typed(payloads, config, results))) {
              } else if (results.count() != 1) {
                ret = OB_ERR_UNEXPECTED;
              } else {
                const ObString &result = results.at(0);
                char *result_buf = expr.get_str_res_mem(ctx, result.length(), row);
                if (OB_ISNULL(result_buf)) {
                  ret = OB_ALLOCATE_MEMORY_FAILED;
                } else {
                  MEMCPY(result_buf, result.ptr(), result.length());
                  result_datums.at(row)->set_string(result_buf, result.length());
                  eval_flags.set(row);
                  processed[row] = true;
                }
              }
            }
          } else if (content.empty()) {
            ret = OB_INVALID_ARGUMENT;
            LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, input is empty");
          } else if (OB_FAIL(row_indices.push_back(row))) {
          } else if (OB_FAIL(contents.push_back(content))) {
          } else {
            processed[row] = true;
          }
        }
      }
    }

    ObAIFuncExprInfo *info = nullptr;
    share::ObAiModelEndpointInfo endpoint_info;
    ObIJsonBase *config = nullptr;
    ObArray<ObString> results;
    if (OB_FAIL(ret) || contents.empty()) {
    } else if (OB_FAIL(build_embedding_config(temp_allocator,
                                              dimension, config))) {
    } else if (OB_FAIL(resolve_embedding_model(temp_allocator, model_id,
                                               info, endpoint_info,
                                               endpoint_resolver))) {
    } else {
      ObAIFuncModel model(temp_allocator, *info, endpoint_info);
      if (OB_FAIL(model.call_dense_embedding_vector_v2(contents, config, results))) {
      } else if (results.count() != row_indices.count()) {
        ret = OB_INVALID_DATA;
      } else {
        for (int64_t i = 0; OB_SUCC(ret) && i < results.count(); ++i) {
          const int64_t row = row_indices.at(i);
          const ObString &result = results.at(i);
          char *result_buf = expr.get_str_res_mem(ctx, result.length(), row);
          if (OB_ISNULL(result_buf)) {
            ret = OB_ALLOCATE_MEMORY_FAILED;
          } else {
            MEMCPY(result_buf, result.ptr(), result.length());
            result_datums.at(row)->set_string(result_buf, result.length());
            eval_flags.set(row);
          }
        }
      }
    }
  }
  return ret;
}

int ObExprAIEmbed::cg_expr(ObExprCGCtx &expr_cg_ctx, 
                           const ObRawExpr &raw_expr,
                           ObExpr &rt_expr) const 
{
  int ret = OB_SUCCESS;
  // TODO: support schema version match in plan cache for ai func
  // const ObRawExpr *model_key = raw_expr.get_param_expr(0);
  // if (OB_NOT_NULL(model_key)
  //     && (model_key->is_static_scalar_const_expr() || model_key->is_const_expr())
  //     && model_key->get_expr_type() != T_OP_GET_USER_VAR
  //     && OB_NOT_NULL(expr_cg_ctx.schema_guard_)) {
  //   ObIAllocator *allocator = expr_cg_ctx.allocator_;
  //   ObExecContext *exec_ctx = expr_cg_ctx.session_->get_cur_exec_ctx();
  //   ObObj const_data;
  //   bool got_data = false;
  //   ObAIFuncExprInfo *info = nullptr;
  //   if (OB_ISNULL(allocator)) {
  //     ret = OB_ERR_UNEXPECTED;
  //   } else if (OB_FAIL(ObSQLUtils::calc_const_or_calculable_expr(exec_ctx,
  //                                                         model_key,
  //                                                         const_data,
  //                                                         got_data,
  //                                                         *allocator))) {
  //     LOG_WARN("failed to calc offset expr", K(ret));
  //   } else if (!got_data || const_data.is_null()) {
  //   } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(*allocator, const_data.get_string(), *expr_cg_ctx.schema_guard_, info))) {
  //     LOG_WARN("failed to get ai func info", K(ret), K(const_data.get_string()));
  //   } else {
  //     rt_expr.extra_info_ = info;
  //   }
  // }

  if (OB_SUCC(ret)) {
    rt_expr.eval_func_ = ObExprAIEmbed::eval_ai_embed;
    rt_expr.eval_batch_func_ = ObExprAIEmbed::eval_ai_embed_batch;
  }
  return ret;
}

} // namespace sql
} // namespace oceanbase
