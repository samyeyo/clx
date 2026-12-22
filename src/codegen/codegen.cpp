// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  codegen.cpp · C++ Code Generator           │
// └─────────────────────────────────────────────┘

#ifdef _WIN32
#define NOMINMAX
#endif
#include "codegen.h"
#include "helpers.h"
#include "../../include/clx.h"
#include "../optimizer/optimizer.h"
#include <algorithm>
#include <cstring>
#include <functional>
#include <iomanip>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace clx {

//------------------ numeric_result_expr: a value whose top-level operator can only yield a number
static bool numeric_result_expr(const ASTContext &ctx, uint32_t idx) {
    if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[idx];
    if (n.type == NodeType::Number || n.type == NodeType::Integer)
        return true;
    if (n.type == NodeType::ParenExpression)
        return numeric_result_expr(ctx, n.as.paren_expr.expr);
    if (n.type == NodeType::UnaryOp) {
        int op = n.as.unary_op.op;
        return op == static_cast<int>(UnaryOp::Minus) || op == static_cast<int>(UnaryOp::Len);
    }
    if (n.type == NodeType::BinaryOp) {
        int op = n.as.bin_op.op;
        return (op >= static_cast<int>(BinaryOp::Add) && op <= static_cast<int>(BinaryOp::Div))
            || (op >= static_cast<int>(BinaryOp::Mod) && op <= static_cast<int>(BinaryOp::Shr));
    }
    return false;
}

//------------------ block_reassign_matches: first assignment to name inside a block whose value is flagged
static bool block_reassign_matches(const ASTContext &ctx, std::string_view name, uint32_t block_idx,
    uint32_t exclude_value_node, const std::function<bool(uint32_t)> &is_bad) {
    auto walk_block = [&](auto &self, uint32_t bi) -> bool {
        if (bi == 0xFFFFFFFF || bi >= ctx.nodes.size())
            return false;
        const auto &block = ctx.nodes[bi];
        if (block.type != NodeType::Block)
            return false;
        for (uint32_t si = 0; si < block.as.block.count; ++si) {
            uint32_t stmt = ctx.block_statements[block.as.block.first_statement + si];
            if (stmt >= ctx.nodes.size())
                continue;
            const auto &sn = ctx.nodes[stmt];
            auto check_assign = [&](uint32_t target_idx, uint32_t value_idx) -> bool {
                if (target_idx >= ctx.nodes.size() || ctx.nodes[target_idx].type != NodeType::Identifier)
                    return false;
                std::string_view tn(ctx.nodes[target_idx].as.ident.name, ctx.nodes[target_idx].as.ident.length);
                if (tn != name)
                    return false;
                if (value_idx == exclude_value_node)
                    return false;
                return is_bad(value_idx);
            };
            if (sn.type == NodeType::Assignment) {
                for (uint32_t ti = 0; ti < sn.as.assign.target_count; ++ti) {
                    uint32_t tgt = ctx.block_statements[sn.as.assign.first_target + ti];
                    uint32_t val = (ti < sn.as.assign.value_count) ? ctx.block_statements[sn.as.assign.first_value + ti]
                                                                   : 0xFFFFFFFF;
                    if (check_assign(tgt, val))
                        return true;
                }
            }
            if (sn.type == NodeType::LocalDecl) {
                for (uint32_t ti = 0; ti < sn.as.local_decl.ident_count; ++ti) {
                    uint32_t tgt = ctx.block_statements[sn.as.local_decl.first_ident + ti];
                    uint32_t val = (ti < sn.as.local_decl.value_count)
                        ? ctx.block_statements[sn.as.local_decl.first_value + ti]
                        : 0xFFFFFFFF;
                    if (check_assign(tgt, val))
                        return true;
                }
            }
            auto recurse_block = [&](uint32_t bi2) { return self(self, bi2); };
            if (sn.type == NodeType::Block) {
                if (recurse_block(stmt))
                    return true;
            }
            if (sn.type == NodeType::WhileStatement) {
                if (recurse_block(sn.as.while_stmt.body_block))
                    return true;
            }
            if (sn.type == NodeType::RepeatStatement) {
                if (recurse_block(sn.as.repeat_stmt.body_block))
                    return true;
            }
            if (sn.type == NodeType::DoStatement) {
                if (recurse_block(sn.as.do_stmt.body_block))
                    return true;
            }
            if (sn.type == NodeType::ForStatement) {
                if (recurse_block(sn.as.for_stmt.body_block))
                    return true;
            }
            if (sn.type == NodeType::GenericForStatement) {
                if (recurse_block(sn.as.generic_for.body_block))
                    return true;
            }
            if (sn.type == NodeType::IfStatement) {
                if (recurse_block(sn.as.if_stmt.then_block))
                    return true;
                if (sn.as.if_stmt.else_block != 0xFFFFFFFF && recurse_block(sn.as.if_stmt.else_block))
                    return true;
            }
            if (sn.type == NodeType::FunctionDef) {
                if (sn.as.func_def.body_block != 0xFFFFFFFF && recurse_block(sn.as.func_def.body_block))
                    return true;
            }
        }
        return false;
    };
    return walk_block(walk_block, block_idx);
}

//------------------ var_reassigned_non_int: checks if a variable receives any non-integer value
bool CodeEmitter::var_reassigned_non_int(std::string_view name, uint32_t block_idx, uint32_t exclude_value_node) {
    return block_reassign_matches(ctx, name, block_idx, exclude_value_node,
        [&](uint32_t value_idx) { return !clx::is_purely_integer_expr(ctx, state, value_idx); });
}

//------------------ var_reassigned_non_number: checks if a variable receives a value that may be nil
bool CodeEmitter::var_reassigned_non_number(std::string_view name, uint32_t block_idx, uint32_t exclude_value_node) {
    return block_reassign_matches(ctx, name, block_idx, exclude_value_node, [&](uint32_t value_idx) {
        if (numeric_result_expr(ctx, value_idx))
            return false;
        return !yields_number(ctx, state, value_idx, nullptr, "");
    });
}

