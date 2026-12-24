// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  tables.cpp · Table analysis passes         │
// └─────────────────────────────────────────────┘

#include "optimizer.h"
#include "passes.h"
#include "../../include/clx_runtime.h"
#include "../codegen/codegen.h"
#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace clx {

//------------------ FlowUse: how the value of an expression is consumed
enum class FlowUse : uint8_t { Value, Numeric, Compare, Store, Key, Bad };

//------------------ FlowScan: value sources and array candidates for the numeric-flow fixpoint
struct FlowScan {
    //------------------ arrays: names declared with a table constructor and never used as a plain value
    std::set<std::string> arrays;
    //------------------ loop_numbers/loop_ints: numeric-for counters, always numbers (int when the bounds are ints)
    std::set<std::string> loop_numbers;
    std::set<std::string> loop_ints;
    //------------------ decl_int: names declared with an integer literal initializer
    std::set<std::string> decl_int;
    //------------------ params: function parameter names, which can shadow a local of the same name
    std::set<std::string> params;
    std::set<std::string> numeric_params;
    std::set<std::string> bad_params;
    std::set<std::string> key_locals;
    //------------------ decl_count: how many single-name declarations a name has
    std::map<std::string, int> decl_count;
    //------------------ multi_decl: names declared in a multi-name or multi-value local declaration
    std::set<std::string> multi_decl;
    //------------------ depth/path: recursion guard for the walk
    int depth = 0;
    std::set<uint32_t> path;
    //------------------ writes: element values stored into each candidate array
    std::map<std::string, std::vector<uint32_t>> writes;
    //------------------ local_vals: every value stored into a variable (locals and globals)
    std::map<std::string, std::vector<uint32_t>> local_vals;
    std::set<std::string> globals;
    //------------------ read_locals: locals that take a direct t[k] read
    std::map<std::string, std::set<std::string>> read_locals;
    //------------------ bad_read/bad_array: uses that rule the array out
    std::map<std::string, bool> bad_read;
    std::set<std::string> bad_array;
    //------------------ ast_name: candidate name -> its stable AST spelling
    std::map<std::string, std::string_view> ast_name;
};

//------------------ flow_unwrap: skips parenthesis nodes
static uint32_t flow_unwrap(const ASTContext &ctx, uint32_t idx) {
    while (idx < ctx.nodes.size() && ctx.nodes[idx].type == NodeType::ParenExpression)
        idx = ctx.nodes[idx].as.paren_expr.expr;
    return idx;
}

