// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  analysis_state.h · Shared Analysis State   │
// └─────────────────────────────────────────────┘

#ifndef ANALYSIS_STATE_H
#define ANALYSIS_STATE_H

#include "../builtins.h"
#include "../syntax/nodes.h"
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace clx {

//------------------ FieldKind: statically known kind of a promoted struct field value
enum class FieldKind : uint8_t { Unknown = 0, Int, Double, Str };

//------------------ StructLocal: record local compiled to a native C++ struct — ordered fields with kinds
struct StructLocal {
    std::vector<std::string> fields;
    std::vector<FieldKind> kinds;
    std::vector<bool> late;
    uint32_t decl_node = 0xFFFFFFFF;
};

//------------------ StructShape: one emitted C++ struct type — ordered members shared by same-shaped locals
struct StructShape {
    std::string name;
    std::vector<std::string> fields;
    std::vector<FieldKind> kinds;
    std::vector<bool> late;
};

//------------------ StructArray: a file-scope array of records compiled to a native C++ array of structs
struct StructArray {
    std::string name;
    std::string shape_name;
    std::string cpp_name;
    std::vector<std::string> fields;
    std::vector<FieldKind> kinds;
    uint32_t length = 0;
    uint32_t decl_node = 0xFFFFFFFF;
    //------------------ field_param: constructor parameter position feeding each struct field
    std::vector<uint32_t> field_param;
};

//------------------ StructArrayElem: a local bound to one element of a promoted struct array (a pointer in codegen)
struct StructArrayElem {
    std::vector<std::string> fields;
    std::vector<FieldKind> kinds;
};

struct AnalysisState {
    //------------------ Whole-program facts discovered by the optimizer
    std::vector<std::string_view> native_numbers;
    std::vector<std::string_view> string_pool;
    std::unordered_map<std::string_view, size_t> string_pool_index;
    std::set<std::string_view> native_return_funcs;
    std::map<uint32_t, std::set<std::string>> param_numbers;
    std::vector<std::string> param_names;
    std::map<uint32_t, uint32_t> table_presize;
    std::map<std::string_view, double> global_constants;
    std::set<std::string> external_global_writes;
    bool external_globals_dynamic = false;
    std::set<uint32_t> bce_safe_nodes;
    //------------------ numeric_locals/int_flow_locals: names whose every stored value is a number/integer (flow fixpoint)
    std::set<std::string, std::less<>> numeric_locals;
    std::set<std::string, std::less<>> int_flow_locals;
    //------------------ value_numeric_arrays/int_flow_arrays: arrays whose every stored element is a number/integer (flow fixpoint)
    std::set<std::string_view> value_numeric_arrays;
    std::set<std::string_view> int_flow_arrays;
    std::set<std::string_view> pure_numeric_arrays;
    std::set<std::string_view> tables_with_dynamic_length;
    std::map<std::string_view, size_t> known_table_lengths;
    std::map<std::string_view, std::set<uint32_t>> pure_numeric_func_params;
    std::map<uint32_t, uint32_t> node_func_owner;
    std::set<std::string, std::less<>> native_integers;
    std::set<std::string_view> int_returning_funcs;
    std::map<std::string_view, uint32_t> int_preserving_masks;
    std::set<std::string, std::less<>> int_typed_locals;
    std::set<std::string, std::less<>> table_typed_locals;

    //------------------ Arena analysis data
    std::set<std::string_view> escaping_vars;
    std::set<uint32_t> arena_safe_table_nodes;
    std::map<uint32_t, uint32_t> arena_table_sizes;

    //------------------ Per-function analysis data
    std::map<std::pair<uint32_t, std::string_view>, std::set<std::string_view>> numeric_table_fields;
    //------------------ struct_locals: locals compiled to native structs instead of LTable (key owns its name)
    std::map<std::pair<uint32_t, std::string>, StructLocal> struct_locals;
    //------------------ goto_crossed_locals: locals whose initializer can be skipped by a goto (from pass_local_hygiene)
    std::set<std::string_view> goto_crossed_locals;
    //------------------ struct_proven_reads: late-field read nodes with a dominating earlier write
    std::set<uint32_t> struct_proven_reads;
    //------------------ struct_shapes: per distinct shape, type name + members for declaration emission
    std::map<std::string, StructShape> struct_shapes;
    //------------------ struct_arrays: file-scope record arrays lowered to native C++ struct arrays (key owns its name)
    std::map<std::string, StructArray> struct_arrays;
    //------------------ struct_array_bindings: (enclosing function, name) -> promoted array the name aliases
    std::map<std::pair<uint32_t, std::string>, std::string> struct_array_bindings;
    //------------------ struct_array_elems: (enclosing function, local) -> element type of a promoted array
    std::map<std::pair<uint32_t, std::string>, StructArrayElem> struct_array_elems;
    //------------------ zero_index_tables: fresh {__index=0}-metatable locals; fused t[k]=t[k]<op>const skips __index on miss.
    std::set<std::pair<uint32_t, std::string_view>> zero_index_tables;
    //------------------ dead_stmts: single-occurrence literal-only table decls, never observable; codegen drops them.
    std::set<uint32_t> dead_stmts;
    std::set<std::string_view> direct_callables;
    std::set<std::string_view> fast_callables;
    std::set<std::string_view> native_direct_funcs;
    //------------------ void_funcs: native-direct callees with no return; call sites get the trailing nil
    std::set<std::string_view> void_funcs;
    std::map<std::string, uint32_t, std::less<>> multi_native_return_counts;
    std::set<std::string, std::less<>> numeric_builtin_aliases;
    std::map<std::string_view, uint32_t> func_param_counts;
    std::map<std::string_view, std::vector<bool>> func_param_native;
    //------------------ func_param_body: func_param_native snapshot taken before call sites disqualify params
    std::map<std::string_view, std::vector<bool>> func_param_body;
    //------------------ fast_body_funcs: functions eligible for a native-double fast variant.
    std::set<std::string_view> fast_body_funcs;
    //------------------ fast_call_sites: CallExpression nodes whose args are proven numeric
    std::set<uint32_t> fast_call_sites;
    //------------------ slow_call_funcs: fast-body functions with an unproven call site, so they also emit a generic body
    std::set<std::string_view> slow_call_funcs;
    //------------------ generic_body_func: FunctionDef whose body is emitted as the generic closure of a mixed function
    uint32_t generic_body_func = 0xFFFFFFFF;
    //------------------ in_one_value_body: the emitted body returns LValue, not MultiValue
    bool in_one_value_body = false;
    std::set<std::string_view> reassigned_vars;
    std::set<std::string_view> assigned_targets;
    //------------------ nogc_locals: (owner scope, local) proven to never hold a GC-managed value, so codegen skips its frame slot
    std::set<std::pair<uint32_t, std::string_view>> nogc_locals;
    std::set<std::string_view> int_numeric_arrays;
    //------------------ for_counter_names: numeric-for loop counter identifiers. Codegen emits
    std::set<std::string_view> for_counter_names;
    //------------------ referenced_globals: global names read by generated code, driving filtered std registration
    std::set<std::string> referenced_globals;
    //------------------ uses_dynamic_env: user code reads _G/_ENV as a value, forcing full std registration
    bool uses_dynamic_env = false;
    std::set<std::string_view> constant_upvalues;
    std::set<std::string_view> string_builders;
    std::set<std::string_view> global_string_builders;
    std::set<std::string_view> module_string_builders;
    std::map<uint32_t, uint32_t> goto_targets;
    std::set<std::string_view> hoisted_locals;
    std::unordered_map<uint32_t, std::string> hoisted_lookups;
    std::unordered_map<std::string, std::string> hoisted_cfuncs;
    std::unordered_map<std::string, std::string> builtin_aliases;
    //------------------ intrinsic_aliases: local bound to an intrinsically lowered std function (alias -> registry entry)
    std::map<std::string, const BuiltinEntry *, std::less<>> intrinsic_aliases;
    //------------------ builtin_field_writes: "module.field" keys written here, disqualifying static lowering for that key
    std::set<std::string, std::less<>> builtin_field_writes;
    //------------------ builtin_module_writes: std module globals reassigned wholesale, disqualifying every read of that module
    std::set<std::string, std::less<>> builtin_module_writes;
    std::vector<std::string> const_snapshot_cells;

    //------------------ Codegen emission state (mutated as CodeEmitter walks the tree)
    bool skip_block_braces = false;
    bool emit_raw_lambda = false;
    bool emit_fast_lambda = false;
    bool emit_native_impl = false;
    bool in_function_def = false;
    bool in_fast_function = false;
    //------------------ current_vararg_table: cpp name of the enclosing function's named vararg table
    std::string current_vararg_table;
    bool expect_multivalue = false;
    bool in_native_impl = false;
    //------------------ emit_dbl_impl/in_dbl_impl: triple-bound body emission state (returns native, self-calls boxed)
    bool emit_dbl_impl = false;
    bool in_dbl_impl = false;
    bool emit_multi_impl = false;
    bool in_multi_impl = false;
    uint32_t current_multi_count = 0;
    std::string_view current_multi_func;
    std::string_view current_native_func;
    std::set<std::string_view> native_emitted;
    //------------------ native_dbl_emitted: native-direct callees whose triple-bound overload was emitted
    std::set<std::string_view> native_dbl_emitted;
    std::set<std::string_view> multi_emitted;
    std::unordered_map<std::string_view, std::string> hoisted_tables;
    //------------------ table_read_guards: read node -> LTable* guard checked once for the whole statement
    std::unordered_map<uint32_t, std::string> table_read_guards;
    //------------------ cmp_swap_hoist: loop-level header copies of one fused compare-swap, empty when not hoisted
    std::string cmp_swap_arr;
    std::string cmp_swap_typ;
    std::string cmp_swap_sz;
    std::string cmp_swap_cap;
    bool cmp_swap_fast_loop = false;
    //------------------ suppress_stmt_site: statement whose block-level current_site store the fusion already covers
    uint32_t suppress_stmt_site = 0xFFFFFFFF;
    std::string_view current_fast_func;
    std::string ref_capture;
    std::string raw_lambda_cell;
    std::set<std::string_view> holder_cell_callables;
    std::map<std::pair<uint32_t, std::string_view>, bool> register_friendly_locals;
    uint32_t current_func_body = 0xFFFFFFFF;
    uint32_t current_arena_func = 0xFFFFFFFF;
    uint32_t current_func_idx = 0xFFFFFFFF;
};

//------------------ struct_shape_key: canonical shape key for a struct local's field/kind/late layout
inline std::string struct_shape_key(const StructLocal &sl) {
    std::string k;
    for (size_t i = 0; i < sl.fields.size(); ++i) {
        if (i)
            k += '|';
        k += sl.fields[i];
        k += ':';
        k += (sl.kinds[i] == FieldKind::Int ? 'i' : (sl.kinds[i] == FieldKind::Double ? 'd' : 's'));
        if (sl.late[i])
            k += '+';
    }
    return k;
}

//------------------ struct_field_kind: kind of a `p.f` read for a promoted struct local, else Unknown
inline FieldKind struct_field_kind(const ASTContext &ctx, const AnalysisState &state, uint32_t node_idx) {
    if (node_idx >= ctx.nodes.size() || ctx.nodes[node_idx].type != NodeType::TableAccess)
        return FieldKind::Unknown;
    const auto &ta = ctx.nodes[node_idx].as.table_access;
    if (ta.table >= ctx.nodes.size() || ctx.nodes[ta.table].type != NodeType::Identifier)
        return FieldKind::Unknown;
    if (ta.key >= ctx.nodes.size() || ctx.nodes[ta.key].type != NodeType::String)
        return FieldKind::Unknown;
    std::string_view tn(ctx.nodes[ta.table].as.ident.name, ctx.nodes[ta.table].as.ident.length);
    auto oit = state.node_func_owner.find(node_idx);
    uint32_t owner = oit != state.node_func_owner.end() ? oit->second : 0xFFFFFFFFu;
    std::string_view fn(ctx.nodes[ta.key].as.string.text, ctx.nodes[ta.key].as.string.length);
    auto it = state.struct_locals.find({ owner, std::string(tn) });
    if (it != state.struct_locals.end()) {
        for (size_t i = 0; i < it->second.fields.size(); ++i) {
            if (it->second.fields[i] == fn) {
                if (it->second.late[i] && !state.struct_proven_reads.count(node_idx))
                    return FieldKind::Unknown;
                return it->second.kinds[i];
            }
        }
    }
    auto eit = state.struct_array_elems.find({ owner, std::string(tn) });
    if (eit != state.struct_array_elems.end()) {
        for (size_t i = 0; i < eit->second.fields.size(); ++i) {
            if (eit->second.fields[i] == fn && i < eit->second.kinds.size())
                return eit->second.kinds[i];
        }
    }
    return FieldKind::Unknown;
}

//------------------ struct_array_elem_field: promoted array element and field index of a `local.field` access
inline const StructArrayElem *struct_array_elem_field(const ASTContext &ctx, const AnalysisState &state,
    uint32_t owner, std::string_view elem, uint32_t key_idx, uint32_t &field_idx) {
    auto eit = state.struct_array_elems.find({ owner, std::string(elem) });
    if (eit == state.struct_array_elems.end() || key_idx >= ctx.nodes.size()
        || ctx.nodes[key_idx].type != NodeType::String)
        return nullptr;
    std::string_view fn(ctx.nodes[key_idx].as.string.text, ctx.nodes[key_idx].as.string.length);
    for (size_t i = 0; i < eit->second.fields.size(); ++i) {
        if (eit->second.fields[i] == fn) {
            field_idx = static_cast<uint32_t>(i);
            return &eit->second;
        }
    }
    return nullptr;
}

//------------------ builtin_field_ok: static builtin module.field is never written in this file
inline bool builtin_field_ok(const AnalysisState &state, std::string_view module, std::string_view field) {
    if (state.builtin_module_writes.count(std::string(module)))
        return false;
    std::string key(module);
    key += '.';
    key.append(field.data(), field.size());
    return state.builtin_field_writes.count(key) == 0;
}

//------------------ is_purely_integer_expr: returns true if a node always evaluates to an integer
inline bool is_purely_integer_expr(const ASTContext &ctx, const AnalysisState &state, uint32_t node_idx) {
    if (node_idx == 0xFFFFFFFF || node_idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[node_idx];
    if (n.type == NodeType::Integer)
        return true;
    if (n.type == NodeType::Identifier) {
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        return state.native_integers.count(nm) > 0 || state.int_flow_locals.count(nm) > 0;
    }
    if (n.type == NodeType::BinaryOp) {
        int bop = n.as.bin_op.op;
        bool is_int_binop = (bop >= static_cast<int>(BinaryOp::Add) && bop <= static_cast<int>(BinaryOp::Mul))
            || bop == static_cast<int>(BinaryOp::Mod) || bop == static_cast<int>(BinaryOp::And)
            || bop == static_cast<int>(BinaryOp::Or) || bop == static_cast<int>(BinaryOp::FloorDiv)
            || bop == static_cast<int>(BinaryOp::BitAnd) || bop == static_cast<int>(BinaryOp::BitOr)
            || bop == static_cast<int>(BinaryOp::BitXor) || bop == static_cast<int>(BinaryOp::Shl)
            || bop == static_cast<int>(BinaryOp::Shr);
        if (is_int_binop)
            return is_purely_integer_expr(ctx, state, n.as.bin_op.left)
                && is_purely_integer_expr(ctx, state, n.as.bin_op.right);
    }
    if (n.type == NodeType::UnaryOp
        && (n.as.unary_op.op == static_cast<int>(UnaryOp::Minus)
            || n.as.unary_op.op == static_cast<int>(UnaryOp::BNot)))
        return is_purely_integer_expr(ctx, state, n.as.unary_op.expr);
    if (n.type == NodeType::ParenExpression)
        return is_purely_integer_expr(ctx, state, n.as.paren_expr.expr);
    if (n.type == NodeType::TableAccess) {
        //------------------ math.maxinteger/mininteger are Int64 constants, so reading them never yields a float
        if (ctx.nodes[n.as.table_access.table].type == NodeType::Identifier
            && ctx.nodes[n.as.table_access.table].as.ident.is_global
            && ctx.nodes[n.as.table_access.key].type == NodeType::String) {
            std::string_view mn(
                ctx.nodes[n.as.table_access.table].as.ident.name, ctx.nodes[n.as.table_access.table].as.ident.length);
            std::string_view mk(
                ctx.nodes[n.as.table_access.key].as.string.text, ctx.nodes[n.as.table_access.key].as.string.length);
            if (mn == "math" && (mk == "maxinteger" || mk == "mininteger"))
                return true;
        }
        if (struct_field_kind(ctx, state, node_idx) == FieldKind::Int)
            return true;
        if (ctx.nodes[n.as.table_access.table].type == NodeType::Identifier) {
            std::string_view an(
                ctx.nodes[n.as.table_access.table].as.ident.name, ctx.nodes[n.as.table_access.table].as.ident.length);
            return state.int_numeric_arrays.count(an) > 0 && is_purely_integer_expr(ctx, state, n.as.table_access.key);
        }
        return false;
    }
    return false;
}

//------------------ reassigned_with_non_int: true if the variable is assigned a value that is not

inline bool reassigned_with_non_int(
    const ASTContext &ctx, const AnalysisState &state, std::string_view nm, uint32_t decl_idx) {
    for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
        const auto &n = ctx.nodes[ni];
        if (n.type != NodeType::Assignment)
            continue;
        for (uint32_t ti = 0; ti < n.as.assign.target_count; ++ti) {
            uint32_t tgt = ctx.block_statements[n.as.assign.first_target + ti];
            if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier)
                continue;
            std::string_view tn(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            if (tn != nm || ni == decl_idx)
                continue;
            uint32_t vi
                = (ti < n.as.assign.value_count) ? ctx.block_statements[n.as.assign.first_value + ti] : 0xFFFFFFFF;
            if (!is_purely_integer_expr(ctx, state, vi))
                return true;
        }
    }
    return false;
}

//------------------ is_integer_typed_expr: stricter than is_purely_integer_expr
inline bool is_integer_typed_expr(const ASTContext &ctx, const AnalysisState &state, uint32_t node_idx) {
    if (node_idx == 0xFFFFFFFF || node_idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[node_idx];
    if (n.type == NodeType::Integer)
        return true;
    if (n.type == NodeType::Identifier) {
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        return state.native_integers.count(nm) > 0 || state.int_flow_locals.count(nm) > 0;
    }
    if (n.type == NodeType::BinaryOp) {
        int bop = n.as.bin_op.op;
        bool is_int_binop = (bop >= static_cast<int>(BinaryOp::Add) && bop <= static_cast<int>(BinaryOp::Mul))
            || bop == static_cast<int>(BinaryOp::Mod) || bop == static_cast<int>(BinaryOp::And)
            || bop == static_cast<int>(BinaryOp::Or) || bop == static_cast<int>(BinaryOp::FloorDiv)
            || bop == static_cast<int>(BinaryOp::BitAnd) || bop == static_cast<int>(BinaryOp::BitOr)
            || bop == static_cast<int>(BinaryOp::BitXor) || bop == static_cast<int>(BinaryOp::Shl)
            || bop == static_cast<int>(BinaryOp::Shr);
        if (is_int_binop)
            return is_integer_typed_expr(ctx, state, n.as.bin_op.left)
                && is_integer_typed_expr(ctx, state, n.as.bin_op.right);
    }
    if (n.type == NodeType::UnaryOp
        && (n.as.unary_op.op == static_cast<int>(UnaryOp::Minus)
            || n.as.unary_op.op == static_cast<int>(UnaryOp::BNot)))
        return is_integer_typed_expr(ctx, state, n.as.unary_op.expr);
    if (n.type == NodeType::ParenExpression)
        return is_integer_typed_expr(ctx, state, n.as.paren_expr.expr);
    if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Len))
        return true;
    if (n.type == NodeType::CallExpression) {
        uint32_t cti = n.as.call_expr.target;
        if (cti < ctx.nodes.size() && ctx.nodes[cti].type == NodeType::Identifier) {
            std::string_view fname(ctx.nodes[cti].as.ident.name, ctx.nodes[cti].as.ident.length);
            if (state.int_returning_funcs.count(fname))
                return true;
        }
        return false;
    }
    if (n.type == NodeType::TableAccess) {
        if (struct_field_kind(ctx, state, node_idx) == FieldKind::Int)
            return true;
        if (ctx.nodes[n.as.table_access.table].type == NodeType::Identifier) {
            std::string_view an(
                ctx.nodes[n.as.table_access.table].as.ident.name, ctx.nodes[n.as.table_access.table].as.ident.length);
            return state.int_numeric_arrays.count(an) > 0 && is_integer_typed_expr(ctx, state, n.as.table_access.key);
        }
        return false;
    }
    return false;
}

//------------------ owner_of_node: node index of the innermost enclosing FunctionDef (0xFFFFFFFF = file scope)
inline uint32_t owner_of_node(const AnalysisState &state, uint32_t node_idx) {
    auto it = state.node_func_owner.find(node_idx);
    return it != state.node_func_owner.end() ? it->second : 0xFFFFFFFFu;
}

}

#endif