//------------------ CodeEmitter: constructor initializes output stream and binds analysis results
CodeEmitter::CodeEmitter(const ASTContext &context, const char *path, AnalysisState &analysis)
    : ctx(context)
    , output_path(path)
    , state(analysis) {
    out << std::setprecision(17);
}

//------------------ is_local: checks if variable is local in current scope
bool CodeEmitter::is_local(std::string_view name, bool &out_is_boxed) {
    std::string_view dummy;
    return is_local(name, out_is_boxed, dummy);
}

bool CodeEmitter::is_local(std::string_view name, bool &out_is_boxed, std::string_view &out_cpp_name) {
    for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
        if (it->name == name) {
            out_is_boxed = it->is_boxed;
            out_cpp_name = it->cpp_name.empty() ? it->name : std::string_view(it->cpp_name);
            return true;
        }
    }
    return false;
}

//------------------ name_shadows: sees an enclosing binding with the same name
bool CodeEmitter::name_shadows(std::string_view name) const {
    for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
        if (it->name == name)
            return true;
    }
    return false;
}

//------------------ int_flag_expr: C++ bool expression for the runtime integer subtype of an expression
std::string CodeEmitter::int_flag_expr(uint32_t expr_idx, int depth) {
    if (depth > 24 || expr_idx == 0xFFFFFFFF || expr_idx >= ctx.nodes.size())
        return "false";
    const auto &n = ctx.nodes[expr_idx];
    if (n.type == NodeType::Integer)
        return "true";
    if (n.type == NodeType::ParenExpression)
        return int_flag_expr(n.as.paren_expr.expr, depth + 1);
    if (n.type == NodeType::Identifier && !n.as.ident.is_global) {
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        bool boxed = false;
        std::string_view cpp;
        if (is_local(nm, boxed, cpp)) {
            for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                if (it->name == nm) {
                    if (it->is_int_counter || it->is_native_int)
                        return "true";
                    if (!it->has_intf)
                        return "false";
                    std::string cn = it->cpp_name.empty() ? std::string(nm) : it->cpp_name;
                    return "_intf_l_" + cn;
                }
            }
            return "false";
        }
        if (state.for_counter_names.count(nm))
            return "true";
        return "false";
    }
    if (n.type == NodeType::BinaryOp) {
        int bop = n.as.bin_op.op;
        //------------------ a bitwise result is an integer, but only exact when both operands are: keeps int_flag and int_value in step
        if (bop >= static_cast<int>(BinaryOp::BitAnd) && bop <= static_cast<int>(BinaryOp::Shr))
            return "(" + int_flag_expr(n.as.bin_op.left, depth + 1) + " && "
                + int_flag_expr(n.as.bin_op.right, depth + 1) + ")";
        bool int_op = (bop >= static_cast<int>(BinaryOp::Add) && bop <= static_cast<int>(BinaryOp::Mul))
            || bop == static_cast<int>(BinaryOp::FloorDiv) || bop == static_cast<int>(BinaryOp::Mod);
        if (!int_op)
            return "false";
        return "(" + int_flag_expr(n.as.bin_op.left, depth + 1) + " && " + int_flag_expr(n.as.bin_op.right, depth + 1)
            + ")";
    }
    if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Minus))
        return int_flag_expr(n.as.unary_op.expr, depth + 1);
    //------------------ math.maxinteger/mininteger are Int64, huge/pi are floats; a shadowing local `math` stays conservative
    if (n.type == NodeType::TableAccess) {
        uint32_t tbl_idx = n.as.table_access.table;
        uint32_t key_idx = n.as.table_access.key;
        if (tbl_idx < ctx.nodes.size() && key_idx < ctx.nodes.size()) {
            const auto &tn = ctx.nodes[tbl_idx];
            if (tn.type == NodeType::Identifier && !tn.as.ident.is_global) {
                std::string_view an(tn.as.ident.name, tn.as.ident.length);
                if (state.int_numeric_arrays.count(an) && is_purely_integer_expr(ctx, state, key_idx)) {
                    //------------------ keep the flag in step with int_value_expr: an unrenderable key must not claim an exact value
                    bool kok = false;
                    int_value_expr(key_idx, 1, &kok);
                    if (kok)
                        return "true";
                }
            }
        }
        if (tbl_idx < ctx.nodes.size() && key_idx < ctx.nodes.size() && ctx.nodes[tbl_idx].type == NodeType::Identifier
            && ctx.nodes[tbl_idx].as.ident.is_global && ctx.nodes[key_idx].type == NodeType::String) {
            std::string_view tn(ctx.nodes[tbl_idx].as.ident.name, ctx.nodes[tbl_idx].as.ident.length);
            std::string_view mk(ctx.nodes[key_idx].as.string.text, ctx.nodes[key_idx].as.string.length);
            if (tn == "math" && (mk == "maxinteger" || mk == "mininteger"))
                return "true";
        }
    }
    return "false";
}

//------------------ fast_call_box_flag: C++ bool expression AND-ing each masked parameter's runtime

std::string CodeEmitter::fast_call_box_flag(std::string_view fname, uint32_t first_arg, uint32_t arg_count) {
    uint32_t mask = state.int_preserving_masks.at(fname);
    size_t total_params = state.func_param_counts.count(fname) ? state.func_param_counts.at(fname) : arg_count;
    if (mask == 0)
        return "false";
    std::string r = "(";
    bool any = false;
    for (size_t p = 0; p < total_params && p < 32; ++p) {
        if (!(mask & (1u << p)))
            continue;
        std::string f;
        if (p < arg_count) {
            f = int_flag_expr(ctx.block_statements[first_arg + p], 1);
        } else {
            f = "false";
        }
        r += (any ? " && " : "") + f;
        any = true;
    }
    r += any ? ")" : "false)";
    return r;
}

//------------------ int_value_expr: C++ int64 expression for the exact integer value of an expression

