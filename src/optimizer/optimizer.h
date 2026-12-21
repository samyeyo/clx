// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  optimizer.h · Optimizer Header             │
// └─────────────────────────────────────────────┘

#ifndef OPTIMIZER_H
#define OPTIMIZER_H

#include "../codegen/codegen.h"
#include "../syntax/nodes.h"
#include "analysis_state.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string_view>
#include <vector>

namespace clx {

//------------------ Optimizer: runs analysis passes over an AST, populating AnalysisState for CodeEmitter
class Optimizer {
public:
    //------------------ Optimizer: constructs optimizer for a given AST context and analysis state
    Optimizer(const ASTContext &context, AnalysisState &analysis);

    //------------------ run: executes all analysis passes on the AST
    void run(const ASTContext &ctx, uint32_t root_node);

private:
    const ASTContext *ctx;
    AnalysisState &state;
};

//------------------ yields_number: returns true if a node always evaluates to a number
inline bool yields_number(const ASTContext &ctx, const AnalysisState &state, uint32_t node_idx,
    const std::set<std::string_view> *known_numbers = nullptr, std::string_view self_name = "",
    const std::set<std::string_view> *param_numbers = nullptr, int *depth = nullptr) {
    if (node_idx == 0xFFFFFFFF || node_idx >= ctx.nodes.size())
        return false;
    int dummy = 0;
    if (!depth)
        depth = &dummy;
    if (++*depth > 100) {
        --*depth;
        return false;
    }

    const auto &n = ctx.nodes[node_idx];
    bool result = false;

    if (n.type == NodeType::Number || n.type == NodeType::Integer) {
        result = true;
        goto done;
    }

    if (n.type == NodeType::IntrinsicCall) {
        result = strcmp(n.as.intrinsic_call.cname, "__clx_type") != 0
            && strcmp(n.as.intrinsic_call.cname, "__clx_tostring") != 0;
        goto done;
    }

    if (n.type == NodeType::ParenExpression) {
        result = yields_number(ctx, state, n.as.paren_expr.expr, known_numbers, self_name, param_numbers, depth);
        goto done;
    }

    if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Len)) {
        result = true;
        goto done;
    }
    if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Minus)) {
        result = yields_number(ctx, state, n.as.unary_op.expr, known_numbers, self_name, param_numbers, depth);
        goto done;
    }

    if (n.type == NodeType::BinaryOp) {
        int op = n.as.bin_op.op;

        if ((op >= static_cast<int>(BinaryOp::Add) && op <= static_cast<int>(BinaryOp::Div))
            || (op >= static_cast<int>(BinaryOp::Mod) && op <= static_cast<int>(BinaryOp::Shr))) {
            result = yields_number(ctx, state, n.as.bin_op.left, known_numbers, self_name, param_numbers, depth)
                && yields_number(ctx, state, n.as.bin_op.right, known_numbers, self_name, param_numbers, depth);
            goto done;
        }

        if (op == static_cast<int>(BinaryOp::Or)) {
            uint32_t lop = n.as.bin_op.left;
            while (lop < ctx.nodes.size() && ctx.nodes[lop].type == NodeType::ParenExpression)
                lop = ctx.nodes[lop].as.paren_expr.expr;
            bool left_ok = yields_number(ctx, state, n.as.bin_op.left, known_numbers, self_name, param_numbers, depth);
            if (!left_ok && lop < ctx.nodes.size() && ctx.nodes[lop].type == NodeType::CallExpression) {
                //------------------ tonumber returns a number or nil, so `tonumber(x) or d` is always numeric unless the global is assigned
                uint32_t _ct = ctx.nodes[lop].as.call_expr.target;
                if (_ct < ctx.nodes.size() && ctx.nodes[_ct].type == NodeType::Identifier
                    && ctx.nodes[_ct].as.ident.is_global) {
                    std::string_view _cn(ctx.nodes[_ct].as.ident.name, ctx.nodes[_ct].as.ident.length);
                    left_ok = _cn == "tonumber" && state.assigned_targets.count(_cn) == 0;
                } else if (_ct < ctx.nodes.size() && ctx.nodes[_ct].type == NodeType::TableAccess) {
                    const auto &_ta = ctx.nodes[_ct].as.table_access;
                    if (_ta.table < ctx.nodes.size() && _ta.key < ctx.nodes.size()
                        && ctx.nodes[_ta.table].type == NodeType::Identifier && ctx.nodes[_ta.table].as.ident.is_global
                        && ctx.nodes[_ta.key].type == NodeType::String) {
                        std::string_view _mod(ctx.nodes[_ta.table].as.ident.name, ctx.nodes[_ta.table].as.ident.length);
                        std::string_view _key(ctx.nodes[_ta.key].as.string.text, ctx.nodes[_ta.key].as.string.length);
                        left_ok = _mod == "math" && _key == "tointeger" && builtin_field_ok(state, _mod, _key);
                    }
                }
            }
            if (left_ok
                && yields_number(ctx, state, n.as.bin_op.right, known_numbers, self_name, param_numbers, depth)) {
                result = true;
                goto done;
            }
            if (lop < ctx.nodes.size() && ctx.nodes[lop].type == NodeType::BinaryOp
                && ctx.nodes[lop].as.bin_op.op == static_cast<int>(BinaryOp::And)
                && yields_number(ctx, state, ctx.nodes[lop].as.bin_op.right, known_numbers, self_name, param_numbers, depth)
                && yields_number(ctx, state, n.as.bin_op.right, known_numbers, self_name, param_numbers, depth)) {
                result = true;
                goto done;
            }
        }
        result = false;
        goto done;
    }

    if (n.type == NodeType::TableAccess) {
        uint32_t tbl_idx = n.as.table_access.table;

        if (tbl_idx < ctx.nodes.size() && ctx.nodes[tbl_idx].type == NodeType::Identifier) {
            std::string_view tn(ctx.nodes[tbl_idx].as.ident.name, ctx.nodes[tbl_idx].as.ident.length);
            if (ctx.nodes[tbl_idx].as.ident.is_global && n.as.table_access.key < ctx.nodes.size()
                && ctx.nodes[n.as.table_access.key].type == NodeType::String) {
                std::string_view mk(
                    ctx.nodes[n.as.table_access.key].as.string.text, ctx.nodes[n.as.table_access.key].as.string.length);
                if (builtin_field_ok(state, tn, mk) && builtin_const_lookup(tn, mk)) {
                    result = true;
                    goto done;
                }
            }
            FieldKind _sfk = struct_field_kind(ctx, state, node_idx);
            if (_sfk == FieldKind::Int || _sfk == FieldKind::Double) {
                result = true;
                goto done;
            }
            if (state.pure_numeric_arrays.count(tn)) {

                result
                    = yields_number(ctx, state, n.as.table_access.key, known_numbers, self_name, param_numbers, depth);
                goto done;
            }

            auto fpit = state.pure_numeric_func_params.find(tn);
            if (fpit != state.pure_numeric_func_params.end()) {
                auto foi = state.node_func_owner.find(node_idx);
                if (foi != state.node_func_owner.end() && fpit->second.count(foi->second)) {
                    result = yields_number(
                        ctx, state, n.as.table_access.key, known_numbers, self_name, param_numbers, depth);
                    goto done;
                }
            }

            auto it = state.numeric_table_fields.find({ owner_of_node(state, node_idx), tn });
            if (it == state.numeric_table_fields.end()) {

                for (const auto &nd : ctx.nodes) {
                    if (nd.type != NodeType::LocalDecl)
                        continue;
                    for (uint32_t ii = 0; ii < nd.as.local_decl.ident_count; ++ii) {
                        uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident + ii];
                        if (ctx.nodes[idi].type != NodeType::Identifier)
                            continue;
                        if (std::string_view(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length) != tn)
                            continue;
                        uint32_t vi = (ii < nd.as.local_decl.value_count)
                            ? ctx.block_statements[nd.as.local_decl.first_value + ii]
                            : 0xFFFFFFFF;
                        if (vi != 0xFFFFFFFF && ctx.nodes[vi].type == NodeType::TableAccess) {
                            uint32_t src_tbl = ctx.nodes[vi].as.table_access.table;
                            if (ctx.nodes[src_tbl].type == NodeType::Identifier) {
                                std::string_view src_nm(
                                    ctx.nodes[src_tbl].as.ident.name, ctx.nodes[src_tbl].as.ident.length);
                                auto sit = state.numeric_table_fields.find({ owner_of_node(state, node_idx), src_nm });
                                if (sit != state.numeric_table_fields.end()) {
                                    if (ctx.nodes[n.as.table_access.key].type == NodeType::String) {
                                        std::string_view fn(ctx.nodes[n.as.table_access.key].as.string.text,
                                            ctx.nodes[n.as.table_access.key].as.string.length);
                                        if (sit->second.count(fn)) {
                                            result = true;
                                            goto done;
                                        }
                                    }
                                }
                            }
                        }
                        break;
                    }
                }
            } else {
                if (ctx.nodes[n.as.table_access.key].type == NodeType::String) {
                    std::string_view fn(ctx.nodes[n.as.table_access.key].as.string.text,
                        ctx.nodes[n.as.table_access.key].as.string.length);
                    if (it->second.count(fn)) {
                        result = true;
                        goto done;
                    }
                }
            }
        }

        if (tbl_idx < ctx.nodes.size() && ctx.nodes[tbl_idx].type == NodeType::TableAccess) {
            const auto &inner_acc = ctx.nodes[tbl_idx].as.table_access;
            if (ctx.nodes[inner_acc.table].type == NodeType::Identifier) {
                std::string_view tn(
                    ctx.nodes[inner_acc.table].as.ident.name, ctx.nodes[inner_acc.table].as.ident.length);
                auto it = state.numeric_table_fields.find({ owner_of_node(state, node_idx), tn });
                if (it != state.numeric_table_fields.end()) {
                    if (ctx.nodes[n.as.table_access.key].type == NodeType::String) {
                        std::string_view fn(ctx.nodes[n.as.table_access.key].as.string.text,
                            ctx.nodes[n.as.table_access.key].as.string.length);
                        if (it->second.count(fn)) {
                            result = true;
                            goto done;
                        }
                    }
                }
            }
        }

        result = false;
        goto done;
    }

    if (n.type == NodeType::CallExpression) {
        uint32_t tgt = n.as.call_expr.target;
        if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::TableAccess) {
            const auto &ta = ctx.nodes[tgt].as.table_access;
            if (ta.table < ctx.nodes.size() && ta.key < ctx.nodes.size()
                && ctx.nodes[ta.table].type == NodeType::Identifier && ctx.nodes[ta.table].as.ident.is_global
                && ctx.nodes[ta.key].type == NodeType::String) {
                std::string_view mod(ctx.nodes[ta.table].as.ident.name, ctx.nodes[ta.table].as.ident.length);
                std::string_view key(ctx.nodes[ta.key].as.string.text, ctx.nodes[ta.key].as.string.length);
                //------------------ direct module call proven numeric by the registry, under the static-lowering write guards
                if (builtin_field_ok(state, mod, key)) {
                    const BuiltinEntry *be = builtin_lookup(mod, key);
                    if (be && be->numeric) {
                        result = true;
                        goto done;
                    }
                }
            }
        }
        if (ctx.nodes[tgt].type == NodeType::Identifier && !ctx.nodes[tgt].as.ident.is_global) {
            std::string_view fname(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            if (state.native_return_funcs.count(fname)) {
                result = true;
                goto done;
            }
            if (state.numeric_builtin_aliases.count(std::string(fname))) {
                result = true;
                goto done;
            }
            if (!self_name.empty() && fname == self_name) {
                result = true;
                goto done;
            }
        }
        result = false;
        goto done;
    }

    if (n.type == NodeType::Identifier) {
        std::string_view name(n.as.ident.name, n.as.ident.length);
        if (!n.as.ident.is_global && state.numeric_locals.count(name)) {
            result = true;
            goto done;
        }
        if (n.as.ident.is_global && state.global_constants.count(name)) {
            result = true;
            goto done;
        }
        if (std::find(state.native_numbers.begin(), state.native_numbers.end(), name) != state.native_numbers.end()) {
            result = true;
            goto done;
        }
        if (known_numbers && known_numbers->count(name)) {
            result = true;
            goto done;
        }
        if (param_numbers && param_numbers->count(name)) {
            result = true;
            goto done;
        }
    }

    result = false;
done:
    --*depth;
    return result;
}

}

#endif
