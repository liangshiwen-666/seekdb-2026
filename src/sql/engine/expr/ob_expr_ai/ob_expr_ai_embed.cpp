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
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_utils.h"
#include "sql/engine/expr/ob_expr_json_func_helper.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase 
{
namespace sql 
{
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

// Typed embedding input validation. A JSON object in the form
// {"type":"text","text":...} or {"type":"image_uri","image_uri":...}
// selects the embedded modality. An absent/empty payload must short-circuit to
// NULL instead of being sent to the endpoint.
// Returns OB_SUCCESS with usable=false when the input carries no embeddable
// payload, OB_INVALID_ARGUMENT when the object is not a recognised typed input.
static int check_typed_embedding_input(
    common::ObIAllocator &allocator,
    common::ObIJsonBase *j_base,
    bool &usable)
{
  int ret = OB_SUCCESS;
  usable = false;
  if (OB_ISNULL(j_base)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (ObJsonNodeType::J_OBJECT != j_base->json_type()) {
    // Not a typed input object: treat as ordinary string payload.
    usable = true;
  } else {
    ObString type_str;
    bool has_type = false;
    const uint64_t member_count = j_base->member_count();
    for (uint64_t i = 0; OB_SUCC(ret) && !has_type && i < member_count; ++i) {
      ObString key;
      ObIJsonBase *value = nullptr;
      if (OB_FAIL(j_base->get_key(i, key))) {
      } else if (OB_FAIL(j_base->get_object_value(i, key, value))) {
      } else if (0 == key.case_compare("type")) {
        if (OB_ISNULL(value) || ObJsonNodeType::J_STRING != value->json_type()) {
          ret = OB_INVALID_ARGUMENT;
        } else {
          type_str.assign_ptr(value->get_data(), static_cast<int32_t>(value->get_data_length()));
          has_type = true;
        }
      }
    }
    if (OB_FAIL(ret)) {
    } else if (!has_type) {
      usable = true;
    } else {
      const bool is_text = 0 == type_str.case_compare("text");
      const bool is_image = 0 == type_str.case_compare("image_uri");
      if (!is_text && !is_image) {
        ret = OB_INVALID_ARGUMENT;
      } else {
        bool value_ok = false;
        for (uint64_t i = 0; OB_SUCC(ret) && i < member_count; ++i) {
          ObString key;
          ObIJsonBase *value = nullptr;
          if (OB_FAIL(j_base->get_key(i, key))) {
          } else if (OB_FAIL(j_base->get_object_value(i, key, value))) {
          } else if (0 != key.case_compare(type_str)) {
          } else {
            value_ok = OB_NOT_NULL(value)
                       && ObJsonNodeType::J_STRING == value->json_type()
                       && value->get_data_length() > 0;
            break;
          }
        }
        usable = OB_SUCC(ret) && value_ok;
      }
    }
    UNUSED(allocator);
  }
  return ret;
}

int ObExprAIEmbed::calc_result_typeN(ObExprResType &type,
                                     ObExprResType *types_stack,
                                     int64_t param_num,
                                     common::ObExprTypeCtx &type_ctx) const 
{
  UNUSED(type_ctx);
  UNUSED(types_stack);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3 || param_num < 2)) {
    ObString func_name_(get_name());
    ret = OB_ERR_PARAM_SIZE;
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    types_stack[MODEL_IDX].set_calc_type(ObVarcharType);
    types_stack[MODEL_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    if (ob_is_string_type(types_stack[CONTENT_IDX].get_type())) {
      types_stack[CONTENT_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    } else if (ob_is_json(types_stack[CONTENT_IDX].get_type())) {
      // Typed embedding input: JSON_OBJECT('type','text'/'image_uri',...) is
      // accepted as-is and serialized at evaluation time.
    } else if (ob_is_null(types_stack[CONTENT_IDX].get_type())) {
      // A NULL literal input short-circuits to a NULL result at evaluation.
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
    query::ObIAiEndpointResolver *endpoint_resolver =
        ::oceanbase::share::server_service<::oceanbase::query::ObIAiEndpointResolver>();
    ObString model_id = arg_model_id->get_string();
    ObString content;
    bool typed_usable = false;
    // Set once the input is known to carry no embeddable payload. Such a row
    // must resolve to NULL without contacting the endpoint.
    bool short_circuit_null = false;
    // True when the payload came from a JSON-typed argument, i.e. a typed input
    // that must be sent to the endpoint as an object rather than as text.
    bool content_is_typed = false;
    ObExpr *content_expr = expr.args_[CONTENT_IDX];
    if (OB_NOT_NULL(content_expr) && content_expr->datum_meta_.type_ == ObJsonType) {
      content_is_typed = true;
      ObIJsonBase *j_base = nullptr;
      bool is_null = false;
      if (OB_FAIL(ObJsonExprHelper::get_json_doc(
            expr, ctx, temp_allocator, CONTENT_IDX, j_base, is_null))) {
      } else if (is_null) {
        short_circuit_null = true;
      } else if (OB_FAIL(check_typed_embedding_input(temp_allocator, j_base, typed_usable))) {
      } else if (!typed_usable) {
        short_circuit_null = true;
      } else if (OB_FAIL(ObAIFuncJsonUtils::print_json_to_str(
                   temp_allocator, j_base, content))) {
      }
    } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(
          ctx.exec_ctx_, temp_allocator, *arg_content,
          content_expr->datum_meta_,
          content_expr->obj_meta_.has_lob_header(), content))) {
    }
    if (OB_FAIL(ret)) {
    } else if (short_circuit_null) {
      // No embeddable payload on this row: resolve to NULL without any request.
      res.set_null();
      return ret;
    } else if (model_id.empty() || content.empty()) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, model id or input is empty");
      res.set_null();
    }
    int64_t dim = 0;
    ObIJsonBase *dim_json = nullptr;
    ObIJsonBase *config = nullptr;
    if (OB_FAIL(ret)) {
    } else if (OB_NOT_NULL(arg_dim)) {
      dim = arg_dim->get_int();
      if (dim <= 0) {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, dimension parameter must be a positive integer");
        res.set_null();
      } else if (OB_FAIL(ObAIFuncJsonUtils::get_json_object(temp_allocator, config))) {
      } else if (OB_FAIL(ObAIFuncJsonUtils::get_json_int(temp_allocator, dim, dim_json))) {
      } else if (OB_FAIL(ObAIFuncJsonUtils::object_set(temp_allocator, config, "dimensions", dim_json))) {
      }
    }
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(temp_allocator, model_id, info))) {
    } else if (OB_ISNULL(endpoint_resolver)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(endpoint_resolver->resolve_by_model_name(
                   model_id, temp_allocator, resolved_endpoint))) {
    } else {
      ObAIFuncModel model(temp_allocator, *info, *endpoint_info);
      ObString result;
      if (content_is_typed) {
        // Typed input travels as a JSON object so the endpoint can route the
        // modality; plain string payloads keep the original call.
        ObArray<ObString> typed_contents;
        ObArray<ObString> typed_results;
        if (OB_FAIL(typed_contents.push_back(content))) {
        } else if (OB_FAIL(model.call_dense_embedding_typed(
                       typed_contents, config, typed_results))) {
        } else if (typed_results.count() != 1) {
          ret = OB_ERR_UNEXPECTED;
        } else if (OB_FAIL(ObAIFuncUtils::set_string_result(expr, ctx, res, typed_results.at(0)))) {
        }
      } else if (OB_FAIL(model.call_dense_embedding(content, config, result))) {
      } else if (OB_FAIL(ObAIFuncUtils::set_string_result(expr, ctx, res, result))) {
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
    // Set when the collected payloads came from a JSON-typed argument, i.e.
    // typed inputs that must be sent to the endpoint as JSON objects.
    bool content_is_typed = false;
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
          bool typed_usable = false;
          ObExpr *content_expr = expr.args_[CONTENT_IDX];
          bool content_is_null = false;
          if (OB_NOT_NULL(content_expr) && content_expr->datum_meta_.type_ == ObJsonType) {
            content_is_typed = true;
            // Batch rows carry independent JSON payloads, so parse the row's
            // own datum instead of re-reading the expression's current value.
            ObIJsonBase *j_base = nullptr;
            ObString row_json;
            const ObDatum *row_datum = content_datums.at(row);
            if (OB_ISNULL(row_datum) || row_datum->is_null() || 0 == row_datum->len_) {
              content_is_null = true;
            } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(
                         ctx.exec_ctx_, temp_allocator, *row_datum,
                         content_expr->datum_meta_,
                         content_expr->obj_meta_.has_lob_header(), row_json))) {
            } else if (row_json.empty()) {
              content_is_null = true;
            } else if (OB_FAIL(ObJsonBaseFactory::get_json_base(
                         &temp_allocator, row_json,
                         ObJsonExprHelper::get_json_internal_type(ObJsonType),
                         j_base, ObJsonParser::JSN_DEFAULT_FLAG))) {
            } else if (OB_ISNULL(j_base)) {
              content_is_null = true;
            } else if (OB_FAIL(check_typed_embedding_input(temp_allocator, j_base, typed_usable))) {
            } else if (!typed_usable) {
              content_is_null = true;
            } else if (OB_FAIL(ObAIFuncJsonUtils::print_json_to_str(
                         temp_allocator, j_base, content))) {
            }
          } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(
                ctx.exec_ctx_, temp_allocator, *content_datums.at(row),
                content_expr->datum_meta_,
                content_expr->obj_meta_.has_lob_header(), content))) {
          }
          if (OB_FAIL(ret)) {
          } else if (content_is_null) {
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
    ObIJsonBase *dimension_node = nullptr;
    if (OB_FAIL(ret)) {
    } else if (row_indices.empty()) {
      // Nothing embeddable in this group: every candidate payload resolved to
      // NULL (e.g. a typed input whose image_uri is absent). Resolve the seed
      // row to NULL, mark it evaluated, and emit no request. Falling through
      // previously sent an empty array to call_dense_embedding_typed, which
      // returned OB_INVALID_ARGUMENT (1210); leaving the datum unset instead
      // produced a zero-length VECTOR (7600).
      processed[seed] = true;
      eval_flags.set(seed);
      result_datums.at(seed)->set_null();
      continue;
    } else if (dimension > 0
               && OB_FAIL(ObAIFuncJsonUtils::get_json_object(temp_allocator, config))) {
    } else if (dimension > 0
               && OB_FAIL(ObAIFuncJsonUtils::get_json_int(
                            temp_allocator, dimension, dimension_node))) {
    } else if (dimension > 0
               && OB_FAIL(ObAIFuncJsonUtils::object_set(
                            temp_allocator, config, "dimensions", dimension_node))) {
    } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(temp_allocator, model_id, info))) {
    } else if (OB_ISNULL(endpoint_resolver)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(endpoint_resolver->resolve_by_model_name(
                         model_id, temp_allocator, endpoint_info))) {
    } else {
      ObAIFuncModel model(temp_allocator, *info, endpoint_info);
      ObArray<ObString> results;
      const int call_ret = content_is_typed
          ? model.call_dense_embedding_typed(contents, config, results)
          : model.call_dense_embedding_vector_v2(contents, config, results);
      if (OB_FAIL(call_ret)) {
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
  //     && model_key->get_expr_type() != T_OP_GET_USER_VAR &&
  //     OB_NOT_NULL(expr_cg_ctx.schema_guard_)) {
  //   ObIAllocator *allocator = expr_cg_ctx.allocator_;
  //   ObExecContext *exec_ctx = expr_cg_ctx.session_->get_cur_exec_ctx();
  //   ObObj const_data;
  //   bool got_data = false;
  //   ObAIFuncExprInfo *info = nullptr;
  //   if (OB_ISNULL(allocator)) {
  //     ret = OB_ERR_UNEXPECTED;
  //     LOG_WARN("allocator is null", K(ret));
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