std::string CodeEmitter::int_value_expr(uint32_t expr_idx, int depth, bool *ok) {
    if (ok)
        *ok = false;
    if (depth > 24 || expr_idx == 0xFFFFFFFF || expr_idx >= ctx.nodes.size())
        return "0";
    const auto &n = ctx.nodes[expr_idx];
    if (n.type == NodeType::Integer) {
        if (ok)
            *ok = true;
        return "static_cast<int64_t>(" + std::to_string(n.as.integer.val) + ")";
    }
    if (n.type == NodeType::ParenExpression)
        return int_value_expr(n.as.paren_expr.expr, depth + 1, ok);
    if (n.type == NodeType::Identifier && !n.as.ident.is_global) {
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        bool boxed = false;
        std::string_view cpp;
        if (is_local(nm, boxed, cpp)) {
            for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                if (it->name == nm) {
                    std::string cn = it->cpp_name.empty() ? std::string(nm) : it->cpp_name;
                    if (it->is_int_counter || it->is_native_int) {
                        if (ok)
                            *ok = true;
                        if (boxed)
                            return "(*l_" + cn + ").as_integer()";
                        return "static_cast<int64_t>(l_" + cn + ")";
                    }
                    if (it->has_intf) {
                        if (ok)
                            *ok = true;
                        return "_ii_l_" + cn;
                    }
                    return "0";
                }
            }
            return "0";
        }
        if (state.for_counter_names.count(nm)) {
            if (ok)
                *ok = true;
            return "static_cast<int64_t>(l_" + std::string(nm) + ")";
        }
        return "0";
    }
    if (n.type == NodeType::BinaryOp) {
        int bop = n.as.bin_op.op;
        const char *fn = bop == static_cast<int>(BinaryOp::Add) ? "clx::int_add"
            : bop == static_cast<int>(BinaryOp::Sub)            ? "clx::int_sub"
            : bop == static_cast<int>(BinaryOp::Mul)            ? "clx::int_mul"
            : bop == static_cast<int>(BinaryOp::FloorDiv)       ? "clx::int_floor_div"
            : bop == static_cast<int>(BinaryOp::Mod)            ? "clx::int_floor_mod"
            : bop == static_cast<int>(BinaryOp::BitAnd)         ? "clx::int_band"
            : bop == static_cast<int>(BinaryOp::BitOr)          ? "clx::int_bor"
            : bop == static_cast<int>(BinaryOp::BitXor)         ? "clx::int_bxor"
            : bop == static_cast<int>(BinaryOp::Shl)            ? "clx::shiftl_int"
            : bop == static_cast<int>(BinaryOp::Shr)            ? "clx::shr_int"
                                                                : nullptr;
        if (!fn)
            return "0";
        bool lok = false;
        bool rok = false;
        std::string lv = int_value_expr(n.as.bin_op.left, depth + 1, &lok);
        std::string rv = int_value_expr(n.as.bin_op.right, depth + 1, &rok);
        if (!lok || !rok)
            return "0";
        if (ok)
            *ok = true;
        bool takes_l = bop == static_cast<int>(BinaryOp::FloorDiv) || bop == static_cast<int>(BinaryOp::Mod);
        return std::string(fn) + (takes_l ? "(L, " : "(") + lv + ", " + rv + ")";
    }
    if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Minus)) {
        bool kok = false;
        std::string kv = int_value_expr(n.as.unary_op.expr, depth + 1, &kok);
        if (!kok)
            return "0";
        if (ok)
            *ok = true;
        return "clx::int_neg(" + kv + ")";
    }
    //------------------ math.maxinteger/mininteger shadows (mirrors the int_flag_expr case above).
    if (n.type == NodeType::TableAccess) {
        uint32_t tbl_idx = n.as.table_access.table;
        uint32_t key_idx = n.as.table_access.key;
        if (tbl_idx < ctx.nodes.size() && key_idx < ctx.nodes.size()) {
            const auto &tn = ctx.nodes[tbl_idx];
            if (tn.type == NodeType::Identifier && !tn.as.ident.is_global) {
                std::string_view an(tn.as.ident.name, tn.as.ident.length);
                if (state.int_numeric_arrays.count(an) && is_purely_integer_expr(ctx, state, key_idx)) {
                    bool kok = false;
                    std::string kv = int_value_expr(key_idx, depth + 1, &kok);
                    if (kok) {
                        if (ok)
                            *ok = true;
                        std::string ln = "l_" + std::string(an);
                        if (int_flag_expr(key_idx, 0) == "true")
                            return ln + "[clx::pure_array_index_i(L, " + kv + ", " + ln + ".size())]";
                        return ln + "[clx::pure_array_index(L, static_cast<double>(" + kv + "), " + ln + ".size())]";
                    }
                }
            }
        }
        if (tbl_idx < ctx.nodes.size() && key_idx < ctx.nodes.size() && ctx.nodes[tbl_idx].type == NodeType::Identifier
            && ctx.nodes[tbl_idx].as.ident.is_global && ctx.nodes[key_idx].type == NodeType::String) {
            std::string_view tn(ctx.nodes[tbl_idx].as.ident.name, ctx.nodes[tbl_idx].as.ident.length);
            std::string_view mk(ctx.nodes[key_idx].as.string.text, ctx.nodes[key_idx].as.string.length);
            if (tn == "math" && mk == "maxinteger") {
                if (ok)
                    *ok = true;
                return "INT64_MAX";
            }
            if (tn == "math" && mk == "mininteger") {
                if (ok)
                    *ok = true;
                return "INT64_MIN";
            }
        }
    }
    if (n.type == NodeType::CallExpression) {
        uint32_t tgt = n.as.call_expr.target;
        if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier || ctx.nodes[tgt].as.ident.is_global)
            return "0";
        std::string_view callee(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
        if (!state.int_preserving_masks.count(callee))
            return "0";

        uint32_t mask = state.int_preserving_masks.at(callee);
        size_t total_params
            = state.func_param_counts.count(callee) ? state.func_param_counts.at(callee) : n.as.call_expr.arg_count;
        std::string r = "(";
        bool any = false;
        for (size_t p = 0; p < total_params && p < 32; ++p) {
            if (!(mask & (1u << p)))
                continue;
            if (p < n.as.call_expr.arg_count) {
                uint32_t a_idx = ctx.block_statements[n.as.call_expr.first_arg + p];
                if (ctx.nodes[a_idx].type == NodeType::Identifier && !ctx.nodes[a_idx].as.ident.is_global) {
                    bool aok = false;
                    std::string f = int_value_expr(a_idx, 1, &aok);
                    if (!aok)
                        return "0";
                    r += (any ? " && " : "") + f;
                    any = true;
                    continue;
                }
            }
            return "0";
        }
        if (!any)
            return "0";
        if (ok)
            *ok = true;
        return r + ")";
    }
    return "0";
}