//------------------ flow_direct_read: array name of a direct t[k] read, else empty
static std::string flow_direct_read(const ASTContext &ctx, const FlowScan &sc, uint32_t idx) {
    idx = flow_unwrap(ctx, idx);
    if (idx >= ctx.nodes.size() || ctx.nodes[idx].type != NodeType::TableAccess)
        return { };
    uint32_t tb = ctx.nodes[idx].as.table_access.table;
    if (tb >= ctx.nodes.size() || ctx.nodes[tb].type != NodeType::Identifier)
        return { };
    std::string nm(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
    return sc.arrays.count(nm) ? nm : std::string();
}

static void flow_expr(const ASTContext &ctx, FlowScan &sc, uint32_t idx, FlowUse use);
static void flow_stmt(const ASTContext &ctx, FlowScan &sc, uint32_t idx);
static void flow_block(const ASTContext &ctx, FlowScan &sc, uint32_t block);
static bool flow_key_is_nonnum(const ASTContext &ctx, const FlowScan &sc, uint32_t idx, int depth);

//------------------ flow_expr: records array reads with their use and plain array-value uses
static void flow_expr(const ASTContext &ctx, FlowScan &sc, uint32_t idx, FlowUse use) {
    if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return;
    if (sc.depth > 400)
        return;
    ++sc.depth;
    struct FlowDepthGuard {
        int &d;
        ~FlowDepthGuard() { --d; }
    } _fdg{ sc.depth };
    const auto &n = ctx.nodes[idx];
    switch (n.type) {
    case NodeType::ParenExpression:
        flow_expr(ctx, sc, n.as.paren_expr.expr, use);
        return;
    case NodeType::TableAccess: {
        uint32_t tb = n.as.table_access.table;
        uint32_t key = n.as.table_access.key;
        if (tb < ctx.nodes.size() && ctx.nodes[tb].type == NodeType::Identifier) {
            std::string nm(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
            if (sc.arrays.count(nm)) {
                uint32_t ku = flow_unwrap(ctx, key);
                if (ku < ctx.nodes.size() && ctx.nodes[ku].type == NodeType::Identifier)
                    sc.key_locals.insert(std::string(ctx.nodes[ku].as.ident.name, ctx.nodes[ku].as.ident.length));
                if (use == FlowUse::Value || use == FlowUse::Bad)
                    sc.bad_read[nm] = true;
                if (flow_key_is_nonnum(ctx, sc, key, 0))
                    sc.bad_array.insert(nm);
                flow_expr(ctx, sc, key, FlowUse::Key);
                return;
            }
        }
        flow_expr(ctx, sc, tb, FlowUse::Bad);
        flow_expr(ctx, sc, key, FlowUse::Key);
        return;
    }
    case NodeType::Identifier: {
        std::string nm(n.as.ident.name, n.as.ident.length);
        if (use == FlowUse::Key)
            sc.key_locals.insert(nm);
        if (sc.arrays.count(nm))
            sc.bad_array.insert(nm);
        if (sc.params.count(nm)) {
            if (use == FlowUse::Numeric)
                sc.numeric_params.insert(nm);
            else if (use == FlowUse::Value || use == FlowUse::Bad || use == FlowUse::Store)
                sc.bad_params.insert(nm);
        }
        return;
    }
    case NodeType::BinaryOp: {
        int op = n.as.bin_op.op;
        bool numeric = (op >= static_cast<int>(BinaryOp::Add) && op <= static_cast<int>(BinaryOp::Div))
            || (op >= static_cast<int>(BinaryOp::Mod) && op <= static_cast<int>(BinaryOp::Shr));
        bool compare = (op >= static_cast<int>(BinaryOp::Eq) && op <= static_cast<int>(BinaryOp::Ne));
        FlowUse cu = numeric ? FlowUse::Numeric : (compare ? FlowUse::Compare : FlowUse::Bad);
        flow_expr(ctx, sc, n.as.bin_op.left, cu);
        flow_expr(ctx, sc, n.as.bin_op.right, cu);
        return;
    }
    case NodeType::UnaryOp: {
        int op = n.as.unary_op.op;
        bool numeric = op == static_cast<int>(UnaryOp::Minus) || op == static_cast<int>(UnaryOp::BNot);
        flow_expr(ctx, sc, n.as.unary_op.expr, numeric ? FlowUse::Numeric : FlowUse::Bad);
        return;
    }
    case NodeType::CallExpression:
        flow_expr(ctx, sc, n.as.call_expr.target, FlowUse::Bad);
        for (uint32_t ai = 0; ai < n.as.call_expr.arg_count; ++ai)
            flow_expr(ctx, sc, ctx.block_statements[n.as.call_expr.first_arg + ai], FlowUse::Bad);
        return;
    case NodeType::IntrinsicCall:
        for (uint32_t ai = 0; ai < n.as.intrinsic_call.arg_count; ++ai)
            flow_expr(ctx, sc, ctx.block_statements[n.as.intrinsic_call.first_arg + ai], FlowUse::Bad);
        return;
    case NodeType::TableConstructor:
        for (uint32_t ei = 0; ei < n.as.table_cons.count; ++ei) {
            flow_expr(ctx, sc, ctx.block_statements[n.as.table_cons.first_item + ei * 2], FlowUse::Bad);
            flow_expr(ctx, sc, ctx.block_statements[n.as.table_cons.first_item + ei * 2 + 1], FlowUse::Bad);
        }
        return;
    case NodeType::FunctionDef:
        for (uint32_t pi = 0; pi < n.as.func_def.param_count; ++pi) {
            uint32_t pid = ctx.block_statements[n.as.func_def.first_param + pi];
            if (pid < ctx.nodes.size() && ctx.nodes[pid].type == NodeType::Identifier)
                sc.params.insert(std::string(ctx.nodes[pid].as.ident.name, ctx.nodes[pid].as.ident.length));
        }
        flow_block(ctx, sc, n.as.func_def.body_block);
        return;
    default:
        return;
    }
}

//------------------ flow_key_is_nonnum: true when the expression is provably not a number (a string key rules the array out)
static bool flow_key_is_nonnum(const ASTContext &ctx, const FlowScan &sc, uint32_t idx, int depth) {
    if (depth > 64 || idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[idx];
    switch (n.type) {
    case NodeType::String:
    case NodeType::NilLiteral:
    case NodeType::TrueLiteral:
    case NodeType::FalseLiteral:
    case NodeType::TableConstructor:
    case NodeType::FunctionDef:
        return true;
    case NodeType::ParenExpression:
        return flow_key_is_nonnum(ctx, sc, n.as.paren_expr.expr, depth + 1);
    case NodeType::BinaryOp:
        return n.as.bin_op.op == static_cast<int>(BinaryOp::Concat);
    case NodeType::UnaryOp:
        return n.as.unary_op.op == static_cast<int>(UnaryOp::Not);
    case NodeType::Identifier: {
        std::string nm(n.as.ident.name, n.as.ident.length);
        auto vit = sc.local_vals.find(nm);
        if (vit == sc.local_vals.end() || vit->second.empty())
            return false;
        for (uint32_t v : vit->second) {
            if (!flow_key_is_nonnum(ctx, sc, v, depth + 1))
                return false;
        }
        return true;
    }
    default:
        return false;
    }
}

//------------------ flow_store: a value written to a variable or an array element
static void flow_store(const ASTContext &ctx, FlowScan &sc, uint32_t v, const std::string &target, bool target_is_array) {
    std::string ra = flow_direct_read(ctx, sc, v);
    if (!ra.empty()) {
        if (!target.empty() && !target_is_array)
            sc.read_locals[ra].insert(target);
        else
            flow_expr(ctx, sc, flow_unwrap(ctx, v), FlowUse::Store);
        uint32_t ru = flow_unwrap(ctx, v);
        flow_expr(ctx, sc, ctx.nodes[ru].as.table_access.key, FlowUse::Key);
    } else {
        flow_expr(ctx, sc, v, FlowUse::Value);
    }
    if (!target.empty() && !target_is_array)
        sc.local_vals[target].push_back(v);
}

//------------------ flow_is_int_literal: integer literal node
static bool flow_is_int_literal(const ASTContext &ctx, uint32_t idx) {
    return idx < ctx.nodes.size() && ctx.nodes[idx].type == NodeType::Integer;
}

//------------------ flow_stmt: walks one statement, recording value sources and array uses
static void flow_stmt(const ASTContext &ctx, FlowScan &sc, uint32_t idx) {
    if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return;
        const auto &n = ctx.nodes[idx];

    switch (n.type) {
    case NodeType::LocalDecl: {
        for (uint32_t i = 0; i < n.as.local_decl.ident_count && i < n.as.local_decl.value_count; ++i) {
            uint32_t idi = ctx.block_statements[n.as.local_decl.first_ident + i];
            uint32_t v = ctx.block_statements[n.as.local_decl.first_value + i];
            if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier)
                continue;
            std::string nm(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
            if (sc.arrays.count(nm)) {
                if (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::TableConstructor)
                    continue;
                sc.bad_array.insert(nm);
                flow_expr(ctx, sc, v, FlowUse::Bad);
                continue;
            }
            if (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::Integer)
                sc.decl_int.insert(nm);
            flow_store(ctx, sc, v, nm, false);
        }
        for (uint32_t i = n.as.local_decl.ident_count; i < n.as.local_decl.value_count; ++i)
            flow_expr(ctx, sc, ctx.block_statements[n.as.local_decl.first_value + i], FlowUse::Bad);
        return;
    }
    case NodeType::Assignment: {
        uint32_t tc = n.as.assign.target_count;
        uint32_t vc = n.as.assign.value_count;
        for (uint32_t i = 0; i < tc; ++i) {
            uint32_t t = ctx.block_statements[n.as.assign.first_target + i];
            uint32_t v = i < vc ? ctx.block_statements[n.as.assign.first_value + i] : 0xFFFFFFFF;
            if (t >= ctx.nodes.size())
                continue;
            const auto &tn = ctx.nodes[t];
            if (tn.type == NodeType::Identifier) {
                std::string nm(tn.as.ident.name, tn.as.ident.length);
                if (sc.arrays.count(nm)) {
                    sc.bad_array.insert(nm);
                    if (v != 0xFFFFFFFF)
                        flow_expr(ctx, sc, v, FlowUse::Bad);
                    continue;
                }
                if (tn.as.ident.is_global)
                    sc.globals.insert(nm);
                if (v != 0xFFFFFFFF)
                    flow_store(ctx, sc, v, nm, false);
            } else if (tn.type == NodeType::TableAccess) {
                uint32_t tb = tn.as.table_access.table;
                uint32_t key = tn.as.table_access.key;
                bool arr_base = false;
                if (tb < ctx.nodes.size() && ctx.nodes[tb].type == NodeType::Identifier) {
                    std::string nm(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
                    if (sc.arrays.count(nm)) {
                        arr_base = true;
                        if (flow_key_is_nonnum(ctx, sc, key, 0))
                            sc.bad_array.insert(nm);
                        if (v != 0xFFFFFFFF) {
                            sc.writes[nm].push_back(v);
                            flow_store(ctx, sc, v, std::string(), true);
                        }
                    }
                }
                if (!arr_base) {
                    flow_expr(ctx, sc, tb, FlowUse::Bad);
                    if (v != 0xFFFFFFFF)
                        flow_expr(ctx, sc, v, FlowUse::Bad);
                }
                flow_expr(ctx, sc, key, FlowUse::Key);
            }
        }
        for (uint32_t i = tc; i < vc; ++i)
            flow_expr(ctx, sc, ctx.block_statements[n.as.assign.first_value + i], FlowUse::Bad);
        return;
    }
    case NodeType::Block:
        flow_block(ctx, sc, idx);
        return;
    case NodeType::DoStatement:
        flow_block(ctx, sc, n.as.do_stmt.body_block);
        return;
    case NodeType::IfStatement: {
        flow_expr(ctx, sc, n.as.if_stmt.condition, FlowUse::Bad);
        flow_block(ctx, sc, n.as.if_stmt.then_block);
        uint32_t eb = n.as.if_stmt.else_block;
        if (eb != 0xFFFFFFFF) {
            if (eb < ctx.nodes.size() && ctx.nodes[eb].type == NodeType::IfStatement)
                flow_stmt(ctx, sc, eb);
            else
                flow_block(ctx, sc, eb);
        }
        return;
    }
    case NodeType::WhileStatement:
        flow_expr(ctx, sc, n.as.while_stmt.condition, FlowUse::Bad);
        flow_block(ctx, sc, n.as.while_stmt.body_block);
        return;
    case NodeType::RepeatStatement:
        flow_block(ctx, sc, n.as.repeat_stmt.body_block);
        flow_expr(ctx, sc, n.as.repeat_stmt.condition, FlowUse::Bad);
        return;
    case NodeType::ForStatement: {
        uint32_t vi = n.as.for_stmt.var_ident;
        if (vi < ctx.nodes.size() && ctx.nodes[vi].type == NodeType::Identifier) {
            std::string nm(ctx.nodes[vi].as.ident.name, ctx.nodes[vi].as.ident.length);
            sc.loop_numbers.insert(nm);
            //------------------ Lua runs an integer loop when the initial value and the step are integers; the limit only bounds it
            bool int_bounds = flow_is_int_literal(ctx, n.as.for_stmt.start_expr)
                && (n.as.for_stmt.step_expr == 0xFFFFFFFF || flow_is_int_literal(ctx, n.as.for_stmt.step_expr));
            if (int_bounds)
                sc.loop_ints.insert(nm);
        }
        flow_expr(ctx, sc, n.as.for_stmt.start_expr, FlowUse::Numeric);
        flow_expr(ctx, sc, n.as.for_stmt.limit_expr, FlowUse::Numeric);
        if (n.as.for_stmt.step_expr != 0xFFFFFFFF)
            flow_expr(ctx, sc, n.as.for_stmt.step_expr, FlowUse::Numeric);
        flow_block(ctx, sc, n.as.for_stmt.body_block);
        return;
    }
    case NodeType::GenericForStatement:
        for (uint32_t vi = 0; vi < n.as.generic_for.var_count; ++vi) {
            uint32_t vid = ctx.block_statements[n.as.generic_for.first_var + vi];
            if (vid < ctx.nodes.size() && ctx.nodes[vid].type == NodeType::Identifier)
                sc.params.insert(std::string(ctx.nodes[vid].as.ident.name, ctx.nodes[vid].as.ident.length));
        }
        for (uint32_t ii = 0; ii < n.as.generic_for.iter_count; ++ii)
            flow_expr(ctx, sc, ctx.block_statements[n.as.generic_for.first_iter + ii], FlowUse::Bad);
        flow_block(ctx, sc, n.as.generic_for.body_block);
        return;
    case NodeType::FunctionDef:
        for (uint32_t pi = 0; pi < n.as.func_def.param_count; ++pi) {
            uint32_t pid = ctx.block_statements[n.as.func_def.first_param + pi];
            if (pid < ctx.nodes.size() && ctx.nodes[pid].type == NodeType::Identifier)
                sc.params.insert(std::string(ctx.nodes[pid].as.ident.name, ctx.nodes[pid].as.ident.length));
        }
        flow_block(ctx, sc, n.as.func_def.body_block);
        return;
    case NodeType::ReturnStatement:
        for (uint32_t i = 0; i < n.as.return_stmt.value_count; ++i)
            flow_expr(ctx, sc, ctx.block_statements[n.as.return_stmt.first_value + i], FlowUse::Bad);
        return;
    case NodeType::GlobalDeclStatement:
        for (uint32_t i = 0; i < n.as.global_decl.value_count; ++i)
            flow_expr(ctx, sc, ctx.block_statements[n.as.global_decl.first_value + i], FlowUse::Bad);
        return;
    case NodeType::CallExpression:
        flow_expr(ctx, sc, idx, FlowUse::Bad);
        return;
    case NodeType::IntrinsicCall:
        for (uint32_t ai = 0; ai < n.as.intrinsic_call.arg_count; ++ai)
            flow_expr(ctx, sc, ctx.block_statements[n.as.intrinsic_call.first_arg + ai], FlowUse::Bad);
        return;
    default:
        return;
    }
}

//------------------ flow_block: walks every statement of a block
static void flow_block(const ASTContext &ctx, FlowScan &sc, uint32_t block) {
    if (block == 0xFFFFFFFF || block >= ctx.nodes.size())
        return;
    if (sc.depth > 400 || sc.path.count(block))
        return;
    sc.path.insert(block);
    ++sc.depth;
    struct FlowDepthGuard {
        int &d;
        ~FlowDepthGuard() { --d; }
    } _fdg{ sc.depth };
    const auto &b = ctx.nodes[block];
    for (uint32_t i = 0; i < b.as.block.count; ++i)
        flow_stmt(ctx, sc, ctx.block_statements[b.as.block.first_statement + i]);
    sc.path.erase(block);
}

//------------------ flow_num_expr: true when the expression always evaluates to a number
static bool flow_num_expr(const ASTContext &ctx, const FlowScan &sc, const std::set<std::string> &locals,
    const std::set<std::string> &arrays, uint32_t idx, int depth) {
    if (depth > 64 || idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[idx];
    switch (n.type) {
    case NodeType::Integer:
    case NodeType::Number:
        return true;
    case NodeType::ParenExpression:
        return flow_num_expr(ctx, sc, locals, arrays, n.as.paren_expr.expr, depth + 1);
    case NodeType::UnaryOp: {
        int op = n.as.unary_op.op;
        if (op == static_cast<int>(UnaryOp::Len))
            return true;
        if (op == static_cast<int>(UnaryOp::Minus) || op == static_cast<int>(UnaryOp::BNot))
            return flow_num_expr(ctx, sc, locals, arrays, n.as.unary_op.expr, depth + 1);
        return false;
    }
    case NodeType::BinaryOp: {
        int op = n.as.bin_op.op;
        bool arith = (op >= static_cast<int>(BinaryOp::Add) && op <= static_cast<int>(BinaryOp::Div))
            || (op >= static_cast<int>(BinaryOp::Mod) && op <= static_cast<int>(BinaryOp::Shr));
        if (arith)
            return flow_num_expr(ctx, sc, locals, arrays, n.as.bin_op.left, depth + 1)
                && flow_num_expr(ctx, sc, locals, arrays, n.as.bin_op.right, depth + 1);
        if (op == static_cast<int>(BinaryOp::Or) || op == static_cast<int>(BinaryOp::And))
            return flow_num_expr(ctx, sc, locals, arrays, n.as.bin_op.left, depth + 1)
                && flow_num_expr(ctx, sc, locals, arrays, n.as.bin_op.right, depth + 1);
        return false;
    }
    case NodeType::Identifier: {
        std::string nm(n.as.ident.name, n.as.ident.length);
        if (sc.params.count(nm))
            return sc.numeric_params.count(nm) > 0 && !sc.bad_params.count(nm);
        return locals.count(nm) > 0 || sc.loop_numbers.count(nm) > 0;
    }
    case NodeType::TableAccess: {
        uint32_t tb = n.as.table_access.table;
        if (tb >= ctx.nodes.size() || ctx.nodes[tb].type != NodeType::Identifier)
            return false;
        std::string nm(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
        return arrays.count(nm) > 0;
    }
    case NodeType::IntrinsicCall:
        return strcmp(n.as.intrinsic_call.cname, "__clx_type") != 0
            && strcmp(n.as.intrinsic_call.cname, "__clx_tostring") != 0;
    default:
        return false;
    }
}

//------------------ flow_int_expr: true when the expression always evaluates to an integer
static bool flow_int_expr(const ASTContext &ctx, const FlowScan &sc, const std::set<std::string> &locals,
    const std::set<std::string> &arrays, uint32_t idx, int depth) {
    if (depth > 64 || idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[idx];
    switch (n.type) {
    case NodeType::Integer:
        return true;
    case NodeType::ParenExpression:
        return flow_int_expr(ctx, sc, locals, arrays, n.as.paren_expr.expr, depth + 1);
    case NodeType::UnaryOp: {
        int op = n.as.unary_op.op;
        if (op == static_cast<int>(UnaryOp::Minus) || op == static_cast<int>(UnaryOp::BNot))
            return flow_int_expr(ctx, sc, locals, arrays, n.as.unary_op.expr, depth + 1);
        return false;
    }
    case NodeType::BinaryOp: {
        int op = n.as.bin_op.op;
        bool int_op = (op >= static_cast<int>(BinaryOp::Add) && op <= static_cast<int>(BinaryOp::Mul))
            || op == static_cast<int>(BinaryOp::Mod) || op == static_cast<int>(BinaryOp::FloorDiv)
            || op == static_cast<int>(BinaryOp::And) || op == static_cast<int>(BinaryOp::Or)
            || (op >= static_cast<int>(BinaryOp::BitAnd) && op <= static_cast<int>(BinaryOp::Shr));
        if (int_op)
            return flow_int_expr(ctx, sc, locals, arrays, n.as.bin_op.left, depth + 1)
                && flow_int_expr(ctx, sc, locals, arrays, n.as.bin_op.right, depth + 1);
        return false;
    }
    case NodeType::Identifier: {
        std::string nm(n.as.ident.name, n.as.ident.length);
        if (sc.params.count(nm))
            return false;
        return locals.count(nm) > 0 || sc.loop_ints.count(nm) > 0;
    }
    case NodeType::TableAccess: {
        uint32_t tb = n.as.table_access.table;
        if (tb >= ctx.nodes.size() || ctx.nodes[tb].type != NodeType::Identifier)
            return false;
        std::string nm(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
        return arrays.count(nm) > 0;
    }
    default:
        return false;
    }
}

//------------------ pass_numeric_flow: greatest fixpoint of numeric locals and numeric arrays
void pass_numeric_flow(const ASTContext &ctx, AnalysisState &state, uint32_t root_node) {
    FlowScan sc;
    for (const auto &nd : ctx.nodes) {
        if (nd.type != NodeType::LocalDecl)
            continue;
        bool single = nd.as.local_decl.ident_count == 1 && nd.as.local_decl.value_count == 1;
        for (uint32_t ii = 0; ii < nd.as.local_decl.ident_count; ++ii) {
            uint32_t idn = ctx.block_statements[nd.as.local_decl.first_ident + ii];
            if (idn >= ctx.nodes.size() || ctx.nodes[idn].type != NodeType::Identifier)
                continue;
            std::string rn(ctx.nodes[idn].as.ident.name, ctx.nodes[idn].as.ident.length);
            sc.decl_count[rn]++;
            if (!sc.ast_name.count(rn))
                sc.ast_name[rn] = std::string_view(ctx.nodes[idn].as.ident.name, ctx.nodes[idn].as.ident.length);
            if (!single || nd.as.local_decl.value_count != nd.as.local_decl.ident_count)
                sc.multi_decl.insert(rn);
        }
        if (!single)
            continue;
        uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident];
        uint32_t vi = ctx.block_statements[nd.as.local_decl.first_value];
        if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier || vi >= ctx.nodes.size())
            continue;
        std::string nm(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
        if (ctx.nodes[vi].type == NodeType::TableConstructor) {
            const auto &tc = ctx.nodes[vi].as.table_cons;
            sc.arrays.insert(nm);
            for (uint32_t ei = 0; ei < tc.count; ++ei) {
                uint32_t ek = ctx.block_statements[tc.first_item + ei * 2];
                uint32_t ev = ctx.block_statements[tc.first_item + ei * 2 + 1];
                if (ek != 0xFFFFFFFF)
                    sc.bad_array.insert(nm);
                else
                    sc.writes[nm].push_back(ev);
            }
        }
    }
    for (const auto &kv : sc.decl_count) {
        if (kv.second > 1)
            sc.bad_array.insert(kv.first);
    }

    flow_block(ctx, sc, root_node);

    for (const auto &nm : sc.bad_array)
        sc.arrays.erase(nm);
    for (const auto &kv : sc.bad_read) {
        if (kv.second)
            sc.arrays.erase(kv.first);
    }

    auto all_vals = [&](const std::vector<uint32_t> &vals, const auto &pred) {
        if (vals.empty())
            return false;
        for (uint32_t v : vals) {
            if (!pred(v))
                return false;
        }
        return true;
    };

    std::set<std::string> locals;
    std::set<std::string> arrays = sc.arrays;
    for (int iter = 0; iter < 16; ++iter) {
        std::set<std::string> nl;
        std::set<std::string> na;
        for (const auto &kv : sc.local_vals) {
            if (all_vals(kv.second, [&](uint32_t v) { return flow_num_expr(ctx, sc, locals, arrays, v, 0); })) {
                nl.insert(kv.first);
                continue;
            }
            if (!sc.key_locals.count(kv.first))
                continue;
            std::set<std::string> trial = locals;
            trial.insert(kv.first);
            if (!all_vals(kv.second, [&](uint32_t v) { return flow_num_expr(ctx, sc, trial, arrays, v, 0); }))
                continue;
            bool has_base = false;
            for (uint32_t v : kv.second) {
                if (flow_num_expr(ctx, sc, locals, arrays, v, 0)) {
                    has_base = true;
                    break;
                }
            }
            if (has_base)
                nl.insert(kv.first);
        }
        for (const auto &nm : arrays) {
            auto wit = sc.writes.find(nm);
            if (wit == sc.writes.end())
                continue;
            if (!all_vals(wit->second, [&](uint32_t v) { return flow_num_expr(ctx, sc, nl, arrays, v, 0); }))
                continue;
            bool ok = true;
            auto rit = sc.read_locals.find(nm);
            if (rit != sc.read_locals.end()) {
                for (const auto &l : rit->second) {
                    if (!nl.count(l)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok)
                na.insert(nm);
        }
        if (nl == locals && na == arrays)
            break;
        locals.swap(nl);
        arrays.swap(na);
    }

    std::set<std::string> int_locals = sc.decl_int;
    int_locals.insert(sc.loop_ints.begin(), sc.loop_ints.end());
    std::set<std::string> int_arrays = arrays;
    for (int iter = 0; iter < 16; ++iter) {
        //------------------ an integer loop counter has no declaration value to test, so it stays in every round
        std::set<std::string> nl = sc.loop_ints;
        std::set<std::string> na;
        for (const auto &kv : sc.local_vals) {
            if (!locals.count(kv.first))
                continue;
            if (all_vals(kv.second, [&](uint32_t v) { return flow_int_expr(ctx, sc, int_locals, int_arrays, v, 0); })) {
                nl.insert(kv.first);
                continue;
            }
            if (!sc.key_locals.count(kv.first))
                continue;
            std::set<std::string> trial = int_locals;
            trial.insert(kv.first);
            if (!all_vals(kv.second, [&](uint32_t v) { return flow_int_expr(ctx, sc, trial, int_arrays, v, 0); }))
                continue;
            bool has_base = false;
            for (uint32_t v : kv.second) {
                if (flow_int_expr(ctx, sc, int_locals, int_arrays, v, 0)) {
                    has_base = true;
                    break;
                }
            }
            if (has_base)
                nl.insert(kv.first);
        }
        for (const auto &nm : arrays) {
            auto wit = sc.writes.find(nm);
            if (wit == sc.writes.end())
                continue;
            if (all_vals(wit->second, [&](uint32_t v) { return flow_int_expr(ctx, sc, nl, int_arrays, v, 0); }))
                na.insert(nm);
        }
        if (nl == int_locals && na == int_arrays)
            break;
        int_locals.swap(nl);
        int_arrays.swap(na);
    }

    //------------------ a name with several declarations breaks the by-name sets: leave such names alone
    auto decl_ok = [&](const std::string &nm) {
        if (sc.params.count(nm) || sc.multi_decl.count(nm))
            return false;
        auto it = sc.decl_count.find(nm);
        return it == sc.decl_count.end() || it->second <= 1;
    };
    auto loop_ok = [&](const std::string &nm) {
        if (sc.decl_count.count(nm) || sc.params.count(nm))
            return false;
        auto wit = sc.writes.find(nm);
        return wit == sc.writes.end() || wit->second.empty();
    };
    for (const auto &nm : locals) {
        if (!sc.globals.count(nm) && decl_ok(nm))
            state.numeric_locals.insert(nm);
    }
    for (const auto &nm : sc.loop_numbers) {
        if (loop_ok(nm))
            state.numeric_locals.insert(nm);
    }
    for (const auto &nm : int_locals) {
        if (!sc.globals.count(nm) && decl_ok(nm))
            state.int_flow_locals.insert(nm);
    }
    for (const auto &nm : sc.loop_ints) {
        if (loop_ok(nm))
            state.int_flow_locals.insert(nm);
    }
    for (const auto &nm : arrays) {
        auto ait = sc.ast_name.find(nm);
        if (ait != sc.ast_name.end())
            state.value_numeric_arrays.insert(ait->second);
    }
    for (const auto &nm : int_arrays) {
        auto ait = sc.ast_name.find(nm);
        if (ait != sc.ast_name.end())
            state.int_flow_arrays.insert(ait->second);
    }
}

//------------------ pass_pure_arrays: pure numeric array detection and disqualification
void pass_pure_arrays(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    pass_numeric_flow(ctx, state, root_node);
    auto &known_numbers = sk.known_numbers;
    auto &disqualified_arrays = sk.disqualified_arrays;
    auto &empty_array_candidates = sk.empty_array_candidates;
    auto &array_bounds = sk.array_bounds;
    state.pure_numeric_arrays.clear();
    std::set<std::string_view> pure_candidates;

    //------------------ bare_ident: unwraps ParenExpression layers and returns the identifier name

    auto bare_ident = [&](uint32_t nidx) -> std::string_view {
        while (nidx < ctx.nodes.size() && ctx.nodes[nidx].type == NodeType::ParenExpression)
            nidx = ctx.nodes[nidx].as.paren_expr.expr;
        if (nidx < ctx.nodes.size() && ctx.nodes[nidx].type == NodeType::Identifier)
            return std::string_view(ctx.nodes[nidx].as.ident.name, ctx.nodes[nidx].as.ident.length);
        return { };
    };

    //------------------ disq_bare: disqualify the array used bare (or parenthesized) in a value position codegen cannot lower.

    auto disq = [&](std::string_view nm) { disqualified_arrays.insert(nm); };

    auto disq_bare = [&](uint32_t nidx) {
        std::string_view nm = bare_ident(nidx);
        if (!nm.empty())
            disq(nm);
    };

    //------------------ vector_iter_calls: generic-for ipairs(p)/pairs(p) exempt from the call-argument rule (native-loop lowering).

    std::set<uint32_t> vector_iter_calls;
    for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
        const auto &vn = ctx.nodes[ni];
        if (vn.type != NodeType::GenericForStatement || vn.as.generic_for.iter_count != 1)
            continue;
        uint32_t it = ctx.block_statements[vn.as.generic_for.first_iter];
        if (it >= ctx.nodes.size() || ctx.nodes[it].type != NodeType::CallExpression)
            continue;
        const auto &cn = ctx.nodes[it];
        if (cn.as.call_expr.arg_count != 1)
            continue;
        uint32_t tg = cn.as.call_expr.target;
        if (tg >= ctx.nodes.size() || ctx.nodes[tg].type != NodeType::Identifier || !ctx.nodes[tg].as.ident.is_global)
            continue;
        std::string_view fn(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length);
        if ((fn == "ipairs" || fn == "pairs") && state.reassigned_vars.count(fn) == 0)
            vector_iter_calls.insert(it);
    }

    auto purity_cb = [&](uint32_t idx) {
        if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
            return;
        const auto &n = ctx.nodes[idx];
        if (n.type == NodeType::LocalDecl) {
            if (n.as.local_decl.ident_count == 1 && n.as.local_decl.value_count == 1) {
                uint32_t t_idx = ctx.block_statements[n.as.local_decl.first_ident];
                uint32_t v_idx = ctx.block_statements[n.as.local_decl.first_value];
                if (ctx.nodes[t_idx].type == NodeType::Identifier
                    && ctx.nodes[v_idx].type == NodeType::TableConstructor) {
                    std::string_view name(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                    const auto &tc = ctx.nodes[v_idx].as.table_cons;
                    if (tc.count > 0 && state.known_table_lengths.find(name) == state.known_table_lengths.end()) {
                        bool _all_implicit = true;
                        for (uint32_t ei = 0; ei < tc.count; ++ei) {
                            uint32_t ek = ctx.block_statements[tc.first_item + ei * 2];
                            if (ek != 0xFFFFFFFF) {
                                _all_implicit = false;
                                break;
                            }
                        }
                        if (_all_implicit) {
                            uint32_t lv = ctx.block_statements[tc.first_item + (tc.count - 1) * 2 + 1];
                            if (lv >= ctx.nodes.size()
                                || (ctx.nodes[lv].type != NodeType::Vararg
                                    && ctx.nodes[lv].type != NodeType::CallExpression)) {
                                state.known_table_lengths[name] = tc.count;
                            }
                        }
                    }
                    if (tc.count > 0) {
                        //------------------ any explicit key (a string, but also [nil], [i] or a negative integer) means it is not an array
                        bool has_string_key = false;
                        bool all_numeric = true;
                        for (uint32_t ei = 0; ei < tc.count && !has_string_key && all_numeric; ++ei) {
                            uint32_t ek = ctx.block_statements[tc.first_item + ei * 2];
                            uint32_t ev = ctx.block_statements[tc.first_item + ei * 2 + 1];
                            if (ek != 0xFFFFFFFF) {
                                has_string_key = true;
                            }
                            if (ev >= ctx.nodes.size() || !yields_number(ctx, state, ev, &known_numbers)) {
                                all_numeric = false;
                            }
                        }
                        if (!has_string_key && all_numeric) {
                            pure_candidates.insert(name);
                        } else {
                            disq(name);
                        }
                    } else if (tc.count == 0) {
                        empty_array_candidates.insert(name);
                    }
                }
            }
            for (uint32_t i = 0; i < n.as.local_decl.value_count; ++i) {
                uint32_t v = ctx.block_statements[n.as.local_decl.first_value + i];
                while (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::ParenExpression)
                    v = ctx.nodes[v].as.paren_expr.expr;
                if (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::Identifier
                    && !yields_number(ctx, state, v, &known_numbers)) {
                    std::string_view name(ctx.nodes[v].as.ident.name, ctx.nodes[v].as.ident.length);
                    disq(name);
                }
            }
        } else if (n.type == NodeType::Assignment) {
            for (uint32_t i = 0; i < n.as.assign.target_count; ++i)
                disq_bare(ctx.block_statements[n.as.assign.first_target + i]);
            for (uint32_t i = 0; i < n.as.assign.value_count; ++i) {
                uint32_t v = ctx.block_statements[n.as.assign.first_value + i];
                while (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::ParenExpression)
                    v = ctx.nodes[v].as.paren_expr.expr;
                if (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::Identifier
                    && !yields_number(ctx, state, v, &known_numbers)) {
                    std::string_view name(ctx.nodes[v].as.ident.name, ctx.nodes[v].as.ident.length);
                    disq(name);
                }
            }
            if (n.as.assign.target_count == 1) {
                uint32_t t_idx = ctx.block_statements[n.as.assign.first_target];
                uint32_t v_idx = ctx.block_statements[n.as.assign.first_value];
                if (ctx.nodes[t_idx].type == NodeType::Identifier && v_idx < ctx.nodes.size()
                    && ctx.nodes[v_idx].type == NodeType::BinaryOp) {
                    const auto &bin = ctx.nodes[v_idx].as.bin_op;
                    int op = bin.op;
                    if (op == static_cast<int>(BinaryOp::Add) || op == static_cast<int>(BinaryOp::Sub)) {
                        uint32_t left = bin.left;
                        uint32_t right = bin.right;
                        if (left < ctx.nodes.size() && ctx.nodes[left].type == NodeType::Identifier) {
                            std::string_view tname(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                            std::string_view lname(ctx.nodes[left].as.ident.name, ctx.nodes[left].as.ident.length);
                            if (tname == lname) {
                                if (right < ctx.nodes.size()
                                    && (ctx.nodes[right].type == NodeType::Number
                                        || ctx.nodes[right].type == NodeType::Integer)) {
                                    known_numbers.insert(tname);
                                }
                            }
                        }
                    }
                }
            }
            if (n.as.assign.target_count == 1) {
                uint32_t t_idx = ctx.block_statements[n.as.assign.first_target];
                if (ctx.nodes[t_idx].type == NodeType::TableAccess) {
                    uint32_t tb_idx = ctx.nodes[t_idx].as.table_access.table;
                    if (ctx.nodes[tb_idx].type == NodeType::Identifier) {
                        std::string_view tname(ctx.nodes[tb_idx].as.ident.name, ctx.nodes[tb_idx].as.ident.length);

                        uint32_t k_idx = ctx.nodes[t_idx].as.table_access.key;
                        if (k_idx < ctx.nodes.size()
                            && (ctx.nodes[k_idx].type == NodeType::String || ctx.nodes[k_idx].type == NodeType::NilLiteral
                                || ctx.nodes[k_idx].type == NodeType::TableConstructor)) {
                            disq(tname);
                        }
                        if (n.as.assign.value_count > 0 && !state.value_numeric_arrays.count(tname)) {
                            uint32_t v_idx = ctx.block_statements[n.as.assign.first_value];
                            if (!yields_number(ctx, state, v_idx, &known_numbers)
                                && ctx.nodes[v_idx].type != NodeType::TrueLiteral
                                && ctx.nodes[v_idx].type != NodeType::FalseLiteral
                                && ctx.nodes[v_idx].type != NodeType::TableAccess) {
                                disq(tname);
                            }
                        }
                    }
                }
            }
        } else if (n.type == NodeType::CallExpression) {
            uint32_t _call_target = n.as.call_expr.target;
            disq_bare(_call_target);
            if (_call_target < ctx.nodes.size() && n.as.call_expr.arg_count >= 1) {
                uint32_t _arg0 = ctx.block_statements[n.as.call_expr.first_arg];
                if (_arg0 < ctx.nodes.size() && ctx.nodes[_arg0].type == NodeType::Identifier) {
                    std::string_view _arg_name(ctx.nodes[_arg0].as.ident.name, ctx.nodes[_arg0].as.ident.length);
                    bool _is_dynamic = false;
                    if (ctx.nodes[_call_target].type == NodeType::Identifier) {
                        std::string_view _fname(
                            ctx.nodes[_call_target].as.ident.name, ctx.nodes[_call_target].as.ident.length);
                        _is_dynamic = (_fname == "setmetatable");
                        //------------------ alias of table.insert/table.remove changes length too (registered by pass_constants_and_bounds)
                        if (!_is_dynamic) {
                            auto _bit = state.builtin_aliases.find(std::string(_fname));
                            _is_dynamic = _bit != state.builtin_aliases.end()
                                && (_bit->second == "table_insert" || _bit->second == "table_remove");
                        }
                    } else if (ctx.nodes[_call_target].type == NodeType::TableAccess) {
                        uint32_t _tbl = ctx.nodes[_call_target].as.table_access.table;
                        uint32_t _key = ctx.nodes[_call_target].as.table_access.key;
                        if (_tbl < ctx.nodes.size() && ctx.nodes[_tbl].type == NodeType::Identifier
                            && _key < ctx.nodes.size() && ctx.nodes[_key].type == NodeType::String) {
                            std::string_view _tbl_n(ctx.nodes[_tbl].as.ident.name, ctx.nodes[_tbl].as.ident.length);
                            std::string_view _key_n(ctx.nodes[_key].as.string.text, ctx.nodes[_key].as.string.length);
                            _is_dynamic = (_tbl_n == "table" && (_key_n == "insert" || _key_n == "remove"));
                        }
                    }
                    if (_is_dynamic)
                        state.tables_with_dynamic_length.insert(_arg_name);
                }
            }
            {
                //------------------ any table a call can reach may be grown by the callee, even nested in an argument expression
                auto mark_escaped = [&](uint32_t nid) {
                    const auto &nd2 = ctx.nodes[nid];
                    if (nd2.type != NodeType::Identifier || nd2.as.ident.is_global)
                        return;
                    state.tables_with_dynamic_length.insert(
                        std::string_view(nd2.as.ident.name, nd2.as.ident.length));
                };
                for (uint32_t ai = 0; ai < n.as.call_expr.arg_count; ++ai) {
                    uint32_t a_idx = ctx.block_statements[n.as.call_expr.first_arg + ai];
                    traverse_node(ctx, a_idx, mark_escaped);
                }
            }

            for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i) {
                uint32_t v_orig = ctx.block_statements[n.as.call_expr.first_arg + i];
                uint32_t v = v_orig;
                while (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::ParenExpression)
                    v = ctx.nodes[v].as.paren_expr.expr;
                bool vec_iter_arg = i == 0 && vector_iter_calls.count(idx) > 0 && v_orig < ctx.nodes.size()
                    && ctx.nodes[v_orig].type == NodeType::Identifier;
                if (v < ctx.nodes.size()) {
                    if (ctx.nodes[v].type == NodeType::Identifier && !vec_iter_arg) {
                        std::string_view name(ctx.nodes[v].as.ident.name, ctx.nodes[v].as.ident.length);
                        disq(name);
                    } else if (ctx.nodes[v].type == NodeType::TableConstructor) {
                        const auto &tc = ctx.nodes[v].as.table_cons;
                        for (uint32_t ei = 0; ei < tc.count; ++ei) {
                            uint32_t ev = ctx.block_statements[tc.first_item + ei * 2 + 1];
                            if (ev < ctx.nodes.size() && ctx.nodes[ev].type == NodeType::Identifier) {
                                std::string_view name(ctx.nodes[ev].as.ident.name, ctx.nodes[ev].as.ident.length);
                                disq(name);
                            }
                        }
                    }
                }
            }
        } else if (n.type == NodeType::TableConstructor) {
            //------------------ a table stored in another table escapes: its length can change behind a __newindex chain
            auto mark_stored = [&](uint32_t nid) {
                const auto &nd2 = ctx.nodes[nid];
                if (nd2.type != NodeType::Identifier || nd2.as.ident.is_global)
                    return;
                state.tables_with_dynamic_length.insert(
                    std::string_view(nd2.as.ident.name, nd2.as.ident.length));
            };
            for (uint32_t ei = 0; ei < n.as.table_cons.count; ++ei) {
                uint32_t ev = ctx.block_statements[n.as.table_cons.first_item + ei * 2 + 1];
                traverse_node(ctx, ev, mark_stored);
                //------------------ storing a whole table elsewhere makes it escape as a value, so no pure numeric array
                while (ev < ctx.nodes.size() && ctx.nodes[ev].type == NodeType::ParenExpression)
                    ev = ctx.nodes[ev].as.paren_expr.expr;
                if (ev < ctx.nodes.size() && ctx.nodes[ev].type == NodeType::Identifier
                    && !ctx.nodes[ev].as.ident.is_global) {
                    disq(
                        std::string_view(ctx.nodes[ev].as.ident.name, ctx.nodes[ev].as.ident.length));
                }
            }
        } else if (n.type == NodeType::ReturnStatement) {
            for (uint32_t i = 0; i < n.as.return_stmt.value_count; ++i) {
                uint32_t v = ctx.block_statements[n.as.return_stmt.first_value + i];
                while (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::ParenExpression)
                    v = ctx.nodes[v].as.paren_expr.expr;
                if (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::Identifier) {
                    std::string_view name(ctx.nodes[v].as.ident.name, ctx.nodes[v].as.ident.length);
                    disq(name);
                }
            }
        } else if (n.type == NodeType::GenericForStatement) {
            for (uint32_t i = 0; i < n.as.generic_for.var_count; ++i) {
                uint32_t v_idx = ctx.block_statements[n.as.generic_for.first_var + i];
                if (v_idx < ctx.nodes.size() && ctx.nodes[v_idx].type == NodeType::Identifier) {
                    std::string_view name(ctx.nodes[v_idx].as.ident.name, ctx.nodes[v_idx].as.ident.length);
                    disq(name);
                }
            }
            for (uint32_t i = 0; i < n.as.generic_for.iter_count; ++i)
                disq_bare(ctx.block_statements[n.as.generic_for.first_iter + i]);
        } else if (n.type == NodeType::TableAccess) {
            uint32_t k_idx = n.as.table_access.key;
            disq_bare(k_idx);
            uint32_t tb_idx = n.as.table_access.table;
            std::string_view tname = bare_ident(tb_idx);
            if (!tname.empty()) {
                bool key_is_string = k_idx < ctx.nodes.size() && ctx.nodes[k_idx].type == NodeType::String;
                bool table_paren = tb_idx < ctx.nodes.size() && ctx.nodes[tb_idx].type == NodeType::ParenExpression;
                if (key_is_string || table_paren)
                    disq(tname);
            }
        } else if (n.type == NodeType::UnaryOp) {
            disq_bare(n.as.unary_op.expr);
        } else if (n.type == NodeType::BinaryOp) {
            disq_bare(n.as.bin_op.left);
            disq_bare(n.as.bin_op.right);
        } else if (n.type == NodeType::IfStatement) {
            disq_bare(n.as.if_stmt.condition);
        } else if (n.type == NodeType::WhileStatement) {
            disq_bare(n.as.while_stmt.condition);
        } else if (n.type == NodeType::RepeatStatement) {
            disq_bare(n.as.repeat_stmt.condition);
        } else if (n.type == NodeType::ForStatement) {
            disq_bare(n.as.for_stmt.start_expr);
            disq_bare(n.as.for_stmt.limit_expr);
            if (n.as.for_stmt.step_expr != 0xFFFFFFFF)
                disq_bare(n.as.for_stmt.step_expr);
        } else if (n.type == NodeType::TableConstructor) {
            for (uint32_t i = 0; i < n.as.table_cons.count; ++i) {
                disq_bare(ctx.block_statements[n.as.table_cons.first_item + i * 2]);
                disq_bare(ctx.block_statements[n.as.table_cons.first_item + i * 2 + 1]);
            }
        } else if (n.type == NodeType::IntrinsicCall) {
            for (uint32_t i = 0; i < n.as.intrinsic_call.arg_count; ++i)
                disq_bare(ctx.block_statements[n.as.intrinsic_call.first_arg + i]);
        } else if (n.type == NodeType::GlobalDeclStatement) {
            for (uint32_t i = 0; i < n.as.global_decl.value_count; ++i)
                disq_bare(ctx.block_statements[n.as.global_decl.first_value + i]);
        }
    };
    traverse_node(ctx, root_node, purity_cb);

    for (auto name : pure_candidates) {
        if (disqualified_arrays.find(name) == disqualified_arrays.end()
            && state.value_numeric_arrays.count(name)) {
            state.pure_numeric_arrays.insert(name);
        }
    }

    //------------------ Element writes with an unprovable index or nil-capable value invalidate #t folds; string-key writes never do.

    for (const auto &n : ctx.nodes) {
        if (n.type != NodeType::Assignment)
            continue;
        for (uint32_t ti = 0; ti < n.as.assign.target_count; ++ti) {
            uint32_t t = ctx.block_statements[n.as.assign.first_target + ti];
            if (t >= ctx.nodes.size() || ctx.nodes[t].type != NodeType::TableAccess)
                continue;
            uint32_t tb = ctx.nodes[t].as.table_access.table;
            uint32_t k = ctx.nodes[t].as.table_access.key;
            if (tb >= ctx.nodes.size() || ctx.nodes[tb].type != NodeType::Identifier)
                continue;
            if (k < ctx.nodes.size() && ctx.nodes[k].type == NodeType::String)
                continue;
            std::string_view tn(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
            uint32_t ku = k;
            while (ku < ctx.nodes.size() && ctx.nodes[ku].type == NodeType::ParenExpression)
                ku = ctx.nodes[ku].as.paren_expr.expr;
            bool in_bounds = false;
            if (ku < ctx.nodes.size()
                && (ctx.nodes[ku].type == NodeType::Integer || ctx.nodes[ku].type == NodeType::Number)) {
                double kd = ctx.nodes[ku].type == NodeType::Integer ? static_cast<double>(ctx.nodes[ku].as.integer.val)
                                                                    : ctx.nodes[ku].as.number.val;
                auto bl = state.known_table_lengths.find(tn);
                in_bounds = bl != state.known_table_lengths.end() && kd >= 1.0 && kd <= static_cast<double>(bl->second);
            }
            uint32_t vi
                = (ti < n.as.assign.value_count) ? ctx.block_statements[n.as.assign.first_value + ti] : 0xFFFFFFFF;
            bool value_safe = false;
            if (vi < ctx.nodes.size()) {
                NodeType vt = ctx.nodes[vi].type;
                value_safe = vt != NodeType::NilLiteral && vt != NodeType::Vararg
                    && (vt == NodeType::Integer || vt == NodeType::Number || vt == NodeType::String
                        || vt == NodeType::TrueLiteral || vt == NodeType::FalseLiteral
                        || vt == NodeType::TableConstructor || vt == NodeType::FunctionDef
                        || yields_number(ctx, state, vi, &known_numbers));
            }
            if (!in_bounds || !value_safe)
                state.tables_with_dynamic_length.insert(tn);
        }
    }

    //------------------ Safety: the vector<double> representation for pure numeric arrays is only valid

    {
        std::set<std::string_view> is_pure = state.pure_numeric_arrays;
        std::set<std::string_view> violate;

        auto literal_int = [&](uint32_t idx, double &d) -> bool {
            if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
                return false;
            if (ctx.nodes[idx].type == NodeType::Integer) {
                d = static_cast<double>(ctx.nodes[idx].as.integer.val);
                return true;
            }
            if (ctx.nodes[idx].type == NodeType::Number) {
                d = ctx.nodes[idx].as.number.val;
                return true;
            }
            return false;
        };
        auto literal_ge1 = [&](uint32_t idx) -> bool {
            double d;
            return literal_int(idx, d) && d >= 1.0;
        };

        auto is_known_loop_var = [&](std::string_view nm) -> bool {
            for (const auto &nd : ctx.nodes) {
                if (nd.type != NodeType::ForStatement)
                    continue;
                uint32_t var = nd.as.for_stmt.var_ident;
                if (var >= ctx.nodes.size() || ctx.nodes[var].type != NodeType::Identifier)
                    continue;
                if (std::string_view(ctx.nodes[var].as.ident.name, ctx.nodes[var].as.ident.length) != nm)
                    continue;
                double sd = 0;
                int64_t si = 0;
                bool sint = false;
                if (!is_literal_number(ctx, nd.as.for_stmt.start_expr, sd, si, sint) || sd < 1.0)
                    continue;
                if (nd.as.for_stmt.step_expr != 0xFFFFFFFF) {
                    double td = 0;
                    int64_t ti = 0;
                    bool tint = false;
                    if (!is_literal_number(ctx, nd.as.for_stmt.step_expr, td, ti, tint) || td <= 0.0)
                        continue;
                }
                return true;
            }
            return false;
        };
        std::unordered_set<uint32_t> pos_visit;
        auto key_pos_int = [&](auto &self, uint32_t idx) -> bool {
            if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size() || pos_visit.count(idx))
                return false;
            pos_visit.insert(idx);
            const auto &n = ctx.nodes[idx];
            if (n.type == NodeType::Integer || n.type == NodeType::Number)
                return literal_ge1(idx);
            if (n.type == NodeType::Identifier)
                return is_known_loop_var(std::string_view(n.as.ident.name, n.as.ident.length));
            if (n.type == NodeType::BinaryOp) {
                if (n.as.bin_op.op == static_cast<int>(BinaryOp::Add))
                    return self(self, n.as.bin_op.left) && self(self, n.as.bin_op.right);
                if (n.as.bin_op.op == static_cast<int>(BinaryOp::Sub))
                    return self(self, n.as.bin_op.left) && literal_ge1(n.as.bin_op.right);
            }
            return false;
        };

        std::unordered_set<uint32_t> ub_visit;
        auto key_max_value = [&](auto &self, uint32_t idx) -> std::optional<double> {
            if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size() || ub_visit.count(idx))
                return std::nullopt;
            ub_visit.insert(idx);
            const auto &n = ctx.nodes[idx];
            double d;
            if (n.type == NodeType::Integer || n.type == NodeType::Number)
                return literal_int(idx, d) ? std::optional<double>(d) : std::nullopt;
            if (n.type == NodeType::Identifier) {
                std::string_view nm(n.as.ident.name, n.as.ident.length);
                for (const auto &nd : ctx.nodes) {
                    if (nd.type != NodeType::ForStatement)
                        continue;
                    uint32_t var = nd.as.for_stmt.var_ident;
                    if (var >= ctx.nodes.size() || ctx.nodes[var].type != NodeType::Identifier)
                        continue;
                    if (std::string_view(ctx.nodes[var].as.ident.name, ctx.nodes[var].as.ident.length) != nm)
                        continue;
                    double sd = 0;
                    int64_t si = 0;
                    bool sint = false;
                    if (!is_literal_number(ctx, nd.as.for_stmt.start_expr, sd, si, sint))
                        continue;
                    if (sd > 1.0)
                        continue;
                    double stepv = 1.0;
                    if (nd.as.for_stmt.step_expr != 0xFFFFFFFF) {
                        double td = 0;
                        int64_t ti = 0;
                        bool tint = false;
                        if (!is_literal_number(ctx, nd.as.for_stmt.step_expr, td, ti, tint))
                            continue;
                        stepv = td;
                    }
                    if (stepv <= 0.0)
                        continue;
                    double ld = 0;
                    int64_t li = 0;
                    bool lint = false;
                    if (!is_literal_number(ctx, nd.as.for_stmt.limit_expr, ld, li, lint))
                        return std::nullopt;
                    return std::optional<double>(ld);
                }
                return std::nullopt;
            }
            if (n.type == NodeType::BinaryOp) {
                if (n.as.bin_op.op == static_cast<int>(BinaryOp::Add)) {
                    auto l = self(self, n.as.bin_op.left);
                    if (!l)
                        return std::nullopt;
                    auto r = self(self, n.as.bin_op.right);
                    if (!r)
                        return std::nullopt;
                    return std::optional<double>(*l + *r);
                }
                if (n.as.bin_op.op == static_cast<int>(BinaryOp::Sub)) {
                    auto l = self(self, n.as.bin_op.left);
                    if (!l)
                        return std::nullopt;
                    double rd;
                    if (!literal_int(n.as.bin_op.right, rd))
                        return std::nullopt;
                    return std::optional<double>(*l - rd);
                }
            }
            return std::nullopt;
        };

        auto array_read_key = [&](auto &self, uint32_t idx) -> void {
            if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size() || violate.size() == is_pure.size())
                return;
            const auto &n = ctx.nodes[idx];
            if (n.type == NodeType::TableAccess) {
                uint32_t tb = n.as.table_access.table;
                uint32_t k = n.as.table_access.key;
                if (tb < ctx.nodes.size() && ctx.nodes[tb].type == NodeType::Identifier) {
                    std::string_view tn(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
                    if (is_pure.count(tn)) {
                        if (!key_pos_int(key_pos_int, k))
                            violate.insert(tn);
                        else {
                            bool bounded = false;
                            auto bl = state.known_table_lengths.find(tn);
                            if (bl != state.known_table_lengths.end()) {
                                if (auto mx = key_max_value(key_max_value, k))
                                    bounded = (*mx <= static_cast<double>(bl->second));
                            }
                            if (!bounded) {
                                auto ab = array_bounds.find(std::string(tn));
                                if (ab != array_bounds.end()) {
                                    if (auto mx = key_max_value(key_max_value, k)) {
                                        double bd;
                                        if (literal_int(ab->second, bd))
                                            bounded = (*mx <= bd);
                                    }
                                }
                            }
                            if (!bounded)
                                violate.insert(tn);
                        }
                    }
                }
                self(self, tb);
                self(self, k);
                return;
            }
            if (n.type == NodeType::Assignment) {
                for (uint32_t ti = 0; ti < n.as.assign.target_count; ++ti) {
                    uint32_t t = ctx.block_statements[n.as.assign.first_target + ti];
                    if (t < ctx.nodes.size() && ctx.nodes[t].type == NodeType::TableAccess) {
                        uint32_t tb2 = ctx.nodes[t].as.table_access.table;
                        if (tb2 < ctx.nodes.size() && ctx.nodes[tb2].type == NodeType::Identifier) {
                            std::string_view tn2(ctx.nodes[tb2].as.ident.name, ctx.nodes[tb2].as.ident.length);
                            if (is_pure.count(tn2)) {
                                uint32_t k2 = ctx.nodes[t].as.table_access.key;
                                double bound = 0;
                                auto bl = state.known_table_lengths.find(tn2);
                                bool have_bound = false;
                                if (bl != state.known_table_lengths.end()) {
                                    bound = static_cast<double>(bl->second);
                                    have_bound = true;
                                } else {
                                    auto ab = array_bounds.find(std::string(tn2));
                                    if (ab != array_bounds.end() && literal_int(ab->second, bound))
                                        have_bound = true;
                                }
                                if (have_bound) {
                                    if (auto mx = key_max_value(key_max_value, k2)) {
                                        if (*mx > bound)
                                            state.tables_with_dynamic_length.insert(tn2);
                                    } else {
                                        state.tables_with_dynamic_length.insert(tn2);
                                    }
                                } else {
                                    state.tables_with_dynamic_length.insert(tn2);
                                }
                            }
                        }
                    }
                    self(self, t);
                }
                for (uint32_t vi = 0; vi < n.as.assign.value_count; ++vi)
                    self(self, ctx.block_statements[n.as.assign.first_value + vi]);
                return;
            }
            if (n.type == NodeType::LocalDecl || n.type == NodeType::GlobalDeclStatement) {
                uint32_t v_count
                    = (n.type == NodeType::LocalDecl) ? n.as.local_decl.value_count : n.as.global_decl.value_count;
                for (uint32_t vi = 0; vi < v_count; ++vi) {
                    uint32_t v = (n.type == NodeType::LocalDecl)
                        ? ctx.block_statements[n.as.local_decl.first_value + vi]
                        : ctx.block_statements[n.as.global_decl.first_value + vi];
                    self(self, v);
                }
                return;
            }
            if (n.type == NodeType::ReturnStatement) {
                for (uint32_t vi = 0; vi < n.as.return_stmt.value_count; ++vi)
                    self(self, ctx.block_statements[n.as.return_stmt.first_value + vi]);
                return;
            }
            if (n.type == NodeType::IfStatement) {
                self(self, n.as.if_stmt.condition);
                if (n.as.if_stmt.then_block != 0xFFFFFFFF)
                    self(self, n.as.if_stmt.then_block);
                if (n.as.if_stmt.else_block != 0xFFFFFFFF)
                    self(self, n.as.if_stmt.else_block);
                return;
            }
            if (n.type == NodeType::WhileStatement) {
                self(self, n.as.while_stmt.condition);
                self(self, n.as.while_stmt.body_block);
                return;
            }
            if (n.type == NodeType::RepeatStatement) {
                self(self, n.as.repeat_stmt.condition);
                self(self, n.as.repeat_stmt.body_block);
                return;
            }
            if (n.type == NodeType::ForStatement) {
                self(self, n.as.for_stmt.start_expr);
                self(self, n.as.for_stmt.limit_expr);
                if (n.as.for_stmt.step_expr != 0xFFFFFFFF)
                    self(self, n.as.for_stmt.step_expr);
                self(self, n.as.for_stmt.body_block);
                return;
            }
            if (n.type == NodeType::GenericForStatement) {
                for (uint32_t vi = 0; vi < n.as.generic_for.var_count; ++vi)
                    self(self, ctx.block_statements[n.as.generic_for.first_var + vi]);
                for (uint32_t ii = 0; ii < n.as.generic_for.iter_count; ++ii)
                    self(self, ctx.block_statements[n.as.generic_for.first_iter + ii]);
                self(self, n.as.generic_for.body_block);
                return;
            }
            if (n.type == NodeType::DoStatement) {
                self(self, n.as.do_stmt.body_block);
                return;
            }
            if (n.type == NodeType::FunctionDef) {
                self(self, n.as.func_def.body_block);
                return;
            }
            if (n.type == NodeType::Block) {
                for (uint32_t si = 0; si < n.as.block.count; ++si)
                    self(self, ctx.block_statements[n.as.block.first_statement + si]);
                return;
            }
            if (n.type == NodeType::BinaryOp) {
                self(self, n.as.bin_op.left);
                self(self, n.as.bin_op.right);
                return;
            }
            if (n.type == NodeType::UnaryOp) {
                self(self, n.as.unary_op.expr);
                return;
            }
            if (n.type == NodeType::CallExpression) {
                self(self, n.as.call_expr.target);
                for (uint32_t ai = 0; ai < n.as.call_expr.arg_count; ++ai)
                    self(self, ctx.block_statements[n.as.call_expr.first_arg + ai]);
                return;
            }
            if (n.type == NodeType::IntrinsicCall) {
                for (uint32_t ai = 0; ai < n.as.intrinsic_call.arg_count; ++ai)
                    self(self, ctx.block_statements[n.as.intrinsic_call.first_arg + ai]);
                return;
            }
            if (n.type == NodeType::TableConstructor) {
                for (uint32_t ei = 0; ei < n.as.table_cons.count; ++ei) {
                    self(self, ctx.block_statements[n.as.table_cons.first_item + ei * 2]);
                    self(self, ctx.block_statements[n.as.table_cons.first_item + ei * 2 + 1]);
                }
                return;
            }
        };

        array_read_key(array_read_key, root_node);
        for (auto tn : violate)
            state.pure_numeric_arrays.erase(tn);
    }
}

//------------------ pass_array_safety: safety passes over pure-array promotions
void pass_array_safety(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    auto &disqualified_arrays = sk.disqualified_arrays;
    auto &empty_array_candidates = sk.empty_array_candidates;
    auto &array_bounds = sk.array_bounds;
    std::set<std::string_view> safety_pass_names;
    for (const auto &nm : state.pure_numeric_arrays)
        safety_pass_names.insert(nm);

    std::set<std::string_view> captured_bases;
    for (const auto &nd : ctx.nodes) {
        if (nd.type == NodeType::Identifier && nd.as.ident.is_captured) {
            captured_bases.insert(std::string_view(nd.as.ident.name, nd.as.ident.length));
        }
    }

    std::set<std::string_view> promote_ready;
    for (const auto &nd : ctx.nodes) {
        if (nd.type != NodeType::TableAccess)
            continue;
        if (nd.as.table_access.table >= ctx.nodes.size())
            continue;
        if (ctx.nodes[nd.as.table_access.table].type != NodeType::Identifier)
            continue;
        std::string_view tname(
            ctx.nodes[nd.as.table_access.table].as.ident.name, ctx.nodes[nd.as.table_access.table].as.ident.length);
        if (!empty_array_candidates.count(tname))
            continue;
        if (disqualified_arrays.count(tname))
            continue;
        if (state.reassigned_vars.count(tname))
            continue;
        if (captured_bases.count(tname))
            continue;
        uint32_t k = nd.as.table_access.key;
        if (k >= ctx.nodes.size())
            continue;
        NodeType kt = ctx.nodes[k].type;
        if (kt == NodeType::String || kt == NodeType::NilLiteral || kt == NodeType::TableConstructor)
            continue;
        if (!state.value_numeric_arrays.count(tname))
            continue;
        promote_ready.insert(tname);
    }
    for (auto name : promote_ready) {
        state.pure_numeric_arrays.insert(name);
    }

    //------------------ Safety pass for empty-array promotions
    {
        std::set<std::string_view> new_names;
        for (const auto &nm : state.pure_numeric_arrays) {
            if (!safety_pass_names.count(nm))
                new_names.insert(nm);
        }
        if (!new_names.empty()) {
            std::set<std::string_view> is_pure2 = new_names;
            std::set<std::string_view> violate2;

            auto literal_int2 = [&](uint32_t idx, double &d) -> bool {
                if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
                    return false;
                if (ctx.nodes[idx].type == NodeType::Integer) {
                    d = static_cast<double>(ctx.nodes[idx].as.integer.val);
                    return true;
                }
                if (ctx.nodes[idx].type == NodeType::Number) {
                    d = ctx.nodes[idx].as.number.val;
                    return true;
                }
                return false;
            };
            auto literal_ge1_2 = [&](uint32_t idx) -> bool {
                double d;
                return literal_int2(idx, d) && d >= 1.0;
            };

            auto is_known_loop_var2 = [&](std::string_view nm) -> bool {
                for (const auto &nd : ctx.nodes) {
                    if (nd.type != NodeType::ForStatement)
                        continue;
                    uint32_t var = nd.as.for_stmt.var_ident;
                    if (var >= ctx.nodes.size() || ctx.nodes[var].type != NodeType::Identifier)
                        continue;
                    if (std::string_view(ctx.nodes[var].as.ident.name, ctx.nodes[var].as.ident.length) != nm)
                        continue;
                    double sd = 0;
                    int64_t si = 0;
                    bool sint = false;
                    if (!is_literal_number(ctx, nd.as.for_stmt.start_expr, sd, si, sint) || sd < 1.0)
                        continue;
                    if (nd.as.for_stmt.step_expr != 0xFFFFFFFF) {
                        double td = 0;
                        int64_t ti = 0;
                        bool tint = false;
                        if (!is_literal_number(ctx, nd.as.for_stmt.step_expr, td, ti, tint) || td <= 0.0)
                            continue;
                    }
                    return true;
                }
                return false;
            };

            std::unordered_set<uint32_t> pos_visit2;
            auto key_pos_int2 = [&](auto &self, uint32_t idx) -> bool {
                if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size() || pos_visit2.count(idx))
                    return false;
                pos_visit2.insert(idx);
                const auto &n = ctx.nodes[idx];
                if (n.type == NodeType::Integer || n.type == NodeType::Number)
                    return literal_ge1_2(idx);
                if (n.type == NodeType::Identifier)
                    return is_known_loop_var2(std::string_view(n.as.ident.name, n.as.ident.length));
                if (n.type == NodeType::BinaryOp) {
                    if (n.as.bin_op.op == static_cast<int>(BinaryOp::Add))
                        return self(self, n.as.bin_op.left) && self(self, n.as.bin_op.right);
                    if (n.as.bin_op.op == static_cast<int>(BinaryOp::Sub))
                        return self(self, n.as.bin_op.left) && literal_ge1_2(n.as.bin_op.right);
                }
                return false;
            };

            std::unordered_set<uint32_t> ub_visit2;
            auto key_max_value2 = [&](auto &self, uint32_t idx) -> std::optional<double> {
                if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size() || ub_visit2.count(idx))
                    return std::nullopt;
                ub_visit2.insert(idx);
                const auto &n = ctx.nodes[idx];
                double d;
                if (n.type == NodeType::Integer || n.type == NodeType::Number)
                    return literal_int2(idx, d) ? std::optional<double>(d) : std::nullopt;
                if (n.type == NodeType::Identifier) {
                    std::string_view nm(n.as.ident.name, n.as.ident.length);
                    for (const auto &nd : ctx.nodes) {
                        if (nd.type != NodeType::ForStatement)
                            continue;
                        uint32_t var = nd.as.for_stmt.var_ident;
                        if (var >= ctx.nodes.size() || ctx.nodes[var].type != NodeType::Identifier)
                            continue;
                        if (std::string_view(ctx.nodes[var].as.ident.name, ctx.nodes[var].as.ident.length) != nm)
                            continue;
                        double sd = 0;
                        int64_t si = 0;
                        bool sint = false;
                        if (!is_literal_number(ctx, nd.as.for_stmt.start_expr, sd, si, sint))
                            continue;
                        if (sd > 1.0)
                            continue;
                        double stepv = 1.0;
                        if (nd.as.for_stmt.step_expr != 0xFFFFFFFF) {
                            double td = 0;
                            int64_t ti = 0;
                            bool tint = false;
                            if (!is_literal_number(ctx, nd.as.for_stmt.step_expr, td, ti, tint))
                                continue;
                            stepv = td;
                        }
                        if (stepv <= 0.0)
                            continue;
                        double ld = 0;
                        int64_t li = 0;
                        bool lint = false;
                        if (!is_literal_number(ctx, nd.as.for_stmt.limit_expr, ld, li, lint))
                            return std::nullopt;
                        return std::optional<double>(ld);
                    }
                    return std::nullopt;
                }
                if (n.type == NodeType::BinaryOp) {
                    if (n.as.bin_op.op == static_cast<int>(BinaryOp::Add)) {
                        auto l = self(self, n.as.bin_op.left);
                        if (!l)
                            return std::nullopt;
                        auto r = self(self, n.as.bin_op.right);
                        if (!r)
                            return std::nullopt;
                        return std::optional<double>(*l + *r);
                    }
                    if (n.as.bin_op.op == static_cast<int>(BinaryOp::Sub)) {
                        auto l = self(self, n.as.bin_op.left);
                        if (!l)
                            return std::nullopt;
                        double rd;
                        if (!literal_int2(n.as.bin_op.right, rd))
                            return std::nullopt;
                        return std::optional<double>(*l - rd);
                    }
                }
                return std::nullopt;
            };

            auto walk2 = [&](auto &self, uint32_t idx) -> void {
                if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size() || violate2.size() == is_pure2.size())
                    return;
                const auto &n = ctx.nodes[idx];
                if (n.type == NodeType::TableAccess) {
                    uint32_t tb = n.as.table_access.table;
                    uint32_t k = n.as.table_access.key;
                    if (tb < ctx.nodes.size() && ctx.nodes[tb].type == NodeType::Identifier) {
                        std::string_view tn(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
                        if (is_pure2.count(tn)) {
                            //------------------ a flow-proven array indexes through the guarded accessors, so a dynamic key needs no range proof
                            bool _guarded = state.value_numeric_arrays.count(tn) > 0;
                            if (!_guarded && !key_pos_int2(key_pos_int2, k)) {
                                violate2.insert(tn);
                            }
                            else if (!_guarded) {
                                bool bounded = false;
                                auto bl = state.known_table_lengths.find(tn);
                                if (bl != state.known_table_lengths.end()) {
                                    if (auto mx = key_max_value2(key_max_value2, k))
                                        bounded = (*mx <= static_cast<double>(bl->second));
                                }
                                if (!bounded) {
                                    auto ab = array_bounds.find(std::string(tn));
                                    if (ab != array_bounds.end()) {
                                        if (auto mx = key_max_value2(key_max_value2, k)) {
                                            double bd;
                                            if (literal_int2(ab->second, bd))
                                                bounded = (*mx <= bd);
                                        }
                                    }
                                }
                                if (!bounded) {
                                    violate2.insert(tn);
                                }
                            }
                        }
                    }
                    self(self, tb);
                    self(self, k);
                    return;
                }
                if (n.type == NodeType::Assignment) {
                    for (uint32_t ti = 0; ti < n.as.assign.target_count; ++ti)
                        self(self, ctx.block_statements[n.as.assign.first_target + ti]);
                    for (uint32_t vi = 0; vi < n.as.assign.value_count; ++vi)
                        self(self, ctx.block_statements[n.as.assign.first_value + vi]);
                    return;
                }
                if (n.type == NodeType::LocalDecl || n.type == NodeType::GlobalDeclStatement) {
                    uint32_t v_count
                        = (n.type == NodeType::LocalDecl) ? n.as.local_decl.value_count : n.as.global_decl.value_count;
                    for (uint32_t vi = 0; vi < v_count; ++vi) {
                        uint32_t v = (n.type == NodeType::LocalDecl)
                            ? ctx.block_statements[n.as.local_decl.first_value + vi]
                            : ctx.block_statements[n.as.global_decl.first_value + vi];
                        self(self, v);
                    }
                    return;
                }
                if (n.type == NodeType::ReturnStatement) {
                    for (uint32_t vi = 0; vi < n.as.return_stmt.value_count; ++vi)
                        self(self, ctx.block_statements[n.as.return_stmt.first_value + vi]);
                    return;
                }
                if (n.type == NodeType::IfStatement) {
                    self(self, n.as.if_stmt.condition);
                    if (n.as.if_stmt.then_block != 0xFFFFFFFF)
                        self(self, n.as.if_stmt.then_block);
                    if (n.as.if_stmt.else_block != 0xFFFFFFFF)
                        self(self, n.as.if_stmt.else_block);
                    return;
                }
                if (n.type == NodeType::WhileStatement) {
                    self(self, n.as.while_stmt.condition);
                    self(self, n.as.while_stmt.body_block);
                    return;
                }
                if (n.type == NodeType::RepeatStatement) {
                    self(self, n.as.repeat_stmt.condition);
                    self(self, n.as.repeat_stmt.body_block);
                    return;
                }
                if (n.type == NodeType::ForStatement) {
                    self(self, n.as.for_stmt.start_expr);
                    self(self, n.as.for_stmt.limit_expr);
                    if (n.as.for_stmt.step_expr != 0xFFFFFFFF)
                        self(self, n.as.for_stmt.step_expr);
                    self(self, n.as.for_stmt.body_block);
                    return;
                }
                if (n.type == NodeType::GenericForStatement) {
                    for (uint32_t vi = 0; vi < n.as.generic_for.var_count; ++vi)
                        self(self, ctx.block_statements[n.as.generic_for.first_var + vi]);
                    for (uint32_t ii = 0; ii < n.as.generic_for.iter_count; ++ii)
                        self(self, ctx.block_statements[n.as.generic_for.first_iter + ii]);
                    self(self, n.as.generic_for.body_block);
                    return;
                }
                if (n.type == NodeType::DoStatement) {
                    self(self, n.as.do_stmt.body_block);
                    return;
                }
                if (n.type == NodeType::FunctionDef) {
                    self(self, n.as.func_def.body_block);
                    return;
                }
                if (n.type == NodeType::Block) {
                    for (uint32_t si = 0; si < n.as.block.count; ++si)
                        self(self, ctx.block_statements[n.as.block.first_statement + si]);
                    return;
                }
                if (n.type == NodeType::BinaryOp) {
                    self(self, n.as.bin_op.left);
                    self(self, n.as.bin_op.right);
                    return;
                }
                if (n.type == NodeType::UnaryOp) {
                    self(self, n.as.unary_op.expr);
                    return;
                }
                if (n.type == NodeType::CallExpression) {
                    self(self, n.as.call_expr.target);
                    for (uint32_t ai = 0; ai < n.as.call_expr.arg_count; ++ai)
                        self(self, ctx.block_statements[n.as.call_expr.first_arg + ai]);
                    return;
                }
                if (n.type == NodeType::IntrinsicCall) {
                    for (uint32_t ai = 0; ai < n.as.intrinsic_call.arg_count; ++ai)
                        self(self, ctx.block_statements[n.as.intrinsic_call.first_arg + ai]);
                    return;
                }
                if (n.type == NodeType::TableConstructor) {
                    for (uint32_t ei = 0; ei < n.as.table_cons.count; ++ei) {
                        self(self, ctx.block_statements[n.as.table_cons.first_item + ei * 2]);
                        self(self, ctx.block_statements[n.as.table_cons.first_item + ei * 2 + 1]);
                    }
                    return;
                }
            };

            walk2(walk2, root_node);
            for (auto tn : violate2)
                state.pure_numeric_arrays.erase(tn);
        }
    }

    //------------------ int_numeric_arrays: promoted arrays whose every value source is statically

    {
        std::set<std::string_view> int_arrays;
        for (const auto &nm : state.pure_numeric_arrays)
            int_arrays.insert(nm);
        std::set<std::string_view> violate_int;
        auto ctor_violates_int = [&](uint32_t ctor) -> bool {
            if (ctor == 0xFFFFFFFF || ctor >= ctx.nodes.size() || ctx.nodes[ctor].type != NodeType::TableConstructor)
                return false;
            const auto &cn = ctx.nodes[ctor];
            for (uint32_t ei = 0; ei < cn.as.table_cons.count; ++ei) {
                uint32_t vi = ctx.block_statements[cn.as.table_cons.first_item + ei * 2 + 1];
                if (vi == 0xFFFFFFFF || !is_purely_integer_expr(ctx, state, vi))
                    return true;
            }
            return false;
        };
        auto walk_int = [&](auto &self, uint32_t idx) -> void {
            if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size() || violate_int.size() == int_arrays.size())
                return;
            const auto &n = ctx.nodes[idx];
            if (n.type == NodeType::Assignment) {
                for (uint32_t ti = 0; ti < n.as.assign.target_count; ++ti) {
                    uint32_t t = ctx.block_statements[n.as.assign.first_target + ti];
                    if (t < ctx.nodes.size() && ctx.nodes[t].type == NodeType::TableAccess) {
                        uint32_t tb = ctx.nodes[t].as.table_access.table;
                        if (tb < ctx.nodes.size() && ctx.nodes[tb].type == NodeType::Identifier) {
                            std::string_view tn(ctx.nodes[tb].as.ident.name, ctx.nodes[tb].as.ident.length);
                            if (int_arrays.count(tn) && !violate_int.count(tn)) {
                                uint32_t v = (n.as.assign.value_count == 1)
                                    ? ctx.block_statements[n.as.assign.first_value]
                                    : 0xFFFFFFFF;
                                if (v == 0xFFFFFFFF || !is_purely_integer_expr(ctx, state, v))
                                    violate_int.insert(tn);
                            }
                        }
                    } else if (t < ctx.nodes.size() && ctx.nodes[t].type == NodeType::Identifier
                        && n.as.assign.value_count == 1) {
                        std::string_view tn(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length);
                        uint32_t v = ctx.block_statements[n.as.assign.first_value];
                        if (int_arrays.count(tn) && !violate_int.count(tn) && ctor_violates_int(v))
                            violate_int.insert(tn);
                    }
                }
                for (uint32_t vi = 0; vi < n.as.assign.value_count; ++vi)
                    self(self, ctx.block_statements[n.as.assign.first_value + vi]);
                return;
            }
            if (n.type == NodeType::TableConstructor) {
                for (uint32_t ei = 0; ei < n.as.table_cons.count; ++ei) {
                    uint32_t ki = ctx.block_statements[n.as.table_cons.first_item + ei * 2];
                    uint32_t vi = ctx.block_statements[n.as.table_cons.first_item + ei * 2 + 1];
                    self(self, ki);
                    self(self, vi);
                }
                return;
            }
            if (n.type == NodeType::LocalDecl || n.type == NodeType::GlobalDeclStatement) {
                uint32_t v_count
                    = (n.type == NodeType::LocalDecl) ? n.as.local_decl.value_count : n.as.global_decl.value_count;
                uint32_t id_count
                    = (n.type == NodeType::LocalDecl) ? n.as.local_decl.ident_count : n.as.global_decl.ident_count;
                for (uint32_t vi = 0; vi < v_count; ++vi) {
                    uint32_t v = (n.type == NodeType::LocalDecl)
                        ? ctx.block_statements[n.as.local_decl.first_value + vi]
                        : ctx.block_statements[n.as.global_decl.first_value + vi];
                    if (vi < id_count) {
                        uint32_t idi
                            = ctx.block_statements[((n.type == NodeType::LocalDecl) ? n.as.local_decl.first_ident
                                                                                    : n.as.global_decl.first_ident)
                                + vi];
                        if (idi < ctx.nodes.size() && ctx.nodes[idi].type == NodeType::Identifier) {
                            std::string_view nm(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
                            if (int_arrays.count(nm) && !violate_int.count(nm) && ctor_violates_int(v))
                                violate_int.insert(nm);
                        }
                    }
                    self(self, v);
                }
                return;
            }
            if (n.type == NodeType::ReturnStatement) {
                for (uint32_t vi = 0; vi < n.as.return_stmt.value_count; ++vi)
                    self(self, ctx.block_statements[n.as.return_stmt.first_value + vi]);
                return;
            }
            if (n.type == NodeType::IfStatement) {
                self(self, n.as.if_stmt.condition);
                if (n.as.if_stmt.then_block != 0xFFFFFFFF)
                    self(self, n.as.if_stmt.then_block);
                if (n.as.if_stmt.else_block != 0xFFFFFFFF)
                    self(self, n.as.if_stmt.else_block);
                return;
            }
            if (n.type == NodeType::WhileStatement) {
                self(self, n.as.while_stmt.condition);
                self(self, n.as.while_stmt.body_block);
                return;
            }
            if (n.type == NodeType::RepeatStatement) {
                self(self, n.as.repeat_stmt.condition);
                self(self, n.as.repeat_stmt.body_block);
                return;
            }
            if (n.type == NodeType::ForStatement) {
                self(self, n.as.for_stmt.start_expr);
                self(self, n.as.for_stmt.limit_expr);
                if (n.as.for_stmt.step_expr != 0xFFFFFFFF)
                    self(self, n.as.for_stmt.step_expr);
                self(self, n.as.for_stmt.body_block);
                return;
            }
            if (n.type == NodeType::GenericForStatement) {
                for (uint32_t vi = 0; vi < n.as.generic_for.var_count; ++vi)
                    self(self, ctx.block_statements[n.as.generic_for.first_var + vi]);
                for (uint32_t ii = 0; ii < n.as.generic_for.iter_count; ++ii)
                    self(self, ctx.block_statements[n.as.generic_for.first_iter + ii]);
                self(self, n.as.generic_for.body_block);
                return;
            }
            if (n.type == NodeType::DoStatement) {
                self(self, n.as.do_stmt.body_block);
                return;
            }
            if (n.type == NodeType::FunctionDef) {
                self(self, n.as.func_def.body_block);
                return;
            }
            if (n.type == NodeType::Block) {
                for (uint32_t si = 0; si < n.as.block.count; ++si)
                    self(self, ctx.block_statements[n.as.block.first_statement + si]);
                return;
            }
            if (n.type == NodeType::BinaryOp) {
                self(self, n.as.bin_op.left);
                self(self, n.as.bin_op.right);
                return;
            }
            if (n.type == NodeType::UnaryOp) {
                self(self, n.as.unary_op.expr);
                return;
            }
            if (n.type == NodeType::CallExpression) {
                self(self, n.as.call_expr.target);
                for (uint32_t ai = 0; ai < n.as.call_expr.arg_count; ++ai)
                    self(self, ctx.block_statements[n.as.call_expr.first_arg + ai]);
                return;
            }
            if (n.type == NodeType::IntrinsicCall) {
                for (uint32_t ai = 0; ai < n.as.intrinsic_call.arg_count; ++ai)
                    self(self, ctx.block_statements[n.as.intrinsic_call.first_arg + ai]);
                return;
            }
        };
        walk_int(walk_int, root_node);
        for (auto tn : violate_int)
            int_arrays.erase(tn);
        for (const auto &nm : int_arrays)
            state.int_numeric_arrays.insert(nm);
        for (const auto &nm : state.pure_numeric_arrays) {
            if (state.int_flow_arrays.count(nm))
                state.int_numeric_arrays.insert(nm);
        }
    }
}


//------------------ pass_table_fields: numeric table field typing and zero-index proof
void pass_table_fields(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    auto &known_numbers = sk.known_numbers;
    auto &disqualified = sk.disqualified;
    state.numeric_table_fields.clear();
    state.zero_index_tables.clear();

    //------------------ Names reassigned after declaration must not carry constructor field typing
    std::unordered_map<uint32_t, std::set<std::string_view>> reassigned_names;
    for (uint32_t idx = 0; idx < ctx.nodes.size(); ++idx) {
        const auto &nn = ctx.nodes[idx];
        if (nn.type != NodeType::Assignment)
            continue;
        uint32_t owner = owner_of_node(state, idx);
        for (uint32_t ti = 0; ti < nn.as.assign.target_count; ++ti) {
            uint32_t tgt = ctx.block_statements[nn.as.assign.first_target + ti];
            if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier)
                reassigned_names[owner].insert(
                    std::string_view(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length));
        }
    }
    //------------------ zero-index proof: fresh {__index=0}-metatable locals never escaping except as a table position or same-function return.
    std::vector<bool> zi_table_pos(ctx.nodes.size(), false);
    std::vector<bool> zi_return_pos(ctx.nodes.size(), false);
    for (uint32_t zi_i = 0; zi_i < ctx.nodes.size(); ++zi_i) {
        const auto &zi_n = ctx.nodes[zi_i];
        if (zi_n.type == NodeType::TableAccess && zi_n.as.table_access.table < ctx.nodes.size())
            zi_table_pos[zi_n.as.table_access.table] = true;
        else if (zi_n.type == NodeType::ReturnStatement) {
            for (uint32_t zi_r = 0; zi_r < zi_n.as.return_stmt.value_count; ++zi_r) {
                uint32_t zi_rv = ctx.block_statements[zi_n.as.return_stmt.first_value + zi_r];
                if (zi_rv < ctx.nodes.size())
                    zi_return_pos[zi_rv] = true;
            }
        }
    }
    auto zi_zero_lit = [&](uint32_t vi) -> bool {
        if (vi >= ctx.nodes.size())
            return false;
        if (ctx.nodes[vi].type == NodeType::Integer)
            return ctx.nodes[vi].as.integer.val == 0;
        if (ctx.nodes[vi].type == NodeType::Number)
            return ctx.nodes[vi].as.number.val == 0.0;
        return false;
    };
    auto zi_index_zero = [&](uint32_t vi) -> bool {
        if (vi >= ctx.nodes.size())
            return false;
        if (ctx.nodes[vi].type != NodeType::FunctionDef)
            return zi_zero_lit(vi);
        const auto &zi_fd = ctx.nodes[vi].as.func_def;
        if (zi_fd.param_count != 0 || zi_fd.is_vararg)
            return false;
        if (zi_fd.body_block >= ctx.nodes.size() || ctx.nodes[zi_fd.body_block].type != NodeType::Block)
            return false;
        const auto &zi_bd = ctx.nodes[zi_fd.body_block].as.block;
        if (zi_bd.count != 1)
            return false;
        uint32_t zi_st = ctx.block_statements[zi_bd.first_statement];
        if (zi_st >= ctx.nodes.size() || ctx.nodes[zi_st].type != NodeType::ReturnStatement)
            return false;
        const auto &zi_rn = ctx.nodes[zi_st].as.return_stmt;
        return zi_rn.value_count == 1 && zi_zero_lit(ctx.block_statements[zi_rn.first_value]);
    };
    auto zi_setmetatable_zero = [&](uint32_t val_idx) -> bool {
        if (val_idx >= ctx.nodes.size() || ctx.nodes[val_idx].type != NodeType::CallExpression)
            return false;
        const auto &vc = ctx.nodes[val_idx];
        if (vc.as.call_expr.arg_count != 2)
            return false;
        uint32_t zi_tgt = vc.as.call_expr.target;
        if (zi_tgt >= ctx.nodes.size() || ctx.nodes[zi_tgt].type != NodeType::Identifier
            || !ctx.nodes[zi_tgt].as.ident.is_global)
            return false;
        std::string_view zi_fn(ctx.nodes[zi_tgt].as.ident.name, ctx.nodes[zi_tgt].as.ident.length);
        if (zi_fn != "setmetatable")
            return false;
        uint32_t zi_a0 = ctx.block_statements[vc.as.call_expr.first_arg];
        uint32_t zi_a1 = ctx.block_statements[vc.as.call_expr.first_arg + 1];
        if (zi_a0 >= ctx.nodes.size() || ctx.nodes[zi_a0].type != NodeType::TableConstructor)
            return false;
        if (zi_a1 >= ctx.nodes.size() || ctx.nodes[zi_a1].type != NodeType::TableConstructor)
            return false;
        const auto &zi_mt = ctx.nodes[zi_a1].as.table_cons;
        if (zi_mt.count != 1)
            return false;
        uint32_t zi_k = ctx.block_statements[zi_mt.first_item];
        if (zi_k >= ctx.nodes.size() || ctx.nodes[zi_k].type != NodeType::String)
            return false;
        std::string_view zi_key(ctx.nodes[zi_k].as.string.text, ctx.nodes[zi_k].as.string.length);
        if (zi_key != "__index")
            return false;
        return zi_index_zero(ctx.block_statements[zi_mt.first_item + 1]);
    };
    for (uint32_t zi_li = 0; zi_li < ctx.nodes.size(); ++zi_li) {
        const auto &node = ctx.nodes[zi_li];
        if (node.type != NodeType::LocalDecl || node.as.local_decl.ident_count != 1)
            continue;
        uint32_t id_idx = ctx.block_statements[node.as.local_decl.first_ident];
        if (id_idx >= ctx.nodes.size() || ctx.nodes[id_idx].type != NodeType::Identifier)
            continue;
        std::string_view zi_nm(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
        uint32_t zi_own = owner_of_node(state, zi_li);
        uint32_t zi_init_target = id_idx;
        if (node.as.local_decl.value_count == 1) {
            if (!zi_setmetatable_zero(ctx.block_statements[node.as.local_decl.first_value]))
                continue;
        } else if (node.as.local_decl.value_count == 0) {
            uint32_t zi_decls = 0;
            for (uint32_t zi_d = 0; zi_d < ctx.nodes.size(); ++zi_d) {
                if (ctx.nodes[zi_d].type != NodeType::LocalDecl || owner_of_node(state, zi_d) != zi_own)
                    continue;
                for (uint32_t zi_di = 0; zi_di < ctx.nodes[zi_d].as.local_decl.ident_count; ++zi_di) {
                    uint32_t zi_id = ctx.block_statements[ctx.nodes[zi_d].as.local_decl.first_ident + zi_di];
                    if (zi_id < ctx.nodes.size() && ctx.nodes[zi_id].type == NodeType::Identifier
                        && std::string_view(ctx.nodes[zi_id].as.ident.name, ctx.nodes[zi_id].as.ident.length) == zi_nm)
                        ++zi_decls;
                }
            }
            if (zi_decls != 1)
                continue;
            uint32_t zi_assigns = 0;
            bool zi_assign_ok = true;
            uint32_t zi_assign_target = 0xFFFFFFFF;
            for (uint32_t zi_a = 0; zi_a < ctx.nodes.size(); ++zi_a) {
                if (ctx.nodes[zi_a].type != NodeType::Assignment || owner_of_node(state, zi_a) != zi_own)
                    continue;
                const auto &zi_as = ctx.nodes[zi_a].as.assign;
                for (uint32_t zi_t = 0; zi_t < zi_as.target_count; ++zi_t) {
                    uint32_t zi_tg = ctx.block_statements[zi_as.first_target + zi_t];
                    if (zi_tg >= ctx.nodes.size() || ctx.nodes[zi_tg].type != NodeType::Identifier
                        || ctx.nodes[zi_tg].as.ident.is_global
                        || std::string_view(ctx.nodes[zi_tg].as.ident.name, ctx.nodes[zi_tg].as.ident.length) != zi_nm)
                        continue;
                    ++zi_assigns;
                    if (zi_as.target_count == 1 && zi_as.value_count == 1
                        && zi_setmetatable_zero(ctx.block_statements[zi_as.first_value]))
                        zi_assign_target = zi_tg;
                    else
                        zi_assign_ok = false;
                }
            }
            if (!zi_assign_ok || zi_assigns != 1 || zi_assign_target == 0xFFFFFFFF)
                continue;
            zi_init_target = zi_assign_target;
        } else {
            continue;
        }
        bool zi_escapes = false;
        for (uint32_t zi_u = 0; zi_u < ctx.nodes.size() && !zi_escapes; ++zi_u) {
            if (ctx.nodes[zi_u].type != NodeType::Identifier || zi_u == id_idx || zi_u == zi_init_target)
                continue;
            if (std::string_view(ctx.nodes[zi_u].as.ident.name, ctx.nodes[zi_u].as.ident.length) != zi_nm)
                continue;
            if (zi_table_pos[zi_u])
                continue;
            if (zi_return_pos[zi_u] && owner_of_node(state, zi_u) == zi_own)
                continue;
            zi_escapes = true;
        }
        if (zi_escapes)
            continue;
        state.zero_index_tables.insert({ zi_own, zi_nm });
    }
    for (const auto &node : ctx.nodes) {
        if (node.type != NodeType::LocalDecl)
            continue;
        if (node.as.local_decl.ident_count != 1 || node.as.local_decl.value_count != 1)
            continue;
        uint32_t id_idx = ctx.block_statements[node.as.local_decl.first_ident];
        uint32_t val_idx = ctx.block_statements[node.as.local_decl.first_value];
        if (ctx.nodes[id_idx].type != NodeType::Identifier)
            continue;
        std::string_view nm(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
        if (ctx.nodes[val_idx].type != NodeType::TableConstructor)
            continue;
        auto rit_a = reassigned_names.find(owner_of_node(state, id_idx));
        if (rit_a != reassigned_names.end() && rit_a->second.count(nm))
            continue;
        const auto &tc = ctx.nodes[val_idx].as.table_cons;
        if (tc.count == 0)
            continue;

        std::map<std::string_view, bool> field_numeric;
        std::set<std::string_view> all_fields;
        bool first = true;
        bool valid = true;
        for (uint32_t ei = 0; ei < tc.count && valid; ++ei) {
            uint32_t ev = ctx.block_statements[tc.first_item + ei * 2 + 1];
            if (ctx.nodes[ev].type != NodeType::TableConstructor) {
                valid = false;
                break;
            }
            const auto &inner = ctx.nodes[ev].as.table_cons;
            std::set<std::string_view> entry_fields;
            for (uint32_t fi = 0; fi < inner.count; ++fi) {
                uint32_t fk = ctx.block_statements[inner.first_item + fi * 2];
                uint32_t fv = ctx.block_statements[inner.first_item + fi * 2 + 1];
                if (fk >= ctx.nodes.size() || ctx.nodes[fk].type != NodeType::String)
                    continue;
                std::string_view fname(ctx.nodes[fk].as.string.text, ctx.nodes[fk].as.string.length);
                entry_fields.insert(fname);
                bool is_num = yields_number(ctx, state, fv, nullptr);
                if (!is_num && ctx.nodes[fv].type == NodeType::Identifier) {

                    std::string_view vname(ctx.nodes[fv].as.ident.name, ctx.nodes[fv].as.ident.length);
                    for (const auto &nd : ctx.nodes) {
                        if (nd.type != NodeType::LocalDecl)
                            continue;
                        for (uint32_t ii = 0; ii < nd.as.local_decl.ident_count; ++ii) {
                            uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident + ii];
                            if (ctx.nodes[idi].type != NodeType::Identifier)
                                continue;
                            if (std::string_view(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length) != vname)
                                continue;
                            uint32_t vi = (ii < nd.as.local_decl.value_count)
                                ? ctx.block_statements[nd.as.local_decl.first_value + ii]
                                : 0xFFFFFFFF;
                            if (vi != 0xFFFFFFFF && yields_number(ctx, state, vi, &known_numbers)) {
                                is_num = true;
                                break;
                            }
                        }
                        if (is_num)
                            break;
                    }
                }
                if (first)
                    field_numeric[fname] = is_num;
                else if (field_numeric.count(fname) && field_numeric[fname] && !is_num)
                    field_numeric[fname] = false;
            }
            if (first)
                all_fields = entry_fields;
            else {
                std::set<std::string_view> intersect;
                for (auto &f : all_fields)
                    if (entry_fields.count(f))
                        intersect.insert(f);
                all_fields = intersect;
            }
            first = false;
        }
        if (valid && !all_fields.empty()) {
            std::set<std::string_view> numeric_fields;
            for (auto &f : all_fields) {
                auto it = field_numeric.find(f);
                if (it != field_numeric.end() && it->second)
                    numeric_fields.insert(it->first);
            }
            if (!numeric_fields.empty()) {
                state.numeric_table_fields[{ owner_of_node(state, id_idx), nm }] = numeric_fields;

                for (auto &fld : numeric_fields) {
                    if (state.string_pool_index.find(fld) == state.string_pool_index.end()) {
                        state.string_pool_index[fld] = state.string_pool.size();
                        state.string_pool.push_back(fld);
                    }
                }
            }
        }
    }
    for (const auto &node : ctx.nodes) {
        if (node.type != NodeType::LocalDecl)
            continue;
        if (node.as.local_decl.ident_count != 1 || node.as.local_decl.value_count != 1)
            continue;
        uint32_t id_idx = ctx.block_statements[node.as.local_decl.first_ident];
        uint32_t val_idx = ctx.block_statements[node.as.local_decl.first_value];
        if (id_idx >= ctx.nodes.size() || val_idx >= ctx.nodes.size())
            continue;
        if (ctx.nodes[id_idx].type != NodeType::Identifier)
            continue;
        std::string_view nm(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
        if (ctx.nodes[val_idx].type != NodeType::TableConstructor)
            continue;
        auto rit_b = reassigned_names.find(owner_of_node(state, id_idx));
        if (rit_b != reassigned_names.end() && rit_b->second.count(nm))
            continue;
        if (state.numeric_table_fields.count({ owner_of_node(state, id_idx), nm }))
            continue;
        const auto &tc = ctx.nodes[val_idx].as.table_cons;
        if (tc.count == 0)
            continue;

        std::set<std::string_view> numeric_fields;
        bool valid = true;
        for (uint32_t ei = 0; ei < tc.count && valid; ++ei) {
            uint32_t fk = ctx.block_statements[tc.first_item + ei * 2];
            uint32_t fv = ctx.block_statements[tc.first_item + ei * 2 + 1];
            if (fk >= ctx.nodes.size() || fv >= ctx.nodes.size()) {
                valid = false;
                break;
            }
            if (ctx.nodes[fk].type == NodeType::String) {
                std::string_view fname(ctx.nodes[fk].as.string.text, ctx.nodes[fk].as.string.length);
                if (yields_number(ctx, state, fv, &known_numbers))
                    numeric_fields.insert(fname);
            } else if (!yields_number(ctx, state, fv, &known_numbers)) {
                valid = false;
            }
        }

        if (valid && !numeric_fields.empty()) {
            state.numeric_table_fields[{ owner_of_node(state, id_idx), nm }] = numeric_fields;
            for (auto &fld : numeric_fields) {
                if (state.string_pool_index.find(fld) == state.string_pool_index.end()) {
                    state.string_pool_index[fld] = state.string_pool.size();
                    state.string_pool.push_back(fld);
                }
            }
        }
    }
    std::unordered_map<std::string_view, std::vector<uint32_t>> local_decl_by_pname;
    local_decl_by_pname.reserve(1024);
    for (uint32_t idx = 0; idx < ctx.nodes.size(); ++idx) {
        const auto &nd2 = ctx.nodes[idx];
        if (nd2.type != NodeType::LocalDecl)
            continue;
        if (nd2.as.local_decl.ident_count != 1 || nd2.as.local_decl.value_count != 1)
            continue;
        uint32_t id_idx = ctx.block_statements[nd2.as.local_decl.first_ident];
        uint32_t val_idx = ctx.block_statements[nd2.as.local_decl.first_value];
        if (id_idx >= ctx.nodes.size() || val_idx >= ctx.nodes.size())
            continue;
        if (ctx.nodes[id_idx].type != NodeType::Identifier)
            continue;
        if (ctx.nodes[val_idx].type != NodeType::TableAccess)
            continue;
        uint32_t tbl = ctx.nodes[val_idx].as.table_access.table;
        if (tbl >= ctx.nodes.size() || ctx.nodes[tbl].type != NodeType::Identifier)
            continue;
        std::string_view pname(ctx.nodes[tbl].as.ident.name, ctx.nodes[tbl].as.ident.length);
        local_decl_by_pname[pname].push_back(idx);
    }
    std::unordered_map<std::string_view, std::vector<uint32_t>> binary_op_by_sname;
    binary_op_by_sname.reserve(1024);
    for (uint32_t idx = 0; idx < ctx.nodes.size(); ++idx) {
        const auto &bn = ctx.nodes[idx];
        if (bn.type != NodeType::BinaryOp)
            continue;
        std::function<void(uint32_t, std::vector<std::string_view> &)> collect_snames
            = [&](uint32_t side, std::vector<std::string_view> &out) {
                  if (side >= ctx.nodes.size())
                      return;
                  const auto &sn = ctx.nodes[side];
                  if (sn.type == NodeType::TableAccess) {
                      uint32_t stbl = sn.as.table_access.table;
                      if (stbl < ctx.nodes.size() && ctx.nodes[stbl].type == NodeType::Identifier) {
                          if (sn.as.table_access.key < ctx.nodes.size()
                              && ctx.nodes[sn.as.table_access.key].type == NodeType::String) {
                              std::string_view sname(ctx.nodes[stbl].as.ident.name, ctx.nodes[stbl].as.ident.length);
                              out.push_back(sname);
                          }
                      }
                  } else if (sn.type == NodeType::ParenExpression) {
                      collect_snames(sn.as.paren_expr.expr, out);
                  }
              };
        std::vector<std::string_view> snames;
        collect_snames(bn.as.bin_op.left, snames);
        collect_snames(bn.as.bin_op.right, snames);
        for (auto &sname : snames) {
            binary_op_by_sname[sname].push_back(idx);
        }
    }

    for (uint32_t nd_idx = 0; nd_idx < ctx.nodes.size(); ++nd_idx) {
        const auto &nd = ctx.nodes[nd_idx];
        if (nd.type != NodeType::FunctionDef)
            continue;
        std::set<std::string_view> func_params;
        for (size_t p = 0; p < nd.as.func_def.param_count; ++p) {
            uint32_t pi = ctx.block_statements[nd.as.func_def.first_param + p];
            if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier) {
                func_params.insert(std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length));
            }
        }
        if (func_params.empty())
            continue;
        std::map<std::string_view, std::string_view> local_to_param;
        for (auto &pname : func_params) {
            auto it = local_decl_by_pname.find(pname);
            if (it == local_decl_by_pname.end())
                continue;
            for (uint32_t scan_idx : it->second) {
                const auto &scan = ctx.nodes[scan_idx];
                if (scan.type != NodeType::LocalDecl)
                    continue;
                if (scan.as.local_decl.ident_count != 1 || scan.as.local_decl.value_count != 1)
                    continue;
                uint32_t id_idx = ctx.block_statements[scan.as.local_decl.first_ident];
                uint32_t val_idx = ctx.block_statements[scan.as.local_decl.first_value];
                if (id_idx >= ctx.nodes.size() || val_idx >= ctx.nodes.size())
                    continue;
                if (ctx.nodes[id_idx].type != NodeType::Identifier)
                    continue;
                if (ctx.nodes[val_idx].type != NodeType::TableAccess)
                    continue;
                uint32_t tbl = ctx.nodes[val_idx].as.table_access.table;
                if (tbl >= ctx.nodes.size() || ctx.nodes[tbl].type != NodeType::Identifier)
                    continue;
                std::string_view pname(ctx.nodes[tbl].as.ident.name, ctx.nodes[tbl].as.ident.length);
                if (!func_params.count(pname))
                    continue;
                if (owner_of_node(state, scan_idx) != nd_idx)
                    continue;
                if (state.numeric_table_fields.count({ nd_idx, pname }))
                    continue;
                std::string_view lname(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                local_to_param[lname] = pname;
            }
        }
        if (local_to_param.empty())
            continue;
        std::map<std::string_view, std::set<std::string_view>> param_arith_fields;
        for (auto &kv : local_to_param) {
            auto it2 = binary_op_by_sname.find(kv.first);
            if (it2 == binary_op_by_sname.end())
                continue;
            for (uint32_t bn_idx : it2->second) {
                if (owner_of_node(state, bn_idx) != nd_idx)
                    continue;
                const auto &bn = ctx.nodes[bn_idx];
                if (bn.type != NodeType::BinaryOp)
                    continue;
                std::function<void(uint32_t)> check_side;
                check_side = [&](uint32_t side_idx) {
                    if (side_idx >= ctx.nodes.size())
                        return;
                    const auto &sn = ctx.nodes[side_idx];
                    if (sn.type == NodeType::TableAccess) {
                        uint32_t stbl = sn.as.table_access.table;
                        if (stbl < ctx.nodes.size() && ctx.nodes[stbl].type == NodeType::Identifier) {
                            std::string_view sname(ctx.nodes[stbl].as.ident.name, ctx.nodes[stbl].as.ident.length);
                            auto it = local_to_param.find(sname);
                            if (it != local_to_param.end()) {
                                if (sn.as.table_access.key < ctx.nodes.size()
                                    && ctx.nodes[sn.as.table_access.key].type == NodeType::String) {
                                    std::string_view fname(ctx.nodes[sn.as.table_access.key].as.string.text,
                                        ctx.nodes[sn.as.table_access.key].as.string.length);
                                    param_arith_fields[it->second].insert(fname);
                                }
                            }
                        }
                    } else if (sn.type == NodeType::ParenExpression) {
                        check_side(sn.as.paren_expr.expr);
                    }
                };
                check_side(bn.as.bin_op.left);
                check_side(bn.as.bin_op.right);
            }
        }
        for (auto &[pn, fields] : param_arith_fields) {
            auto rit_c1 = reassigned_names.find(nd_idx);
            bool pn_reassigned = rit_c1 != reassigned_names.end() && rit_c1->second.count(pn);
            if (!fields.empty() && !pn_reassigned && !state.numeric_table_fields.count({ nd_idx, pn })) {
                state.numeric_table_fields[{ nd_idx, pn }] = fields;
                for (auto &fld : fields) {
                    if (state.string_pool_index.find(fld) == state.string_pool_index.end()) {
                        state.string_pool_index[fld] = state.string_pool.size();
                        state.string_pool.push_back(fld);
                    }
                }
            }
        }
        for (auto &[ln, pn] : local_to_param) {
            auto it = param_arith_fields.find(pn);
            if (it != param_arith_fields.end() && !it->second.empty()) {
                auto rit_c2 = reassigned_names.find(nd_idx);
                bool ln_reassigned = rit_c2 != reassigned_names.end() && rit_c2->second.count(ln);
                if (!ln_reassigned && !state.numeric_table_fields.count({ nd_idx, ln })) {
                    state.numeric_table_fields[{ nd_idx, ln }] = it->second;
                }
            }
        }
    }
    //------------------ drop a field from numeric_table_fields when a write stores a provable non-number, so reads error like Lua
    {
        std::set<std::string_view> captured_entry_names;
        for (const auto &node : ctx.nodes) {
            if (node.type != NodeType::LocalDecl)
                continue;
            for (uint32_t ii = 0; ii < node.as.local_decl.ident_count; ++ii) {
                uint32_t idi = ctx.block_statements[node.as.local_decl.first_ident + ii];
                if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier)
                    continue;
                if (!ctx.nodes[idi].as.ident.is_captured)
                    continue;
                std::string_view cn(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
                if (state.numeric_table_fields.count({ owner_of_node(state, idi), cn }))
                    captured_entry_names.insert(cn);
            }
        }
        auto drop_field = [&](uint32_t owner, std::string_view nm, std::string_view fld) {
            auto it = state.numeric_table_fields.find({ owner, nm });
            if (it != state.numeric_table_fields.end()) {
                it->second.erase(fld);
                if (it->second.empty())
                    state.numeric_table_fields.erase(it);
            }
        };
        for (const auto &node : ctx.nodes) {
            if (node.type != NodeType::Assignment)
                continue;
            for (uint32_t ti = 0; ti < node.as.assign.target_count; ++ti) {
                uint32_t tgt = ctx.block_statements[node.as.assign.first_target + ti];
                if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::TableAccess)
                    continue;
                uint32_t t_tbl = ctx.nodes[tgt].as.table_access.table;
                uint32_t t_key = ctx.nodes[tgt].as.table_access.key;
                if (t_tbl >= ctx.nodes.size() || ctx.nodes[t_tbl].type != NodeType::Identifier)
                    continue;
                if (ctx.nodes[t_tbl].as.ident.is_global)
                    continue;
                if (t_key >= ctx.nodes.size() || ctx.nodes[t_key].type != NodeType::String)
                    continue;
                uint32_t vi = (ti < node.as.assign.value_count) ? ctx.block_statements[node.as.assign.first_value + ti]
                                                                : 0xFFFFFFFF;
                if (vi != 0xFFFFFFFF && yields_number(ctx, state, vi, &known_numbers))
                    continue;
                std::string_view nm(ctx.nodes[t_tbl].as.ident.name, ctx.nodes[t_tbl].as.ident.length);
                std::string_view fld(ctx.nodes[t_key].as.string.text, ctx.nodes[t_key].as.string.length);
                drop_field(owner_of_node(state, tgt), nm, fld);
                if (captured_entry_names.count(nm)) {
                    for (auto eit = state.numeric_table_fields.begin(); eit != state.numeric_table_fields.end();) {
                        if (eit->first.second == nm) {
                            eit->second.erase(fld);
                            if (eit->second.empty()) {
                                eit = state.numeric_table_fields.erase(eit);
                                continue;
                            }
                        }
                        ++eit;
                    }
                }
            }
        }
    }
    {

        int safety2 = 100;
        bool changed2;
        do {
            changed2 = false;
            if (--safety2 <= 0)
                break;
            for (const auto &node : ctx.nodes) {
                if (node.type == NodeType::LocalDecl || node.type == NodeType::GlobalDeclStatement) {
                    if (node.type == NodeType::GlobalDeclStatement && node.as.global_decl.is_wildcard)
                        continue;
                    uint32_t ic = (node.type == NodeType::LocalDecl) ? node.as.local_decl.ident_count
                                                                     : node.as.global_decl.ident_count;
                    uint32_t fi = (node.type == NodeType::LocalDecl) ? node.as.local_decl.first_ident
                                                                     : node.as.global_decl.first_ident;
                    uint32_t fv = (node.type == NodeType::LocalDecl) ? node.as.local_decl.first_value
                                                                     : node.as.global_decl.first_value;
                    uint32_t vc = (node.type == NodeType::LocalDecl) ? node.as.local_decl.value_count
                                                                     : node.as.global_decl.value_count;
                    for (uint32_t ii = 0; ii < ic; ++ii) {
                        uint32_t idi = ctx.block_statements[fi + ii];
                        std::string_view nm(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
                        uint32_t vi = (ii < vc) ? ctx.block_statements[fv + ii] : 0xFFFFFFFF;
                        if (disqualified.count(nm)) {
                            if (known_numbers.erase(nm))
                                changed2 = true;
                        } else if (ctx.nodes[idi].as.ident.is_captured || ctx.nodes[idi].as.ident.is_global) {
                            disqualified.insert(nm);
                            if (known_numbers.erase(nm))
                                changed2 = true;
                        } else if (yields_number(ctx, state, vi, &known_numbers)) {
                            if (known_numbers.insert(nm).second)
                                changed2 = true;
                        } else {
                            disqualified.insert(nm);
                            if (known_numbers.erase(nm))
                                changed2 = true;
                        }
                    }
                } else if (node.type == NodeType::Assignment) {
                    for (uint32_t ii = 0; ii < node.as.assign.target_count; ++ii) {
                        uint32_t ti = ctx.block_statements[node.as.assign.first_target + ii];
                        const auto &tn = ctx.nodes[ti];
                        if (tn.type == NodeType::Identifier) {
                            std::string_view nm(tn.as.ident.name, tn.as.ident.length);
                            uint32_t vi = (ii < node.as.assign.value_count)
                                ? ctx.block_statements[node.as.assign.first_value + ii]
                                : 0xFFFFFFFF;
                            if (disqualified.count(nm)) {
                                if (known_numbers.erase(nm))
                                    changed2 = true;
                            } else if (tn.as.ident.is_global) {
                                disqualified.insert(nm);
                                if (known_numbers.erase(nm))
                                    changed2 = true;
                            } else if (yields_number(ctx, state, vi, &known_numbers)) {
                                if (!disqualified.count(nm) && known_numbers.insert(nm).second)
                                    changed2 = true;
                            } else {
                                disqualified.insert(nm);
                                if (known_numbers.erase(nm))
                                    changed2 = true;
                            }
                        }
                    }
                } else if (node.type == NodeType::GenericForStatement) {
                    for (uint32_t ii = 0; ii < node.as.generic_for.var_count; ++ii) {
                        uint32_t vi = ctx.block_statements[node.as.generic_for.first_var + ii];
                        if (vi < ctx.nodes.size() && ctx.nodes[vi].type == NodeType::Identifier) {
                            std::string_view nm(ctx.nodes[vi].as.ident.name, ctx.nodes[vi].as.ident.length);
                            disqualified.insert(nm);
                            if (known_numbers.erase(nm))
                                changed2 = true;
                        }
                    }
                }
            }
        } while (changed2);
    }
    //------------------ numeric table fields require a non-escaping table with only literal-key field accesses
    {
        std::vector<uint32_t> parent(ctx.nodes.size(), 0xFFFFFFFF);
        std::function<void(uint32_t, uint32_t)> link = [&](uint32_t ni, uint32_t par) {
            if (ni == 0xFFFFFFFF || ni >= ctx.nodes.size())
                return;
            if (par != 0xFFFFFFFF && parent[ni] == 0xFFFFFFFF)
                parent[ni] = par;
            const auto &n = ctx.nodes[ni];
            auto ch = [&](uint32_t c) { link(c, ni); };
            if (n.type == NodeType::Block) {
                for (uint32_t i = 0; i < n.as.block.count; ++i)
                    ch(ctx.block_statements[n.as.block.first_statement + i]);
            } else if (n.type == NodeType::LocalDecl || n.type == NodeType::GlobalDeclStatement
                || n.type == NodeType::Assignment) {
                uint32_t v_count = (n.type == NodeType::LocalDecl)
                    ? n.as.local_decl.value_count
                    : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.value_count
                                                                 : n.as.assign.value_count);
                uint32_t f_value = (n.type == NodeType::LocalDecl)
                    ? n.as.local_decl.first_value
                    : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_value
                                                                 : n.as.assign.first_value);
                uint32_t id_count = (n.type == NodeType::LocalDecl)
                    ? n.as.local_decl.ident_count
                    : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.ident_count
                                                                 : n.as.assign.target_count);
                uint32_t f_ident = (n.type == NodeType::LocalDecl)
                    ? n.as.local_decl.first_ident
                    : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_ident
                                                                 : n.as.assign.first_target);
                for (uint32_t i = 0; i < id_count; ++i)
                    ch(ctx.block_statements[f_ident + i]);
                for (uint32_t i = 0; i < v_count; ++i)
                    ch(ctx.block_statements[f_value + i]);
            } else if (n.type == NodeType::BinaryOp) {
                ch(n.as.bin_op.left);
                ch(n.as.bin_op.right);
            } else if (n.type == NodeType::UnaryOp) {
                ch(n.as.unary_op.expr);
            } else if (n.type == NodeType::CallExpression) {
                ch(n.as.call_expr.target);
                for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
                    ch(ctx.block_statements[n.as.call_expr.first_arg + i]);
            } else if (n.type == NodeType::IntrinsicCall) {
                for (uint32_t i = 0; i < n.as.intrinsic_call.arg_count; ++i)
                    ch(ctx.block_statements[n.as.intrinsic_call.first_arg + i]);
            } else if (n.type == NodeType::IfStatement) {
                ch(n.as.if_stmt.condition);
                ch(n.as.if_stmt.then_block);
                ch(n.as.if_stmt.else_block);
            } else if (n.type == NodeType::WhileStatement) {
                ch(n.as.while_stmt.condition);
                ch(n.as.while_stmt.body_block);
            } else if (n.type == NodeType::RepeatStatement) {
                ch(n.as.repeat_stmt.body_block);
                ch(n.as.repeat_stmt.condition);
            } else if (n.type == NodeType::ForStatement) {
                ch(n.as.for_stmt.start_expr);
                ch(n.as.for_stmt.limit_expr);
                ch(n.as.for_stmt.step_expr);
                ch(n.as.for_stmt.body_block);
            } else if (n.type == NodeType::GenericForStatement) {
                for (uint32_t i = 0; i < n.as.generic_for.iter_count; ++i)
                    ch(ctx.block_statements[n.as.generic_for.first_iter + i]);
                ch(n.as.generic_for.body_block);
            } else if (n.type == NodeType::DoStatement) {
                ch(n.as.do_stmt.body_block);
            } else if (n.type == NodeType::TableConstructor) {
                for (uint32_t i = 0; i < n.as.table_cons.count; ++i) {
                    ch(ctx.block_statements[n.as.table_cons.first_item + i * 2]);
                    ch(ctx.block_statements[n.as.table_cons.first_item + i * 2 + 1]);
                }
            } else if (n.type == NodeType::TableAccess) {
                ch(n.as.table_access.table);
                ch(n.as.table_access.key);
            } else if (n.type == NodeType::ReturnStatement) {
                for (uint32_t i = 0; i < n.as.return_stmt.value_count; ++i)
                    ch(ctx.block_statements[n.as.return_stmt.first_value + i]);
            } else if (n.type == NodeType::FunctionDef) {
                ch(n.as.func_def.body_block);
            } else if (n.type == NodeType::ParenExpression) {
                ch(n.as.paren_expr.expr);
            }
        };
        link(root_node, 0xFFFFFFFF);

        std::vector<uint8_t> decl_ident(ctx.nodes.size(), 0);
        std::vector<uint8_t> assign_target(ctx.nodes.size(), 0);
        std::vector<uint8_t> escape_ident(ctx.nodes.size(), 0);
        std::map<std::pair<uint32_t, std::string_view>, int> decl_count;
        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            const auto &n = ctx.nodes[i];
            if (n.type == NodeType::LocalDecl) {
                for (uint32_t j = 0; j < n.as.local_decl.ident_count; ++j) {
                    uint32_t id = ctx.block_statements[n.as.local_decl.first_ident + j];
                    if (id < ctx.nodes.size() && ctx.nodes[id].type == NodeType::Identifier) {
                        decl_ident[id] = 1;
                        decl_count[{ owner_of_node(state, i),
                            std::string_view(ctx.nodes[id].as.ident.name, ctx.nodes[id].as.ident.length) }]++;
                    }
                }
            } else if (n.type == NodeType::Assignment) {
                for (uint32_t j = 0; j < n.as.assign.target_count; ++j) {
                    uint32_t tgt = ctx.block_statements[n.as.assign.first_target + j];
                    if (tgt < ctx.nodes.size())
                        assign_target[tgt] = 1;
                }
            } else if (n.type == NodeType::FunctionDef) {
                for (uint32_t j = 0; j < n.as.func_def.param_count; ++j) {
                    uint32_t pi = ctx.block_statements[n.as.func_def.first_param + j];
                    if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier)
                        decl_ident[pi] = 1;
                }
            }
        }
        auto mark_arg_escape = [&](uint32_t arg) {
            while (arg < ctx.nodes.size() && ctx.nodes[arg].type == NodeType::ParenExpression)
                arg = ctx.nodes[arg].as.paren_expr.expr;
            if (arg < ctx.nodes.size() && ctx.nodes[arg].type == NodeType::Identifier)
                escape_ident[arg] = 1;
        };
        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            const auto &n = ctx.nodes[i];
            if (n.type == NodeType::CallExpression) {
                uint32_t tgt = n.as.call_expr.target;
                while (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::ParenExpression)
                    tgt = ctx.nodes[tgt].as.paren_expr.expr;
                if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier)
                    escape_ident[tgt] = 1;
                for (uint32_t j = 0; j < n.as.call_expr.arg_count; ++j)
                    mark_arg_escape(ctx.block_statements[n.as.call_expr.first_arg + j]);
            } else if (n.type == NodeType::IntrinsicCall) {
                for (uint32_t j = 0; j < n.as.intrinsic_call.arg_count; ++j)
                    mark_arg_escape(ctx.block_statements[n.as.intrinsic_call.first_arg + j]);
            }
        }

        std::vector<std::pair<uint32_t, std::string_view>> keys;
        keys.reserve(state.numeric_table_fields.size());
        for (const auto &kv : state.numeric_table_fields)
            keys.push_back(kv.first);
        for (const auto &key : keys) {
            uint32_t owner = key.first;
            std::string_view nm = key.second;
            bool bad = false;
            if (owner != 0xFFFFFFFF && owner < ctx.nodes.size()
                && ctx.nodes[owner].type == NodeType::FunctionDef) {
                const auto &fd = ctx.nodes[owner].as.func_def;
                for (uint32_t p = 0; p < fd.param_count; ++p) {
                    uint32_t pi = ctx.block_statements[fd.first_param + p];
                    if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier
                        && std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length) == nm) {
                        bad = true;
                        break;
                    }
                }
            }
            auto dc = decl_count.find(key);
            if (dc == decl_count.end() || dc->second != 1)
                bad = true;
            if (!bad) {
                for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
                    if (ctx.nodes[i].type != NodeType::Identifier)
                        continue;
                    const auto &id = ctx.nodes[i].as.ident;
                    if (id.is_global)
                        continue;
                    if (std::string_view(id.name, id.length) != nm)
                        continue;
                    if (decl_ident[i])
                        continue;
                    if (assign_target[i] || id.is_captured || escape_ident[i]
                        || owner_of_node(state, i) != owner) {
                        bad = true;
                        break;
                    }
                    uint32_t par = parent[i];
                    if (par == 0xFFFFFFFF || par >= ctx.nodes.size()) {
                        bad = true;
                        break;
                    }
                    const auto &pn = ctx.nodes[par];
                    if (pn.type == NodeType::TableAccess && pn.as.table_access.table == i) {
                        uint32_t kidx = pn.as.table_access.key;
                        if (kidx >= ctx.nodes.size() || ctx.nodes[kidx].type != NodeType::String) {
                            bad = true;
                            break;
                        }
                        continue;
                    }
                    bad = true;
                    break;
                }
            }
            if (bad)
                state.numeric_table_fields.erase(key);
        }
        bool fields_changed;
        int field_guard = 100;
        do {
            fields_changed = false;
            if (--field_guard <= 0)
                break;
            for (const auto &node : ctx.nodes) {
                if (node.type != NodeType::Assignment)
                    continue;
                for (uint32_t ti = 0; ti < node.as.assign.target_count; ++ti) {
                    uint32_t tgt = ctx.block_statements[node.as.assign.first_target + ti];
                    if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::TableAccess)
                        continue;
                    uint32_t t_tbl = ctx.nodes[tgt].as.table_access.table;
                    uint32_t t_key = ctx.nodes[tgt].as.table_access.key;
                    if (t_tbl >= ctx.nodes.size() || ctx.nodes[t_tbl].type != NodeType::Identifier)
                        continue;
                    if (ctx.nodes[t_tbl].as.ident.is_global)
                        continue;
                    if (t_key >= ctx.nodes.size() || ctx.nodes[t_key].type != NodeType::String)
                        continue;
                    uint32_t vi = (ti < node.as.assign.value_count)
                        ? ctx.block_statements[node.as.assign.first_value + ti]
                        : 0xFFFFFFFF;
                    if (vi != 0xFFFFFFFF && yields_number(ctx, state, vi, nullptr))
                        continue;
                    std::string_view nm(ctx.nodes[t_tbl].as.ident.name, ctx.nodes[t_tbl].as.ident.length);
                    std::string_view fld(ctx.nodes[t_key].as.string.text, ctx.nodes[t_key].as.string.length);
                    auto it = state.numeric_table_fields.find({ owner_of_node(state, tgt), nm });
                    if (it != state.numeric_table_fields.end() && it->second.erase(fld)) {
                        fields_changed = true;
                        if (it->second.empty()) {
                            state.numeric_table_fields.erase(it);
                        }
                    }
                }
            }
        } while (fields_changed);
    }
}