//------------------ int_shadow_expr: exact int64 shadow value, guarded only when evaluating it can trap on stale shadows
std::string CodeEmitter::int_shadow_expr(uint32_t expr_idx, const std::string &flag_expr) {
    bool can_trap = false;
    std::function<void(uint32_t, int)> scan = [&](uint32_t idx, int depth) {
        if (can_trap || depth > 24 || idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
            return;
        const auto &n = ctx.nodes[idx];
        if (n.type == NodeType::ParenExpression) {
            scan(n.as.paren_expr.expr, depth + 1);
        } else if (n.type == NodeType::BinaryOp) {
            int bop = n.as.bin_op.op;
            if (bop == static_cast<int>(BinaryOp::FloorDiv) || bop == static_cast<int>(BinaryOp::Mod)) {
                can_trap = true;
                return;
            }
            scan(n.as.bin_op.left, depth + 1);
            scan(n.as.bin_op.right, depth + 1);
        } else if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Minus)) {
            scan(n.as.unary_op.expr, depth + 1);
        } else if (n.type == NodeType::TableAccess) {
            uint32_t tbl_idx = n.as.table_access.table;
            if (tbl_idx < ctx.nodes.size() && ctx.nodes[tbl_idx].type == NodeType::Identifier
                && !ctx.nodes[tbl_idx].as.ident.is_global) {
                std::string_view an(ctx.nodes[tbl_idx].as.ident.name, ctx.nodes[tbl_idx].as.ident.length);
                if (state.int_numeric_arrays.count(an))
                    can_trap = true;
            }
        }
    };
    scan(expr_idx, 0);
    std::string val = "(int64_t)(" + int_value_expr(expr_idx, 1) + ")";
    if (!can_trap)
        return val;
    return flag_expr + " ? " + val + " : 0";
}

//------------------ numeric_key_expr: preserves the Int64 subtype of a numeric key, else key_of's float view
std::string CodeEmitter::numeric_key_expr(uint32_t key_idx, std::string_view kd) {
    bool ok = false;
    std::string iv = int_value_expr(key_idx, 0, &ok);
    if (!ok)
        return "clx::key_of(" + std::string(kd) + ")";
    if (is_purely_integer_expr(ctx, state, key_idx))
        return "clx::LValue(" + iv + ")";
    std::string ifl = int_flag_expr(key_idx, 0);
    if (ifl != "false")
        return "clx::key_of_native(" + std::string(kd) + ", " + ifl + ", " + iv + ")";
    return "clx::key_of(" + std::string(kd) + ")";
}

//------------------ int_key_expr: exact int64 text for a key known to be an integer, or an empty string. A local with a runtime int flag is not known to be an integer: its int shadow is 0 when the flag is off, so only a key whose flag is statically true may index a slot directly.
std::string CodeEmitter::int_key_expr(uint32_t key_idx) {
    if (int_flag_expr(key_idx, 0) != "true" && !clx::is_purely_integer_expr(ctx, state, key_idx))
        return std::string();
    bool ok = false;
    std::string iv = int_value_expr(key_idx, 0, &ok);
    return ok ? iv : std::string();
}

//------------------ emit_pure_array_index: emit the 1-based index expression for a promoted numeric array read
void CodeEmitter::emit_pure_array_index(std::string_view table_name, uint32_t key_idx) {
    std::string iv = int_key_expr(key_idx);
    if (!iv.empty()) {
        out << "clx::pure_array_index_i(L, " << iv << ", l_" << table_name << ".size())";
        return;
    }
    out << "clx::pure_array_index(L, static_cast<double>(";
    emit_native(key_idx);
    out << "), l_" << table_name << ".size())";
}

//------------------ emit_pure_array_write_index: emit the 0-based index expression for a promoted numeric array write
void CodeEmitter::emit_pure_array_write_index(uint32_t key_idx) {
    std::string iv = int_key_expr(key_idx);
    if (!iv.empty()) {
        out << "clx::pure_array_write_index_i(L, " << iv << ")";
        return;
    }
    out << "clx::pure_array_write_index(L, static_cast<double>(";
    emit_native(key_idx);
    out << "))";
}

//------------------ unboxed_arg_ok: argument whose double, int-flag and int-shadow are exact without boxing
bool CodeEmitter::unboxed_arg_ok(uint32_t arg_idx, int depth) {
    if (depth > 24 || arg_idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[arg_idx];
    if (n.type == NodeType::Number || n.type == NodeType::Integer)
        return true;
    if (n.type == NodeType::ParenExpression)
        return unboxed_arg_ok(n.as.paren_expr.expr, depth + 1);
    if (n.type == NodeType::Identifier && !n.as.ident.is_global) {
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        if (state.for_counter_names.count(nm))
            return true;
        bool boxed = false;
        std::string_view cpp;
        if (!is_local(nm, boxed, cpp))
            return false;
        if (boxed)
            return false;
        for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
            if (it->name == nm)
                return (it->is_int_counter || (it->has_intf && it->has_ii)) ? true : false;
        }
        return false;
    }
    if (n.type == NodeType::BinaryOp) {
        int op = n.as.bin_op.op;
        bool ok = op == static_cast<int>(BinaryOp::Add) || op == static_cast<int>(BinaryOp::Sub)
            || op == static_cast<int>(BinaryOp::Mul) || op == static_cast<int>(BinaryOp::Div)
            || op == static_cast<int>(BinaryOp::Pow) || op == static_cast<int>(BinaryOp::FloorDiv)
            || op == static_cast<int>(BinaryOp::Mod);
        if (!ok)
            return false;
        return unboxed_arg_ok(n.as.bin_op.left, depth + 1) && unboxed_arg_ok(n.as.bin_op.right, depth + 1);
    }
    if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Minus))
        return unboxed_arg_ok(n.as.unary_op.expr, depth + 1);
    return false;
}

//------------------ list_has_close_guard: whether a statement list holds a to-be-closed local or a generic-for state
static bool list_has_close_guard(const ASTContext &ctx, uint32_t block_idx) {
    if (block_idx == 0xFFFFFFFF || block_idx >= ctx.nodes.size())
        return false;
    const ASTNode &blk = ctx.nodes[block_idx];
    if (blk.type != NodeType::Block)
        return false;
    for (uint32_t i = 0; i < blk.as.block.count; ++i) {
        uint32_t si = ctx.block_statements[blk.as.block.first_statement + i];
        if (si >= ctx.nodes.size())
            continue;
        const ASTNode &st = ctx.nodes[si];
        if (st.type == NodeType::LocalDecl) {
            for (uint32_t k = 0; k < st.as.local_decl.ident_count; ++k) {
                uint32_t ii = ctx.block_statements[st.as.local_decl.first_ident + k];
                if (ii < ctx.nodes.size() && ctx.nodes[ii].type == NodeType::Identifier
                    && ctx.nodes[ii].as.ident.attr == Attribute::Close)
                    return true;
            }
            continue;
        }
        if (st.type == NodeType::GlobalDeclStatement) {
            if (st.as.global_decl.attr == Attribute::Close)
                return true;
            continue;
        }
        uint32_t inner = 0xFFFFFFFF;
        switch (st.type) {
        case NodeType::GenericForStatement:
            return true;
        case NodeType::IfStatement:
            if (list_has_close_guard(ctx, st.as.if_stmt.then_block)
                || list_has_close_guard(ctx, st.as.if_stmt.else_block))
                return true;
            continue;
        case NodeType::WhileStatement:
            inner = st.as.while_stmt.body_block;
            break;
        case NodeType::RepeatStatement:
            inner = st.as.repeat_stmt.body_block;
            break;
        case NodeType::ForStatement:
            inner = st.as.for_stmt.body_block;
            break;
        case NodeType::DoStatement:
            inner = st.as.do_stmt.body_block;
            break;
        default:
            continue;
        }
        if (list_has_close_guard(ctx, inner))
            return true;
    }
    return false;
}

//------------------ func_has_close_guard: memoised guard check for the function body now being emitted
bool CodeEmitter::func_has_close_guard() {
    uint32_t body = state.current_func_body;
    auto it = close_guard_funcs.find(body);
    if (it != close_guard_funcs.end())
        return it->second;
    bool has = list_has_close_guard(ctx, body);
    close_guard_funcs.emplace(body, has);
    return has;
}

//------------------ emit_call_site: interns a (line, flags) descriptor and returns its table address
std::string CodeEmitter::emit_call_site(int line, bool is_method, bool name_short, bool is_tail) {
    uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(line)) << 3) | (is_method ? 1u : 0u)
        | (name_short ? 2u : 0u) | (is_tail ? 4u : 0u);
    auto it = call_site_ids.find(key);
    uint32_t id;
    if (it != call_site_ids.end()) {
        id = it->second;
    } else {
        id = static_cast<uint32_t>(call_sites.size());
        call_sites.push_back({ line, is_method, name_short, is_tail });
        call_site_ids.emplace(key, id);
    }
    return "&_sites[" + std::to_string(id) + "]";
}

//------------------ call_site_table: the interned CallSite array shared by every site in this TU
std::string CodeEmitter::call_site_table() {
    if (call_sites.empty())
        return std::string();
    std::string t = "static constexpr clx::CallSite _sites[" + std::to_string(call_sites.size()) + "] = {\n";
    for (const auto &s : call_sites) {
        t += "    { \"" + ctx.filename + "\", " + std::to_string(s.line) + ", " + (s.is_method ? "true" : "false")
            + ", " + (s.name_short ? "true" : "false") + ", " + (s.is_tail ? "true" : "false") + " },\n";
    }
    t += "};\n\n";
    return t;
}