//------------------ pass_arena: escaping variables and arena-safe table sizing
void pass_arena(const ASTContext &ctx, AnalysisState &state, uint32_t root_node) {
    state.escaping_vars.clear();
    state.arena_safe_table_nodes.clear();
    state.arena_table_sizes.clear();

    for (uint32_t fi = 0; fi < ctx.nodes.size(); ++fi) {
        const auto &fn = ctx.nodes[fi];
        if (fn.type != NodeType::FunctionDef)
            continue;
        uint32_t body = fn.as.func_def.body_block;
        if (body == 0xFFFFFFFF || body >= ctx.nodes.size())
            continue;

        struct LocalTable {
            std::string_view name;
            uint32_t decl_node;
            uint32_t ctor_node;
        };

        std::vector<LocalTable> local_tables;

        std::function<void(uint32_t)> walk_body = [&](uint32_t block_idx) {
            if (block_idx == 0xFFFFFFFF || block_idx >= ctx.nodes.size())
                return;
            const auto &blk = ctx.nodes[block_idx];
            if (blk.type != NodeType::Block)
                return;
            for (uint32_t si = 0; si < blk.as.block.count; ++si) {
                uint32_t stmt = ctx.block_statements[blk.as.block.first_statement + si];
                if (stmt >= ctx.nodes.size())
                    continue;
                const auto &sn = ctx.nodes[stmt];
                if (sn.type == NodeType::LocalDecl) {
                    for (uint32_t li = 0; li < sn.as.local_decl.ident_count; ++li) {
                        uint32_t id_idx = ctx.block_statements[sn.as.local_decl.first_ident + li];
                        if (id_idx >= ctx.nodes.size() || ctx.nodes[id_idx].type != NodeType::Identifier)
                            continue;
                        if (ctx.nodes[id_idx].as.ident.is_captured || ctx.nodes[id_idx].as.ident.is_global)
                            continue;
                        std::string_view name(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                        if (li < sn.as.local_decl.value_count) {
                            uint32_t val_idx = ctx.block_statements[sn.as.local_decl.first_value + li];
                            if (val_idx < ctx.nodes.size() && ctx.nodes[val_idx].type == NodeType::TableConstructor) {
                                local_tables.push_back({ name, stmt, val_idx });
                            }
                        }
                    }
                } else if (sn.type == NodeType::Block) {
                    walk_body(stmt);
                } else if (sn.type == NodeType::IfStatement) {
                    walk_body(sn.as.if_stmt.then_block);
                    walk_body(sn.as.if_stmt.else_block);
                } else if (sn.type == NodeType::WhileStatement) {
                    walk_body(sn.as.while_stmt.body_block);
                } else if (sn.type == NodeType::RepeatStatement) {
                    walk_body(sn.as.repeat_stmt.body_block);
                } else if (sn.type == NodeType::ForStatement) {
                    walk_body(sn.as.for_stmt.body_block);
                } else if (sn.type == NodeType::GenericForStatement) {
                    walk_body(sn.as.generic_for.body_block);
                } else if (sn.type == NodeType::FunctionDef) {
                } else if (sn.type == NodeType::DoStatement) {
                    walk_body(sn.as.do_stmt.body_block);
                }
            }
        };
        walk_body(body);

        if (local_tables.empty())
            continue;

        for (auto &lt : local_tables) {
            bool escapes = false;

            std::function<void(uint32_t)> check_escape = [&](uint32_t block_idx) {
                if (escapes || block_idx == 0xFFFFFFFF || block_idx >= ctx.nodes.size())
                    return;
                const auto &blk = ctx.nodes[block_idx];
                if (blk.type != NodeType::Block)
                    return;
                for (uint32_t si = 0; si < blk.as.block.count; ++si) {
                    if (escapes)
                        return;
                    uint32_t stmt = ctx.block_statements[blk.as.block.first_statement + si];
                    if (stmt >= ctx.nodes.size())
                        continue;
                    const auto &sn = ctx.nodes[stmt];
                    std::function<bool(uint32_t)> refs_var = [&](uint32_t n_idx) -> bool {
                        if (n_idx >= ctx.nodes.size())
                            return false;
                        const auto &n = ctx.nodes[n_idx];

                        if (n.type == NodeType::Identifier) {
                            return std::string_view(n.as.ident.name, n.as.ident.length) == lt.name;
                        }
                        if (n.type == NodeType::TableAccess)
                            return refs_var(n.as.table_access.table) || refs_var(n.as.table_access.key);
                        if (n.type == NodeType::ParenExpression)
                            return refs_var(n.as.paren_expr.expr);
                        if (n.type == NodeType::UnaryOp)
                            return refs_var(n.as.unary_op.expr);
                        if (n.type == NodeType::BinaryOp)
                            return refs_var(n.as.bin_op.left) || refs_var(n.as.bin_op.right);
                        if (n.type == NodeType::CallExpression) {
                            if (refs_var(n.as.call_expr.target))
                                return true;
                            for (uint32_t ai = 0; ai < n.as.call_expr.arg_count; ++ai) {
                                if (refs_var(ctx.block_statements[n.as.call_expr.first_arg + ai]))
                                    return true;
                            }
                            return false;
                        }
                        if (n.type == NodeType::TableConstructor) {
                            for (uint32_t ei = 0; ei < n.as.table_cons.count; ++ei) {
                                if (refs_var(ctx.block_statements[n.as.table_cons.first_item + ei * 2])
                                    || refs_var(ctx.block_statements[n.as.table_cons.first_item + ei * 2 + 1]))
                                    return true;
                            }
                            return false;
                        }
                        if (n.type == NodeType::IntrinsicCall) {
                            for (uint32_t ai = 0; ai < n.as.intrinsic_call.arg_count; ++ai) {
                                if (refs_var(ctx.block_statements[n.as.intrinsic_call.first_arg + ai]))
                                    return true;
                            }
                            return false;
                        }
                        return false;
                    };
                    std::function<bool(uint32_t)> flows_ref = [&](uint32_t n_idx) -> bool {
                        if (n_idx >= ctx.nodes.size())
                            return false;
                        const auto &n = ctx.nodes[n_idx];
                        if (n.type == NodeType::Identifier)
                            return std::string_view(n.as.ident.name, n.as.ident.length) == lt.name;
                        if (n.type == NodeType::ParenExpression)
                            return flows_ref(n.as.paren_expr.expr);
                        if (n.type == NodeType::TableConstructor) {
                            for (uint32_t ei = 0; ei < n.as.table_cons.count; ++ei) {
                                if (flows_ref(ctx.block_statements[n.as.table_cons.first_item + ei * 2])
                                    || flows_ref(ctx.block_statements[n.as.table_cons.first_item + ei * 2 + 1]))
                                    return true;
                            }
                            return false;
                        }
                        if (n.type == NodeType::CallExpression) {
                            if (flows_ref(n.as.call_expr.target))
                                return true;
                            for (uint32_t ai = 0; ai < n.as.call_expr.arg_count; ++ai) {
                                if (flows_ref(ctx.block_statements[n.as.call_expr.first_arg + ai]))
                                    return true;
                            }
                            return false;
                        }
                        return false;
                    };

                    if (sn.type == NodeType::ReturnStatement) {
                        for (uint32_t ri = 0; ri < sn.as.return_stmt.value_count; ++ri) {
                            uint32_t v_idx = ctx.block_statements[sn.as.return_stmt.first_value + ri];
                            if (refs_var(v_idx)) {
                                escapes = true;
                                return;
                            }
                        }
                    }

                    if (sn.type == NodeType::Assignment || sn.type == NodeType::GlobalDeclStatement) {
                        uint32_t t_count = (sn.type == NodeType::GlobalDeclStatement) ? sn.as.global_decl.ident_count
                                                                                      : sn.as.assign.target_count;
                        uint32_t first_t = (sn.type == NodeType::GlobalDeclStatement) ? sn.as.global_decl.first_ident
                                                                                      : sn.as.assign.first_target;
                        for (uint32_t ti = 0; ti < t_count; ++ti) {
                            uint32_t tgt = ctx.block_statements[first_t + ti];
                            if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier
                                && ctx.nodes[tgt].as.ident.is_global) {
                                uint32_t v_count = (sn.type == NodeType::GlobalDeclStatement)
                                    ? sn.as.global_decl.value_count
                                    : sn.as.assign.value_count;
                                uint32_t first_v = (sn.type == NodeType::GlobalDeclStatement)
                                    ? sn.as.global_decl.first_value
                                    : sn.as.assign.first_value;
                                if (ti < v_count) {
                                    uint32_t v_idx = ctx.block_statements[first_v + ti];
                                    if (refs_var(v_idx)) {
                                        escapes = true;
                                        return;
                                    }
                                }
                            }
                        }
                    }

                    if (sn.type == NodeType::LocalDecl) {
                        for (uint32_t li = 0; li < sn.as.local_decl.ident_count; ++li) {
                            uint32_t id_idx = ctx.block_statements[sn.as.local_decl.first_ident + li];
                            if (id_idx < ctx.nodes.size() && ctx.nodes[id_idx].type == NodeType::Identifier) {
                                std::string_view tname(
                                    ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                                if (li < sn.as.local_decl.value_count) {
                                    uint32_t v_idx = ctx.block_statements[sn.as.local_decl.first_value + li];
                                    if (refs_var(v_idx) && state.escaping_vars.count(tname)) {
                                        escapes = true;
                                        return;
                                    }
                                }
                            }
                        }
                    }
                    if (sn.type == NodeType::Assignment) {
                        for (uint32_t ti = 0; ti < sn.as.assign.target_count; ++ti) {
                            uint32_t tgt = ctx.block_statements[sn.as.assign.first_target + ti];
                            if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier
                                && !ctx.nodes[tgt].as.ident.is_global) {
                                std::string_view tname(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
                                if (ti < sn.as.assign.value_count) {
                                    uint32_t v_idx = ctx.block_statements[sn.as.assign.first_value + ti];
                                    if (refs_var(v_idx) && state.escaping_vars.count(tname)) {
                                        escapes = true;
                                        return;
                                    }
                                }
                            }
                        }
                    }

                    if (sn.type == NodeType::LocalDecl || sn.type == NodeType::Assignment) {
                        uint32_t v_count = (sn.type == NodeType::LocalDecl) ? sn.as.local_decl.value_count
                                                                            : sn.as.assign.value_count;
                        uint32_t first_v = (sn.type == NodeType::LocalDecl) ? sn.as.local_decl.first_value
                                                                            : sn.as.assign.first_value;
                        for (uint32_t vi = 0; vi < v_count; ++vi) {
                            uint32_t v_idx = ctx.block_statements[first_v + vi];
                            if (flows_ref(v_idx)) {
                                escapes = true;
                                return;
                            }
                        }
                        if (sn.type == NodeType::Assignment) {
                            for (uint32_t ti = 0; ti < sn.as.assign.target_count; ++ti) {
                                uint32_t tgt = ctx.block_statements[sn.as.assign.first_target + ti];
                                if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::TableAccess) {
                                    for (uint32_t vi = 0; vi < v_count; ++vi) {
                                        if (flows_ref(ctx.block_statements[first_v + vi])) {
                                            escapes = true;
                                            return;
                                        }
                                    }
                                }
                            }
                        }
                    }

                    if (sn.type == NodeType::CallExpression) {
                        for (uint32_t ai = 0; ai < sn.as.call_expr.arg_count; ++ai) {
                            uint32_t a_idx = ctx.block_statements[sn.as.call_expr.first_arg + ai];
                            if (refs_var(a_idx)) {
                                escapes = true;
                                return;
                            }
                        }
                    }

                    if (sn.type == NodeType::Block) {
                        check_escape(stmt);
                        continue;
                    }
                    if (sn.type == NodeType::IfStatement) {
                        check_escape(sn.as.if_stmt.then_block);
                        check_escape(sn.as.if_stmt.else_block);
                        continue;
                    }
                    if (sn.type == NodeType::WhileStatement) {
                        check_escape(sn.as.while_stmt.body_block);
                        continue;
                    }
                    if (sn.type == NodeType::RepeatStatement) {
                        check_escape(sn.as.repeat_stmt.body_block);
                        continue;
                    }
                    if (sn.type == NodeType::ForStatement) {
                        check_escape(sn.as.for_stmt.body_block);
                        continue;
                    }
                    if (sn.type == NodeType::GenericForStatement) {
                        check_escape(sn.as.generic_for.body_block);
                        continue;
                    }
                    if (sn.type == NodeType::DoStatement) {
                        check_escape(sn.as.do_stmt.body_block);
                        continue;
                    }
                    if (sn.type == NodeType::FunctionDef) {
                        continue;
                    }
                }
            };
            check_escape(body);

            if (!escapes) {
                for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
                    const auto &n = ctx.nodes[ni];
                    if (n.type == NodeType::Identifier && n.as.ident.is_captured
                        && std::string_view(n.as.ident.name, n.as.ident.length) == lt.name) {
                        escapes = true;
                        break;
                    }
                }
            }

            if (!escapes) {
                bool might_grow = false;
                std::function<void(uint32_t)> check_growth = [&](uint32_t block_idx) {
                    if (might_grow || block_idx == 0xFFFFFFFF || block_idx >= ctx.nodes.size())
                        return;
                    const auto &blk = ctx.nodes[block_idx];
                    if (blk.type != NodeType::Block)
                        return;
                    for (uint32_t si = 0; si < blk.as.block.count; ++si) {
                        if (might_grow)
                            return;
                        uint32_t stmt = ctx.block_statements[blk.as.block.first_statement + si];
                        if (stmt >= ctx.nodes.size())
                            continue;
                        const auto &sn = ctx.nodes[stmt];
                        auto check_target = [&](uint32_t tgt_idx) {
                            if (tgt_idx >= ctx.nodes.size())
                                return;
                            const auto &tn = ctx.nodes[tgt_idx];
                            if (tn.type == NodeType::TableAccess) {
                                if (tn.as.table_access.table < ctx.nodes.size()
                                    && ctx.nodes[tn.as.table_access.table].type == NodeType::Identifier) {
                                    std::string_view tname(ctx.nodes[tn.as.table_access.table].as.ident.name,
                                        ctx.nodes[tn.as.table_access.table].as.ident.length);
                                    if (tname == lt.name)
                                        might_grow = true;
                                }
                            }
                        };
                        if (sn.type == NodeType::Assignment) {
                            for (uint32_t ti = 0; ti < sn.as.assign.target_count; ++ti)
                                check_target(ctx.block_statements[sn.as.assign.first_target + ti]);
                        }
                        if (sn.type == NodeType::Block)
                            check_growth(stmt);
                        else if (sn.type == NodeType::IfStatement) {
                            check_growth(sn.as.if_stmt.then_block);
                            check_growth(sn.as.if_stmt.else_block);
                        } else if (sn.type == NodeType::WhileStatement)
                            check_growth(sn.as.while_stmt.body_block);
                        else if (sn.type == NodeType::RepeatStatement)
                            check_growth(sn.as.repeat_stmt.body_block);
                        else if (sn.type == NodeType::ForStatement)
                            check_growth(sn.as.for_stmt.body_block);
                        else if (sn.type == NodeType::GenericForStatement)
                            check_growth(sn.as.generic_for.body_block);
                        else if (sn.type == NodeType::DoStatement)
                            check_growth(sn.as.do_stmt.body_block);
                    }
                };
                check_growth(body);

                if (!might_grow) {
                    state.arena_safe_table_nodes.insert(lt.ctor_node);
                    state.escaping_vars.erase(lt.name);
                } else {
                    state.escaping_vars.insert(lt.name);
                }
            } else {
                state.escaping_vars.insert(lt.name);
            }
        }

        uint32_t total_arena = 0;
        for (uint32_t node_idx : state.arena_safe_table_nodes) {
            const auto &tc = ctx.nodes[node_idx];
            if (tc.type != NodeType::TableConstructor)
                continue;
            size_t arr_count = 0;
            size_t hash_count = 0;
            for (uint32_t ei = 0; ei < tc.as.table_cons.count; ++ei) {
                uint32_t k_idx = ctx.block_statements[tc.as.table_cons.first_item + ei * 2];
                if (k_idx == 0xFFFFFFFF) {
                    arr_count++;
                } else {
                    hash_count++;
                }
            }
            if (state.table_presize.count(node_idx)) {
                arr_count = 16;
            }
            constexpr size_t HDR = sizeof(clx::LTable);
            constexpr size_t TVAL = sizeof(clx::TValue);
            constexpr size_t VT = sizeof(clx::ValueType);
            constexpr size_t HENTRY = sizeof(clx::HashEntry);
            constexpr size_t EXT = sizeof(clx::LTableExt);
            if (arr_count < CLX_ARENA_DEFAULT_FIELDS)
                arr_count = CLX_ARENA_DEFAULT_FIELDS;
            if (hash_count < CLX_ARENA_DEFAULT_FIELDS)
                hash_count = CLX_ARENA_DEFAULT_FIELDS;
            size_t aligned_arr = ((TVAL * arr_count + 7) & ~static_cast<size_t>(7));
            size_t aligned_types = ((VT * arr_count + 7) & ~static_cast<size_t>(7));
            size_t aligned_hash = ((HENTRY * hash_count + 7) & ~static_cast<size_t>(7));
            total_arena += static_cast<uint32_t>(HDR + aligned_arr + aligned_types + aligned_hash + EXT);
        }
        if (total_arena > 0) {
            state.arena_table_sizes[fi] = total_arena;
        }
    }
}

}