//------------------ emit: generates C++ code for the AST rooted at root_node
void CodeEmitter::emit(uint32_t root_node, std::string_view module_name, bool c_linkage)
{
    call_sites.clear();
    call_site_ids.clear();
    close_guard_funcs.clear();
    state.native_numbers.clear();
    state.string_pool.clear();
    state.table_presize.clear();
    state.global_constants.clear();
    state.bce_safe_nodes.clear();
    state.direct_callables.clear();
    state.fast_callables.clear();
    state.native_return_funcs.clear();
    state.int_returning_funcs.clear();
    state.int_typed_locals.clear();
    state.table_typed_locals.clear();
    state.func_param_counts.clear();
    state.param_numbers.clear();
    state.param_names.clear();
    state.func_param_native.clear();
    state.func_param_body.clear();
    state.fast_body_funcs.clear();
    state.fast_call_sites.clear();
    state.slow_call_funcs.clear();
    state.generic_body_func = 0xFFFFFFFF;
    state.reassigned_vars.clear();
    state.constant_upvalues.clear();
    state.const_snapshot_cells.clear();
    state.string_builders.clear();
    state.global_string_builders.clear();
    state.module_string_builders.clear();
    state.goto_targets.clear();
    state.hoisted_locals.clear();
    state.pure_numeric_arrays.clear();
    state.numeric_table_fields.clear();
    state.struct_locals.clear();
    state.struct_proven_reads.clear();
    state.struct_shapes.clear();
    state.native_integers.clear();
    state.emit_raw_lambda = false;
    state.emit_fast_lambda = false;
    state.in_fast_function = false;
    state.in_function_def = false;
    state.in_native_impl = false;
    state.current_fast_func = "";
    state.current_native_func = "";
    state.native_emitted.clear();
    state.native_dbl_emitted.clear();
    state.multi_emitted.clear();
    state.emit_dbl_impl = false;
    state.in_dbl_impl = false;
    state.emit_multi_impl = false;
    state.in_multi_impl = false;
    state.current_multi_count = 0;
    state.current_multi_func = "";
    state.hoisted_tables.clear();
    state.ref_capture.clear();
    state.raw_lambda_cell.clear();
    state.holder_cell_callables.clear();

    Optimizer(ctx, state).run(ctx, root_node);

    std::set<std::string_view> captured_decl_names;
    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        const auto &nd = ctx.nodes[i];
        if (nd.type == NodeType::LocalDecl) {
            for (uint32_t ii = 0; ii < nd.as.local_decl.ident_count; ++ii) {
                uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident + ii];
                if (ctx.nodes[idi].type == NodeType::Identifier && ctx.nodes[idi].as.ident.is_captured) {
                    captured_decl_names.insert(
                        std::string_view(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length));
                }
            }
        } else if (nd.type == NodeType::FunctionDef) {
            for (uint32_t pi = 0; pi < nd.as.func_def.param_count; ++pi) {
                uint32_t pidx = ctx.block_statements[nd.as.func_def.first_param + pi];
                if (ctx.nodes[pidx].type == NodeType::Identifier && ctx.nodes[pidx].as.ident.is_captured) {
                    captured_decl_names.insert(
                        std::string_view(ctx.nodes[pidx].as.ident.name, ctx.nodes[pidx].as.ident.length));
                }
            }
            if (nd.as.func_def.named_vararg_ident != 0xFFFFFFFF) {
                uint32_t vidx = nd.as.func_def.named_vararg_ident;
                if (ctx.nodes[vidx].type == NodeType::Identifier && ctx.nodes[vidx].as.ident.is_captured) {
                    captured_decl_names.insert(
                        std::string_view(ctx.nodes[vidx].as.ident.name, ctx.nodes[vidx].as.ident.length));
                }
            }
        } else if (nd.type == NodeType::ForStatement) {
            uint32_t vidx = nd.as.for_stmt.var_ident;
            if (vidx < ctx.nodes.size() && ctx.nodes[vidx].type == NodeType::Identifier
                && ctx.nodes[vidx].as.ident.is_captured) {
                captured_decl_names.insert(
                    std::string_view(ctx.nodes[vidx].as.ident.name, ctx.nodes[vidx].as.ident.length));
            }
        } else if (nd.type == NodeType::GenericForStatement) {
            for (uint32_t vi = 0; vi < nd.as.generic_for.var_count; ++vi) {
                uint32_t vidx = ctx.block_statements[nd.as.generic_for.first_var + vi];
                if (vidx < ctx.nodes.size() && ctx.nodes[vidx].type == NodeType::Identifier
                    && ctx.nodes[vidx].as.ident.is_captured) {
                    captured_decl_names.insert(
                        std::string_view(ctx.nodes[vidx].as.ident.name, ctx.nodes[vidx].as.ident.length));
                }
            }
        }
    }

    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        const auto &node = ctx.nodes[i];
        bool is_module_level = false;
        if (root_node < ctx.nodes.size() && ctx.nodes[root_node].type == NodeType::Block) {
            const auto &rb = ctx.nodes[root_node].as.block;
            for (uint32_t j = 0; j < rb.count; ++j) {
                if (ctx.block_statements[rb.first_statement + j] == i) {
                    is_module_level = true;
                    break;
                }
            }
        }
        if (node.type == NodeType::Assignment && node.as.assign.target_count == 1 && node.as.assign.value_count == 1) {
            uint32_t t_idx = ctx.block_statements[node.as.assign.first_target];
            uint32_t v_idx = ctx.block_statements[node.as.assign.first_value];
            if (ctx.nodes[t_idx].type == NodeType::Identifier) {
                std::string_view name(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                const auto &v_node = ctx.nodes[v_idx];
                if (v_node.type == NodeType::BinaryOp && v_node.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {

                    std::vector<uint32_t> ops;
                    std::vector<uint32_t> ws;
                    ws.push_back(v_idx);
                    while (!ws.empty()) {
                        uint32_t cur = ws.back();
                        ws.pop_back();
                        const auto &cn = ctx.nodes[cur];
                        if (cn.type == NodeType::BinaryOp && cn.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {
                            ws.push_back(cn.as.bin_op.right);
                            ws.push_back(cn.as.bin_op.left);
                        } else {
                            ops.push_back(cur);
                        }
                    }
                    if (!ops.empty() && ctx.nodes[ops[0]].type == NodeType::Identifier) {
                        std::string_view fn(ctx.nodes[ops[0]].as.ident.name, ctx.nodes[ops[0]].as.ident.length);
                        if (fn == name && !captured_decl_names.count(name)) {
                            state.string_builders.insert(name);
                            if (ctx.nodes[t_idx].as.ident.is_global) {
                                state.global_string_builders.insert(name);
                            } else if (is_module_level) {
                                state.module_string_builders.insert(name);
                            }
                        }
                    }
                }
            }
        }
    }

    {
        std::set<std::string_view> concat_idents;
        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            const auto &node = ctx.nodes[i];
            if (node.type != NodeType::BinaryOp || node.as.bin_op.op != 13)
                continue;
            std::vector<uint32_t> ws;
            std::vector<uint32_t> ops;
            ws.push_back(i);
            while (!ws.empty()) {
                uint32_t cur = ws.back();
                ws.pop_back();
                const auto &cn = ctx.nodes[cur];
                if (cn.type == NodeType::BinaryOp && cn.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {
                    ws.push_back(cn.as.bin_op.right);
                    ws.push_back(cn.as.bin_op.left);
                } else {
                    ops.push_back(cur);
                }
            }
            for (auto op : ops) {
                if (ctx.nodes[op].type == NodeType::Identifier && !ctx.nodes[op].as.ident.is_global) {
                    std::string_view nm(ctx.nodes[op].as.ident.name, ctx.nodes[op].as.ident.length);
                    concat_idents.insert(nm);
                }
            }
        }
        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            const auto &node = ctx.nodes[i];
            if (node.type != NodeType::LocalDecl)
                continue;
            bool is_module_level = false;
            if (root_node < ctx.nodes.size() && ctx.nodes[root_node].type == NodeType::Block) {
                const auto &rb = ctx.nodes[root_node].as.block;
                for (uint32_t j = 0; j < rb.count; ++j) {
                    if (ctx.block_statements[rb.first_statement + j] == i) {
                        is_module_level = true;
                        break;
                    }
                }
            }
            if (!is_module_level)
                continue;
            for (uint32_t ii = 0; ii < node.as.local_decl.ident_count; ++ii) {
                uint32_t idi = ctx.block_statements[node.as.local_decl.first_ident + ii];
                if (ctx.nodes[idi].type != NodeType::Identifier)
                    continue;
                std::string_view nm(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
                if (concat_idents.count(nm) && !ctx.nodes[idi].as.ident.is_captured) {
                    state.string_builders.insert(nm);
                    state.module_string_builders.insert(nm);
                }
            }
        }
    }

    out << "#include <clx.h>\n";
    out << "#include <atomic>\n\n";

    if (!ctx.extern_blocks.empty()) {
        for (const auto &block : ctx.extern_blocks) {
            out << "#line " << block.line << " \"" << ctx.filename << "\"\n";
            out << block.code;
            if (block.code.empty() || block.code.back() != '\n')
                out << "\n";
            out << "#line 1 \"" << output_path << "\"\n\n";
        }
    }

    size_t site_table_pos = out.str().size();

    if (!state.string_pool.empty()) {
        out << "static clx::LValue cstr_[" << state.string_pool.size() << "];\n";
    }
    out << "static inline clx::LValue clx_gettable_safe(clx::LValue val) { return val; }\n";
    {
        bool need2 = false, need3 = false, need4 = false;
        for (const auto &kv : state.multi_native_return_counts) {
            if (kv.second == 2)
                need2 = true;
            else if (kv.second == 3)
                need3 = true;
            else if (kv.second == 4)
                need4 = true;
        }
        if (need2)
            out << "struct ClxTup2 { double v0; double v1; };\n";
        if (need3)
            out << "struct ClxTup3 { double v0; double v1; double v2; };\n";
        if (need4)
            out << "struct ClxTup4 { double v0; double v1; double v2; double v3; };\n";
        if (need2 || need3 || need4)
            out << "\n";
    }

    if (!state.struct_shapes.empty())
        out << "namespace {\n";
    for (const auto &_sskv : state.struct_shapes) {
        const StructShape &_ss = _sskv.second;
        out << "struct " << _ss.name << " {";
        for (size_t _si = 0; _si < _ss.fields.size(); ++_si) {
            if (_ss.kinds[_si] == FieldKind::Int)
                out << " int64_t " << _ss.fields[_si] << ";";
            else if (_ss.kinds[_si] == FieldKind::Double)
                out << " double " << _ss.fields[_si] << ";";
            else
                out << " const clx::LValue* " << _ss.fields[_si] << ";";
            if (_ss.late[_si])
                out << " bool has_" << _ss.fields[_si] << ";";
        }
        out << " };\n";
    }
    if (!state.struct_shapes.empty())
        out << "} // namespace\n\n";

    for (const auto &_sakv : state.struct_arrays) {
        const StructArray &_sa = _sakv.second;
        out << "static " << _sa.shape_name << " " << _sa.cpp_name << "[" << _sa.length << "];\n";
    }
    if (!state.struct_arrays.empty())
        out << "\n";

    std::string cstr_adopt;
    if (!state.string_pool.empty()) {
        size_t n = state.string_pool.size();
        size_t cap = 64;
        while (cap < n * 2 + 1)
            cap *= 2;

        std::vector<uint8_t> occupied(cap, 0);
        std::vector<size_t> slot_assignments(n);
        std::vector<size_t> offsets(n);
        std::vector<uint64_t> hashes(n);
        size_t mask = cap - 1;
        size_t blob_size = 0;

        for (size_t i = 0; i < n; ++i) {
            std::string decoded(state.string_pool[i]);
            uint64_t h = (decoded.length() <= 8) ? swar_hash_8(decoded.data(), decoded.length())
                                                 : wyhash_str(decoded.data(), decoded.length());
            hashes[i] = h;
            size_t idx = h & mask;
            while (occupied[idx])
                idx = (idx + 1) & mask;
            occupied[idx] = 1;
            slot_assignments[i] = idx;
            offsets[i] = blob_size;
            blob_size += (16 + decoded.size() + 1 + 15) & ~size_t(15);
        }

        //------------------ string image: 16-byte header plus bytes per literal, laid out exactly as make_slot does
        std::vector<unsigned char> blob(blob_size, 0);
        for (size_t i = 0; i < n; ++i) {
            std::string decoded(state.string_pool[i]);
            uint64_t h = hashes[i];
            uint32_t len = static_cast<uint32_t>(decoded.size());
            size_t off = offsets[i];
            for (size_t b = 0; b < 4; ++b) {
                blob[off + b] = static_cast<unsigned char>((h >> (8 * b)) & 0xFF);
                blob[off + 8 + b] = static_cast<unsigned char>((len >> (8 * b)) & 0xFF);
            }
            blob[off + 4] = static_cast<unsigned char>(CLX_STRING_MARK_STATIC);
            for (size_t b = 0; b < decoded.size(); ++b)
                blob[off + 16 + b] = static_cast<unsigned char>(decoded[b]);
        }

        out << "alignas(16) static char _cstr_blob[] =\n";
        std::string lit_line;
        for (size_t b = 0; b + 1 < blob_size; ++b) {
            unsigned char c = blob[b];
            if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') {
                lit_line += static_cast<char>(c);
            } else {
                char esc[5] = { '\\', static_cast<char>('0' + ((c >> 6) & 7)), static_cast<char>('0' + ((c >> 3) & 7)),
                    static_cast<char>('0' + (c & 7)), 0 };
                lit_line += esc;
            }
            if (lit_line.size() >= 300) {
                out << "    \"" << lit_line << "\"\n";
                lit_line.clear();
            }
        }
        if (!lit_line.empty())
            out << "    \"" << lit_line << "\"\n";
        out << "    ;\n";

        std::vector<size_t> slot_offsets(cap, 0);
        for (size_t i = 0; i < n; ++i)
            slot_offsets[slot_assignments[i]] = offsets[i] + 16;
        out << "static const clx::StringPool::Slot _cstr_slots[" << cap << "] = {\n";
        for (size_t s = 0; s < cap; ++s) {
            if (slot_offsets[s] == 0)
                out << "    {nullptr},\n";
            else
                out << "    { _cstr_blob + " << slot_offsets[s] << " },\n";
        }
        out << "};\n";

        cstr_adopt = "    L->string_pool.adopt(_cstr_slots, " + std::to_string(cap) + ", " + std::to_string(n) + ");\n";
        for (size_t i = 0; i < n; ++i)
            cstr_adopt += "    cstr_[" + std::to_string(i) + "] = clx::LValue(_cstr_blob + "
                + std::to_string(offsets[i] + 16) + ");\n";
    }

    if (c_linkage) {
        out << "extern \"C\" CLX_API int clx_module_abi(void) { return 1; }\n\n";
        out << "extern \"C\" ";
    }
    out << "CLX_API clx::LValue luaopen_" << module_name << "(clx::LState* L) {\n";
    out << "    clx::Frame<16> _fr(L);\n";
    out << "    clx::LValue _ENV(clx::ValueType::Table, L->_G);\n";
    out << "    static constexpr clx::CallSite _module_site = { \"" << ctx.filename << "\", 0, false, false };\n";
    out << "    L->current_site = &_module_site;\n";

    for (const auto &sb_name : state.global_string_builders) {
        out << "    clx::StringBuilder sb_" << sb_name << ";\n";
    }
    for (const auto &sb_name : state.module_string_builders) {
        out << "    clx::StringBuilder sb_" << sb_name << ";\n";
    }

    out << cstr_adopt;
    for (const auto &block : ctx.extern_blocks) {
        if (block.is_local)
            continue;
        for (const auto &name : block.names)
            out << "    clx::set_function(L, _ENV, \"" << name << "\", " << name << ");\n";
    }

    if (!ctx.nodes.empty()) {
        state.current_func_body = root_node;
        emit_node(root_node);
    }
    out << "    return clx::LValue();\n";
    out << "}\n";

    std::string generated = out.str();
    std::string table = call_site_table();
    if (!table.empty())
        generated.insert(site_table_pos, table);
    std::ofstream fout(output_path, std::ios::binary | std::ios::trunc);
    fout << generated;
}

//------------------ emit_node: dispatches a single AST node to its emitXxx method
void CodeEmitter::emit_node(uint32_t node_idx) {
    if (node_idx >= ctx.nodes.size())
        return;
    const ASTNode &node = ctx.nodes[node_idx];

    switch (node.type) {
    case NodeType::IntrinsicCall:
        emitIntrinsicCall(node, node_idx);
        break;
    case NodeType::ExternFunction:
        emitExternFunction(node, node_idx);
        break;
    case NodeType::CallExpression:
        emitCallExpression(node, node_idx);
        break;
    case NodeType::ParenExpression:
        emitParenExpression(node, node_idx);
        break;
    case NodeType::LabelStatement:
        emitLabelStatement(node, node_idx);
        break;
    case NodeType::GotoStatement:
        emitGotoStatement(node, node_idx);
        break;
    case NodeType::Block:
        emitBlock(node, node_idx);
        break;
    case NodeType::FunctionDef:
        emitFunctionDef(node, node_idx);
        break;
    case NodeType::ReturnStatement:
        emitReturnStatement(node, node_idx);
        break;
    case NodeType::GlobalDeclStatement:
    case NodeType::LocalDecl:
    case NodeType::Assignment:
        emitAssignmentLike(node, node_idx);
        break;
    case NodeType::DoStatement:
        emitDoStatement(node, node_idx);
        break;
    case NodeType::UnaryOp:
        emitUnaryOp(node, node_idx);
        break;
    case NodeType::BinaryOp:
        emitBinaryOp(node, node_idx);
        break;
    case NodeType::TrueLiteral:
        emitTrueLiteral(node, node_idx);
        break;
    case NodeType::FalseLiteral:
        emitFalseLiteral(node, node_idx);
        break;
    case NodeType::NilLiteral:
        emitNilLiteral(node, node_idx);
        break;
    case NodeType::Number:
        emitNumber(node, node_idx);
        break;
    case NodeType::Integer:
        emitInteger(node, node_idx);
        break;
    case NodeType::Identifier:
        emitIdentifier(node, node_idx);
        break;
    case NodeType::String:
        emitString(node, node_idx);
        break;
    case NodeType::IfStatement:
        emitIfStatement(node, node_idx);
        break;
    case NodeType::WhileStatement:
        emitWhileStatement(node, node_idx);
        break;
    case NodeType::RepeatStatement:
        emitRepeatStatement(node, node_idx);
        break;
    case NodeType::ForStatement:
        emitForStatement(node, node_idx);
        break;
    case NodeType::GenericForStatement:
        emitGenericForStatement(node, node_idx);
        break;
    case NodeType::TableConstructor:
        emitTableConstructor(node, node_idx);
        break;
    case NodeType::TableAccess:
        emitTableAccess(node, node_idx);
        break;
    case NodeType::Vararg:
        emitVararg(node, node_idx);
        break;
    case NodeType::BreakStatement:
        emitBreakStatement(node, node_idx);
        break;
    }
}

}
