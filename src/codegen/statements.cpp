// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  statements.cpp · Statements & function defs│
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

//------------------ emitLabelStatement: handles NodeType::LabelStatement
void CodeEmitter::emitLabelStatement(const ASTNode &node, uint32_t node_idx) {
    uint32_t name_idx = node.as.label_stmt.name_ident;
    std::string_view lname(ctx.nodes[name_idx].as.ident.name, ctx.nodes[name_idx].as.ident.length);

    out << "clx_lbl_" << lname << "_" << node_idx << ":;\n";
}

//------------------ emitGotoStatement: handles NodeType::GotoStatement
void CodeEmitter::emitGotoStatement(const ASTNode &node, uint32_t node_idx) {
    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
    uint32_t name_idx = node.as.goto_stmt.name_ident;
    std::string_view lname(ctx.nodes[name_idx].as.ident.name, ctx.nodes[name_idx].as.ident.length);

    uint32_t target_label = state.goto_targets[node_idx];
    out << "goto clx_lbl_" << lname << "_" << target_label << ";\n";
}

//------------------ same_expr: structural equality of two expression subtrees, used to prove a swap's key pairing
static bool same_expr(const ASTContext &ctx, uint32_t a, uint32_t b) {
    if (a == b)
        return true;
    if (a >= ctx.nodes.size() || b >= ctx.nodes.size())
        return false;
    const ASTNode &x = ctx.nodes[a];
    const ASTNode &y = ctx.nodes[b];
    if (x.type != y.type)
        return false;
    switch (x.type) {
    case NodeType::Identifier:
        return std::string_view(x.as.ident.name, x.as.ident.length)
            == std::string_view(y.as.ident.name, y.as.ident.length);
    case NodeType::Number:
        return x.as.number.val == y.as.number.val;
    case NodeType::Integer:
        return x.as.integer.val == y.as.integer.val;
    case NodeType::BinaryOp:
        return x.as.bin_op.op == y.as.bin_op.op && same_expr(ctx, x.as.bin_op.left, y.as.bin_op.left)
            && same_expr(ctx, x.as.bin_op.right, y.as.bin_op.right);
    case NodeType::UnaryOp:
        return x.as.unary_op.op == y.as.unary_op.op && same_expr(ctx, x.as.unary_op.expr, y.as.unary_op.expr);
    case NodeType::ParenExpression:
        return same_expr(ctx, x.as.paren_expr.expr, y.as.paren_expr.expr);
    default:
        return false;
    }
}

//------------------ try_match_swap_idiom: true when pos..pos+2 of a block swap two slots of one hoisted table
bool CodeEmitter::try_match_swap_idiom(uint32_t block_idx, uint32_t pos, SwapIdiomMatch &m) {
    if (block_idx >= ctx.nodes.size() || ctx.nodes[block_idx].type != NodeType::Block)
        return false;
    const ASTNode &blk = ctx.nodes[block_idx];
    if (pos + 2 >= blk.as.block.count)
        return false;
    uint32_t a = ctx.block_statements[blk.as.block.first_statement + pos];
    uint32_t b = ctx.block_statements[blk.as.block.first_statement + pos + 1];
    uint32_t c = ctx.block_statements[blk.as.block.first_statement + pos + 2];
    if (a >= ctx.nodes.size() || b >= ctx.nodes.size() || c >= ctx.nodes.size())
        return false;
    const ASTNode &na = ctx.nodes[a];
    const ASTNode &nb = ctx.nodes[b];
    const ASTNode &nc = ctx.nodes[c];
    //------------------ shape: `local x = A[i]` then `A[j] = A[k]` then `A[l] = x`
    if (na.type != NodeType::LocalDecl || nb.type != NodeType::Assignment || nc.type != NodeType::Assignment)
        return false;
    if (state.dead_stmts.count(a))
        return false;
    if (na.as.local_decl.ident_count != 1 || na.as.local_decl.value_count != 1)
        return false;
    if (nb.as.assign.target_count != 1 || nb.as.assign.value_count != 1)
        return false;
    if (nc.as.assign.target_count != 1 || nc.as.assign.value_count != 1)
        return false;
    uint32_t temp_id = ctx.block_statements[na.as.local_decl.first_ident];
    uint32_t va = ctx.block_statements[na.as.local_decl.first_value];
    uint32_t tb = ctx.block_statements[nb.as.assign.first_target];
    uint32_t vb = ctx.block_statements[nb.as.assign.first_value];
    uint32_t tc = ctx.block_statements[nc.as.assign.first_target];
    uint32_t vc = ctx.block_statements[nc.as.assign.first_value];
    if (temp_id >= ctx.nodes.size() || va >= ctx.nodes.size() || tb >= ctx.nodes.size() || vb >= ctx.nodes.size()
        || tc >= ctx.nodes.size() || vc >= ctx.nodes.size())
        return false;
    if (ctx.nodes[temp_id].type != NodeType::Identifier)
        return false;
    if (ctx.nodes[temp_id].as.ident.is_captured || ctx.nodes[temp_id].as.ident.is_global)
        return false;
    if (ctx.nodes[va].type != NodeType::TableAccess || ctx.nodes[tb].type != NodeType::TableAccess
        || ctx.nodes[vb].type != NodeType::TableAccess || ctx.nodes[tc].type != NodeType::TableAccess)
        return false;
    if (ctx.nodes[vc].type != NodeType::Identifier || ctx.nodes[vc].as.ident.is_global)
        return false;
    std::string_view temp_name(ctx.nodes[temp_id].as.ident.name, ctx.nodes[temp_id].as.ident.length);
    if (temp_name != std::string_view(ctx.nodes[vc].as.ident.name, ctx.nodes[vc].as.ident.length))
        return false;
    //------------------ all four accesses must name the same hoisted table
    uint32_t tbls[4] = { ctx.nodes[va].as.table_access.table, ctx.nodes[tb].as.table_access.table,
        ctx.nodes[vb].as.table_access.table, ctx.nodes[tc].as.table_access.table };
    for (uint32_t ti : tbls) {
        if (ti >= ctx.nodes.size() || ctx.nodes[ti].type != NodeType::Identifier || ctx.nodes[ti].as.ident.is_global)
            return false;
    }
    std::string_view tn(ctx.nodes[tbls[0]].as.ident.name, ctx.nodes[tbls[0]].as.ident.length);
    for (uint32_t ti : tbls) {
        if (std::string_view(ctx.nodes[ti].as.ident.name, ctx.nodes[ti].as.ident.length) != tn)
            return false;
    }
    if (hoisted_table_ptr(tbls[0]).empty())
        return false;
    uint32_t k_read = ctx.nodes[va].as.table_access.key;
    uint32_t k_tgt_b = ctx.nodes[tb].as.table_access.key;
    uint32_t k_val_b = ctx.nodes[vb].as.table_access.key;
    uint32_t k_tgt_c = ctx.nodes[tc].as.table_access.key;
    for (uint32_t k : { k_read, k_tgt_b, k_val_b, k_tgt_c }) {
        if (k >= ctx.nodes.size() || !is_purely_integer_expr(ctx, state, k))
            return false;
    }
    //------------------ the stores must target exactly the two slots that were read, or it is not a swap
    if (!same_expr(ctx, k_read, k_tgt_b) || !same_expr(ctx, k_val_b, k_tgt_c))
        return false;
    //------------------ the temp must not be referenced anywhere else in this block subtree
    if (count_ident_uses(ctx, block_idx, temp_name, temp_id, vc) != 0)
        return false;
    m.temp_ident = temp_id;
    m.table_ident = tbls[0];
    m.read_a = va;
    m.read_b = vb;
    m.key_a = k_read;
    m.key_b = k_val_b;
    return true;
}

//------------------ emit_swap_idiom: raw two-slot exchange on a hoisted array, generic stores when out of the array part
void CodeEmitter::emit_swap_idiom(const SwapIdiomMatch &m, uint32_t tag) {
    const std::string s = std::to_string(tag);
    out << "{ clx::LTable* _sw" << s << " = " << hoisted_table_ptr(m.table_ident) << "; int64_t _sa" << s
        << " = static_cast<int64_t>(";
    emit_native(m.key_a);
    out << "); int64_t _sb" << s << " = static_cast<int64_t>(";
    emit_native(m.key_b);
    out << "); if ((static_cast<uint64_t>(_sa" << s << ") - 1) < _sw" << s << "->array_size && (static_cast<uint64_t>(_sb" << s
        << ") - 1) < _sw" << s << "->array_size) [[likely]] {"
        << " clx::TValue _v1" << s << " = _sw" << s << "->array[_sa" << s << " - 1];"
        << " clx::ValueType _y1" << s << " = _sw" << s << "->array_types[_sa" << s << " - 1];"
        << " clx::TValue _v2" << s << " = _sw" << s << "->array[_sb" << s << " - 1];"
        << " clx::ValueType _y2" << s << " = _sw" << s << "->array_types[_sb" << s << " - 1];"
        << " clx::gc_barrier_table(L, _sw" << s << ", _v2" << s << ", _y2" << s << ");"
        << " clx::gc_barrier_table(L, _sw" << s << ", _v1" << s << ", _y1" << s << ");"
        << " _sw" << s << "->array[_sa" << s << " - 1] = _v2" << s << ";"
        << " _sw" << s << "->array_types[_sa" << s << " - 1] = _y2" << s << ";"
        << " _sw" << s << "->array[_sb" << s << " - 1] = _v1" << s << ";"
        << " _sw" << s << "->array_types[_sb" << s << " - 1] = _y1" << s << ";"
        << " clx::table_hint_on_array_write(_sw" << s << ", static_cast<size_t>(_sa" << s << " - 1), _y2" << s
        << "); clx::table_hint_on_array_write(_sw" << s << ", static_cast<size_t>(_sb" << s << " - 1), _y1"
        << s << "); } else [[unlikely]] {"
        << " clx::LValue _f1" << s << " = ";
    emit_node(m.read_a);
    out << "; clx::LValue _f2" << s << " = ";
    emit_node(m.read_b);
    out << "; clx::LValue _tb" << s << " = clx::LValue(clx::ValueType::Table, _sw" << s << ");"
        << " clx::table_set(L, _tb" << s << ", clx::LValue(static_cast<int64_t>(_sa" << s << ")), _f2" << s << ");"
        << " clx::table_set(L, _tb" << s << ", clx::LValue(static_cast<int64_t>(_sb" << s << ")), _f1" << s << ");"
        << " } }\n";
}

//------------------ try_match_two_temp_swap: recognize two local reads followed by their crossed stores.
bool CodeEmitter::try_match_two_temp_swap(uint32_t block_idx, uint32_t pos, TwoTempSwapMatch &m) {
    if (block_idx >= ctx.nodes.size() || ctx.nodes[block_idx].type != NodeType::Block)
        return false;
    const auto &block = ctx.nodes[block_idx].as.block;
    if (pos + 3 >= block.count)
        return false;
    uint32_t stmts[4];
    for (uint32_t i = 0; i < 4; ++i) {
        stmts[i] = ctx.block_statements[block.first_statement + pos + i];
        if (stmts[i] >= ctx.nodes.size() || state.dead_stmts.count(stmts[i]))
            return false;
    }
    const auto &a = ctx.nodes[stmts[0]];
    const auto &b = ctx.nodes[stmts[1]];
    const auto &c = ctx.nodes[stmts[2]];
    const auto &d = ctx.nodes[stmts[3]];
    if (a.type != NodeType::LocalDecl || b.type != NodeType::LocalDecl
        || c.type != NodeType::Assignment || d.type != NodeType::Assignment
        || a.as.local_decl.ident_count != 1 || a.as.local_decl.value_count != 1
        || b.as.local_decl.ident_count != 1 || b.as.local_decl.value_count != 1
        || c.as.assign.target_count != 1 || c.as.assign.value_count != 1
        || d.as.assign.target_count != 1 || d.as.assign.value_count != 1)
        return false;
    uint32_t ids[2] = { ctx.block_statements[a.as.local_decl.first_ident], ctx.block_statements[b.as.local_decl.first_ident] };
    uint32_t reads[2] = { ctx.block_statements[a.as.local_decl.first_value], ctx.block_statements[b.as.local_decl.first_value] };
    uint32_t targets[2] = { ctx.block_statements[c.as.assign.first_target], ctx.block_statements[d.as.assign.first_target] };
    uint32_t values[2] = { ctx.block_statements[c.as.assign.first_value], ctx.block_statements[d.as.assign.first_value] };
    for (uint32_t i = 0; i < 2; ++i) {
        if (ids[i] >= ctx.nodes.size() || reads[i] >= ctx.nodes.size() || targets[i] >= ctx.nodes.size()
            || values[i] >= ctx.nodes.size() || ctx.nodes[ids[i]].type != NodeType::Identifier
            || ctx.nodes[ids[i]].as.ident.is_global || ctx.nodes[ids[i]].as.ident.is_captured
            || ctx.nodes[ids[i]].as.ident.attr != Attribute::None
            || ctx.nodes[reads[i]].type != NodeType::TableAccess || ctx.nodes[targets[i]].type != NodeType::TableAccess
            || ctx.nodes[values[i]].type != NodeType::Identifier || ctx.nodes[values[i]].as.ident.is_global
            || ctx.nodes[values[i]].as.ident.is_captured)
            return false;
    }
    auto name = [&](uint32_t id) { return std::string_view(ctx.nodes[id].as.ident.name, ctx.nodes[id].as.ident.length); };
    if (name(ids[0]) == name(ids[1]) || name(values[0]) != name(ids[1]) || name(values[1]) != name(ids[0]))
        return false;
    uint32_t base = ctx.nodes[reads[0]].as.table_access.table;
    if (base >= ctx.nodes.size() || ctx.nodes[base].type != NodeType::Identifier
        || ctx.nodes[base].as.ident.is_global || ctx.nodes[base].as.ident.is_captured
        || hoisted_table_ptr(base).empty() || name(base) == name(ids[0]) || name(base) == name(ids[1]))
        return false;
    for (uint32_t i = 0; i < 2; ++i) {
        uint32_t rb = ctx.nodes[reads[i]].as.table_access.table;
        uint32_t tb = ctx.nodes[targets[i]].as.table_access.table;
        uint32_t rk = ctx.nodes[reads[i]].as.table_access.key;
        uint32_t tk = ctx.nodes[targets[i]].as.table_access.key;
        if (rb >= ctx.nodes.size() || tb >= ctx.nodes.size() || rk >= ctx.nodes.size() || tk >= ctx.nodes.size()
            || ctx.nodes[rb].type != NodeType::Identifier || ctx.nodes[tb].type != NodeType::Identifier
            || ctx.nodes[rb].as.ident.is_global || ctx.nodes[tb].as.ident.is_global
            || name(rb) != name(base) || name(tb) != name(base)
            || ctx.nodes[rk].type != NodeType::Identifier || ctx.nodes[rk].as.ident.is_global
            || ctx.nodes[rk].as.ident.is_captured || name(rk) == name(ids[0]) || name(rk) == name(ids[1])
            || !same_expr(ctx, rk, tk))
            return false;
    }
    if (count_ident_uses(ctx, block_idx, name(ids[0]), ids[0], values[1]) != 0
        || count_ident_uses(ctx, block_idx, name(ids[1]), ids[1], values[0]) != 0)
        return false;
    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::RepeatStatement && node.as.repeat_stmt.body_block == block_idx
            && (count_ident_uses(ctx, node.as.repeat_stmt.condition, name(ids[0]), ids[0], values[1]) != 0
                || count_ident_uses(ctx, node.as.repeat_stmt.condition, name(ids[1]), ids[1], values[0]) != 0))
            return false;
    }
    m.table_ident = base;
    m.key_a = ctx.nodes[reads[0]].as.table_access.key;
    m.key_b = ctx.nodes[reads[1]].as.table_access.key;
    return true;
}

//------------------ emit_two_temp_swap: exchange present slots, otherwise preserve the original operation order.
void CodeEmitter::emit_two_temp_swap(const TwoTempSwapMatch &m, uint32_t tag) {
    const std::string s = std::to_string(tag);
    out << "{ clx::LTable* _tw" << s << " = " << hoisted_table_ptr(m.table_ident) << "; clx::LValue _ka" << s << " = ";
    emit_node(m.key_a);
    out << "; clx::LValue _kb" << s << " = ";
    emit_node(m.key_b);
    out << "; uint64_t _ia" << s << " = _ka" << s << ".type == clx::ValueType::Int64 ? static_cast<uint64_t>(_ka" << s
        << ".val.payload.i64) - 1 : UINT64_MAX; uint64_t _ib" << s
        << " = _kb" << s << ".type == clx::ValueType::Int64 ? static_cast<uint64_t>(_kb" << s
        << ".val.payload.i64) - 1 : UINT64_MAX; if (_ia" << s << " < _tw" << s << "->array_size && _ib" << s
        << " < _tw" << s << "->array_size && _tw" << s << "->array_types[_ia" << s << "] != clx::ValueType::Nil && _tw"
        << s << "->array_types[_ib" << s << "] != clx::ValueType::Nil) [[likely]] { clx::TValue _va" << s << " = _tw"
        << s << "->array[_ia" << s << "]; clx::TValue _vb" << s << " = _tw" << s << "->array[_ib" << s
        << "]; clx::ValueType _ta" << s << " = _tw" << s << "->array_types[_ia" << s << "]; clx::ValueType _tb" << s
        << " = _tw" << s << "->array_types[_ib" << s << "]; clx::gc_barrier_table(L, _tw" << s << ", _va" << s
        << ", _ta" << s << "); clx::gc_barrier_table(L, _tw" << s << ", _vb" << s << ", _tb" << s << "); _tw" << s
        << "->array[_ia" << s << "] = _vb" << s << "; _tw" << s << "->array_types[_ia" << s << "] = _tb" << s
        << "; _tw" << s << "->array[_ib" << s << "] = _va" << s << "; _tw" << s << "->array_types[_ib" << s
        << "] = _ta" << s << "; } else { clx::LValue _obj" << s << "(clx::ValueType::Table, _tw" << s
        << "); size_t _mark" << s << " = _fr.mark(); clx::LValue _va" << s << " = clx::table_get(L, _obj" << s
        << ", _ka" << s << "); _fr.push(_va" << s << "); clx::LValue _vb" << s << " = clx::table_get(L, _obj" << s
        << ", _kb" << s << "); _fr.push(_vb" << s << "); clx::table_set(L, _obj" << s << ", _ka" << s << ", _vb" << s
        << "); clx::table_set(L, _obj" << s << ", _kb" << s << ", _va" << s << "); _fr.restore(_mark" << s << "); } }\n";
}

//------------------ try_match_cmp_swap: true for `if (A[i] OP A[j]) swap-idiom` with OP in Lt/Gt/Le/Ge,
//------------------ both sides hoisted integer-indexed reads of one table, and the swap covering the same
//------------------ two slots (key sets must coincide; order is normalized through ord_l/ord_r).
bool CodeEmitter::try_match_cmp_swap(uint32_t if_idx, CmpSwapMatch &m) {
    if (if_idx >= ctx.nodes.size() || ctx.nodes[if_idx].type != NodeType::IfStatement)
        return false;
    const ASTNode &in = ctx.nodes[if_idx];
    if (in.as.if_stmt.else_block != 0xFFFFFFFF)
        return false;
    uint32_t cond = in.as.if_stmt.condition;
    while (cond != 0xFFFFFFFF && cond < ctx.nodes.size() && ctx.nodes[cond].type == NodeType::ParenExpression)
        cond = ctx.nodes[cond].as.paren_expr.expr;
    if (cond == 0xFFFFFFFF || cond >= ctx.nodes.size() || ctx.nodes[cond].type != NodeType::BinaryOp)
        return false;
    const ASTNode &bc = ctx.nodes[cond];
    int op = bc.as.bin_op.op;
    bool is_lt = op == static_cast<int>(BinaryOp::Lt) || op == static_cast<int>(BinaryOp::Gt);
    bool is_le = op == static_cast<int>(BinaryOp::Le) || op == static_cast<int>(BinaryOp::Ge);
    if (!is_lt && !is_le)
        return false;
    bool swapped = op == static_cast<int>(BinaryOp::Gt) || op == static_cast<int>(BinaryOp::Ge);
    uint32_t ord_l = swapped ? bc.as.bin_op.right : bc.as.bin_op.left;
    uint32_t ord_r = swapped ? bc.as.bin_op.left : bc.as.bin_op.right;
    if (ord_l >= ctx.nodes.size() || ord_r >= ctx.nodes.size())
        return false;
    const ASTNode &ln = ctx.nodes[ord_l];
    const ASTNode &rn = ctx.nodes[ord_r];
    if (ln.type != NodeType::TableAccess || rn.type != NodeType::TableAccess)
        return false;
    uint32_t lb = ln.as.table_access.table;
    uint32_t rb = rn.as.table_access.table;
    uint32_t lk = ln.as.table_access.key;
    uint32_t rk = rn.as.table_access.key;
    if (lb >= ctx.nodes.size() || rb >= ctx.nodes.size() || lk >= ctx.nodes.size() || rk >= ctx.nodes.size())
        return false;
    if (ctx.nodes[lb].type != NodeType::Identifier || ctx.nodes[rb].type != NodeType::Identifier)
        return false;
    if (ctx.nodes[lb].as.ident.is_global || ctx.nodes[rb].as.ident.is_global)
        return false;
    std::string_view ltn(ctx.nodes[lb].as.ident.name, ctx.nodes[lb].as.ident.length);
    std::string_view rtn(ctx.nodes[rb].as.ident.name, ctx.nodes[rb].as.ident.length);
    if (ltn != rtn)
        return false;
    if (!is_purely_integer_expr(ctx, state, lk) || !is_purely_integer_expr(ctx, state, rk))
        return false;
    if (hoisted_table_ptr(lb).empty())
        return false;
    uint32_t tb = in.as.if_stmt.then_block;
    if (tb == 0xFFFFFFFF || tb >= ctx.nodes.size() || ctx.nodes[tb].type != NodeType::Block)
        return false;
    if (ctx.nodes[tb].as.block.count != 3)
        return false;
    SwapIdiomMatch swm;
    if (!try_match_swap_idiom(tb, 0, swm))
        return false;
    uint32_t st = swm.table_ident;
    if (st >= ctx.nodes.size() || ctx.nodes[st].type != NodeType::Identifier)
        return false;
    std::string_view stn(ctx.nodes[st].as.ident.name, ctx.nodes[st].as.ident.length);
    if (stn != ltn)
        return false;
    bool straight = same_expr(ctx, lk, swm.key_a) && same_expr(ctx, rk, swm.key_b);
    bool crossed = same_expr(ctx, lk, swm.key_b) && same_expr(ctx, rk, swm.key_a);
    if (!straight && !crossed)
        return false;
    m.table_ident = lb;
    m.ord_l = ord_l;
    m.ord_r = ord_r;
    m.key_ol = lk;
    m.key_or = rk;
    m.cmp_op = is_lt ? static_cast<int>(BinaryOp::Lt) : static_cast<int>(BinaryOp::Le);
    m.cond_line = ctx.nodes[cond].line;
    m.body_line = ctx.nodes[tb].line;
    return true;
}

//------------------ emit_cmp_swap: one bounds/tag proof feeding a native compare and, when true, a raw two-slot exchange
void CodeEmitter::emit_cmp_swap(const CmpSwapMatch &m, uint32_t tag) {
    const std::string s = std::to_string(tag);
    const char *cmp = (m.cmp_op == static_cast<int>(BinaryOp::Le)) ? "<=" : "<";
    const char *fn = (m.cmp_op == static_cast<int>(BinaryOp::Le)) ? "le" : "lt";
    if (state.cmp_swap_fast_loop && !state.cmp_swap_arr.empty()) {
        out << "#line " << m.cond_line << " \"" << ctx.filename << "\"\n";
        out << "{ int64_t _cko1" << s << " = static_cast<int64_t>(";
        emit_native(m.key_ol);
        out << ");\nint64_t _cko2" << s << " = static_cast<int64_t>(";
        emit_native(m.key_or);
        out << ");\n";
        out << "if (" << state.cmp_swap_arr << "[_cko1" << s << " - 1].payload.i64 " << cmp << " "
            << state.cmp_swap_arr << "[_cko2" << s << " - 1].payload.i64) {\n";
        out << "int64_t _cst" << s << " = " << state.cmp_swap_arr << "[_cko1" << s << " - 1].payload.i64;\n";
        out << state.cmp_swap_arr << "[_cko1" << s << " - 1].payload.i64 = " << state.cmp_swap_arr << "[_cko2" << s
            << " - 1].payload.i64;\n";
        out << state.cmp_swap_arr << "[_cko2" << s << " - 1].payload.i64 = _cst" << s << ";\n}\n}\n";
        return;
    }
    out << "#line " << m.cond_line << " \"" << ctx.filename << "\"\n";
    out << "{ clx::LTable* _cs" << s << " = " << hoisted_table_ptr(m.table_ident) << ";\n";
    out << "int64_t _cko1" << s << " = static_cast<int64_t>(";
    emit_native(m.key_ol);
    out << ");\nint64_t _cko2" << s << " = static_cast<int64_t>(";
    emit_native(m.key_or);
    out << ");\n";
    //------------------ a loop-body swap cannot grow the array outside its slow path, so the headers are hoisted once
    bool _hoist_hdr = !state.cmp_swap_arr.empty();
    out << "auto" << (_hoist_hdr ? "& " : " ") << "_csarr" << s << " = "
        << (_hoist_hdr ? state.cmp_swap_arr : "_cs" + s + "->array") << ";\n";
    out << "auto" << (_hoist_hdr ? "& " : " ") << "_cstyp" << s << " = "
        << (_hoist_hdr ? state.cmp_swap_typ : "_cs" + s + "->array_types") << ";\n";
    out << "auto" << (_hoist_hdr ? "& " : " ") << "_cssz" << s << " = "
        << (_hoist_hdr ? state.cmp_swap_sz : "_cs" + s + "->array_size") << ";\n";
    out << "auto" << (_hoist_hdr ? "& " : " ") << "_cscap" << s << " = "
        << (_hoist_hdr ? state.cmp_swap_cap : "_cs" + s + "->array_cap") << ";\n";
    out << "bool _csgen" << s << " = true;\n";
    out << "if (_cko1" << s << " >= 1 && _cko2" << s << " >= 1 && static_cast<size_t>(_cko1" << s
        << ") <= _cssz" << s << " && static_cast<size_t>(_cko2" << s << ") <= _cssz" << s
        << " && static_cast<size_t>(_cko1" << s << ") <= _cscap" << s << " && static_cast<size_t>(_cko2" << s
        << ") <= _cscap" << s << ") [[likely]] {\n";
    out << "#line " << m.body_line << " \"" << ctx.filename << "\"\n";
    out << "clx::TValue _csv1" << s << " = _csarr" << s << "[_cko1" << s << " - 1];\n";
    out << "clx::ValueType _csy1" << s << " = _cstyp" << s << "[_cko1" << s << " - 1];\n";
    out << "clx::TValue _csv2" << s << " = _csarr" << s << "[_cko2" << s << " - 1];\n";
    out << "clx::ValueType _csy2" << s << " = _cstyp" << s << "[_cko2" << s << " - 1];\n";
    out << "if (_csy1" << s << " == clx::ValueType::Int64 && _csy2" << s << " == clx::ValueType::Int64) [[likely]] {\n";
    out << "if (_csv1" << s << ".payload.i64 " << cmp << " _csv2" << s << ".payload.i64) {\n";
    out << "int64_t _cst" << s << " = _csv1" << s << ".payload.i64;\n";
    out << "_csarr" << s << "[_cko1" << s << " - 1].payload.i64 = _csv2" << s << ".payload.i64;\n";
    out << "_csarr" << s << "[_cko2" << s << " - 1].payload.i64 = _cst" << s << ";\n";
    out << "}\n_csgen" << s << " = false;\n";
    out << "} else if ((_csy1" << s << " == clx::ValueType::Int64 || _csy1" << s << " == clx::ValueType::Double)"
        << " && (_csy2" << s << " == clx::ValueType::Int64 || _csy2" << s << " == clx::ValueType::Double)) {\n";
    out << "double _csd1" << s << " = (_csy1" << s << " == clx::ValueType::Int64"
        << " ? static_cast<double>(_csv1" << s << ".payload.i64) : _csv1" << s << ".payload.f64);\n";
    out << "double _csd2" << s << " = (_csy2" << s << " == clx::ValueType::Int64"
        << " ? static_cast<double>(_csv2" << s << ".payload.i64) : _csv2" << s << ".payload.f64);\n";
    out << "if (_csd1" << s << " " << cmp << " _csd2" << s << ") {\n";
    out << "_csarr" << s << "[_cko1" << s << " - 1] = _csv2" << s << ";\n";
    out << "_cstyp" << s << "[_cko1" << s << " - 1] = _csy2" << s << ";\n";
    out << "_csarr" << s << "[_cko2" << s << " - 1] = _csv1" << s << ";\n";
    out << "_cstyp" << s << "[_cko2" << s << " - 1] = _csy1" << s << ";\n";
    out << "clx::gc_barrier_table(L, _cs" << s << ", _csarr" << s << "[_cko1" << s << " - 1], _cstyp" << s << "[_cko1"
        << s << " - 1]);\n";
    out << "clx::gc_barrier_table(L, _cs" << s << ", _csarr" << s << "[_cko2" << s << " - 1], _cstyp" << s << "[_cko2"
        << s << " - 1]);\n";
    out << "}\n_csgen" << s << " = false;\n";
    out << "}\n}\n";
    out << "if (_csgen" << s << ") [[unlikely]] {\n";
    out << "L->current_site = " << emit_call_site(m.cond_line, false, false) << ";\n";
    out << "clx::LValue _cg1" << s << " = ";
    emit_node(m.ord_l);
    out << ";\nclx::LValue _cg2" << s << " = ";
    emit_node(m.ord_r);
    out << ";\nif (clx::" << fn << "(L, _cg1" << s << ", _cg2" << s << ").as_bool()) {\n";
    out << "clx::table_set(L, clx::LValue(clx::ValueType::Table, _cs" << s
        << "), clx::LValue(static_cast<int64_t>(_cko1" << s << ")), _cg2" << s << ");\n";
    out << "clx::table_set(L, clx::LValue(clx::ValueType::Table, _cs" << s
        << "), clx::LValue(static_cast<int64_t>(_cko2" << s << ")), _cg1" << s << ");\n";
    if (_hoist_hdr) {
        out << state.cmp_swap_arr << " = _cs" << s << "->array;\n";
        out << state.cmp_swap_typ << " = _cs" << s << "->array_types;\n";
        out << state.cmp_swap_sz << " = _cs" << s << "->array_size;\n";
        out << state.cmp_swap_cap << " = _cs" << s << "->array_cap;\n";
    }
    out << "}\n}\n}\n";
}

//------------------ body_uses_env: true when a native body can name a global, _ENV, or a closure (conservative on unknown nodes)
static bool body_uses_env(const ASTContext &ctx, uint32_t idx, int depth = 0) {
    if (depth > 48 || idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[idx];
    switch (n.type) {
    case NodeType::Identifier: {
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        return n.as.ident.is_global || nm == "_ENV";
    }
    case NodeType::Block:
        for (uint32_t i = 0; i < n.as.block.count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.block.first_statement + i], depth + 1))
                return true;
        return false;
    case NodeType::LocalDecl:
        for (uint32_t i = 0; i < n.as.local_decl.value_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.local_decl.first_value + i], depth + 1))
                return true;
        return false;
    case NodeType::GlobalDeclStatement:
        for (uint32_t i = 0; i < n.as.global_decl.value_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.global_decl.first_value + i], depth + 1))
                return true;
        return false;
    case NodeType::Assignment:
        for (uint32_t i = 0; i < n.as.assign.target_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.assign.first_target + i], depth + 1))
                return true;
        for (uint32_t i = 0; i < n.as.assign.value_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.assign.first_value + i], depth + 1))
                return true;
        return false;
    case NodeType::ReturnStatement:
        for (uint32_t i = 0; i < n.as.return_stmt.value_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.return_stmt.first_value + i], depth + 1))
                return true;
        return false;
    case NodeType::CallExpression:
        if (body_uses_env(ctx, n.as.call_expr.target, depth + 1))
            return true;
        for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.call_expr.first_arg + i], depth + 1))
                return true;
        return false;
    case NodeType::IntrinsicCall:
        for (uint32_t i = 0; i < n.as.intrinsic_call.arg_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.intrinsic_call.first_arg + i], depth + 1))
                return true;
        return false;
    case NodeType::BinaryOp:
        return body_uses_env(ctx, n.as.bin_op.left, depth + 1) || body_uses_env(ctx, n.as.bin_op.right, depth + 1);
    case NodeType::UnaryOp:
        return body_uses_env(ctx, n.as.unary_op.expr, depth + 1);
    case NodeType::ParenExpression:
        return body_uses_env(ctx, n.as.paren_expr.expr, depth + 1);
    case NodeType::TableAccess:
        return body_uses_env(ctx, n.as.table_access.table, depth + 1)
            || body_uses_env(ctx, n.as.table_access.key, depth + 1);
    case NodeType::TableConstructor:
        for (uint32_t i = 0; i < n.as.table_cons.count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.table_cons.first_item + i * 2], depth + 1)
                || body_uses_env(ctx, ctx.block_statements[n.as.table_cons.first_item + i * 2 + 1], depth + 1))
                return true;
        return false;
    case NodeType::IfStatement:
        return body_uses_env(ctx, n.as.if_stmt.condition, depth + 1)
            || body_uses_env(ctx, n.as.if_stmt.then_block, depth + 1)
            || (n.as.if_stmt.else_block != 0xFFFFFFFF && body_uses_env(ctx, n.as.if_stmt.else_block, depth + 1));
    case NodeType::WhileStatement:
        return body_uses_env(ctx, n.as.while_stmt.condition, depth + 1)
            || body_uses_env(ctx, n.as.while_stmt.body_block, depth + 1);
    case NodeType::RepeatStatement:
        return body_uses_env(ctx, n.as.repeat_stmt.condition, depth + 1)
            || body_uses_env(ctx, n.as.repeat_stmt.body_block, depth + 1);
    case NodeType::ForStatement:
        return body_uses_env(ctx, n.as.for_stmt.start_expr, depth + 1)
            || body_uses_env(ctx, n.as.for_stmt.limit_expr, depth + 1)
            || (n.as.for_stmt.step_expr != 0xFFFFFFFF && body_uses_env(ctx, n.as.for_stmt.step_expr, depth + 1))
            || body_uses_env(ctx, n.as.for_stmt.body_block, depth + 1);
    case NodeType::GenericForStatement:
        for (uint32_t i = 0; i < n.as.generic_for.iter_count; ++i)
            if (body_uses_env(ctx, ctx.block_statements[n.as.generic_for.first_iter + i], depth + 1))
                return true;
        return body_uses_env(ctx, n.as.generic_for.body_block, depth + 1);
    case NodeType::DoStatement:
        return body_uses_env(ctx, n.as.do_stmt.body_block, depth + 1);
    case NodeType::FunctionDef:
        return true;
    case NodeType::NilLiteral:
    case NodeType::TrueLiteral:
    case NodeType::FalseLiteral:
    case NodeType::Number:
    case NodeType::Integer:
    case NodeType::String:
    case NodeType::Vararg:
    case NodeType::BreakStatement:
    case NodeType::GotoStatement:
    case NodeType::LabelStatement:
        return false;
    default:
        return true;
    }
}

//------------------ guard_key_of: positive constant slot of a read that a statement guard can serve, else 0
static uint32_t guard_key_of(const ASTContext &ctx, uint32_t key_idx) {
    if (key_idx == 0xFFFFFFFF || key_idx >= ctx.nodes.size())
        return 0;
    const auto &n = ctx.nodes[key_idx];
    if (n.type == NodeType::Integer) {
        int64_t v = n.as.integer.val;
        if (v >= 1 && v <= 16)
            return static_cast<uint32_t>(v);
    } else if (n.type == NodeType::Number) {
        double v = n.as.number.val;
        if (v >= 1 && v <= 16 && v == static_cast<double>(static_cast<int64_t>(v)))
            return static_cast<uint32_t>(v);
    }
    return 0;
}

//------------------ collect_read_guard_sites: collects constant-index reads of one local table under a node
void CodeEmitter::collect_read_guard_sites(uint32_t idx, int depth,
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> &reads) {
    if (depth > 40 || idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return;
    const auto &n = ctx.nodes[idx];
    switch (n.type) {
    case NodeType::TableAccess: {
        uint32_t tb = n.as.table_access.table;
        uint32_t gk = guard_key_of(ctx, n.as.table_access.key);
        if (gk != 0 && tb < ctx.nodes.size() && ctx.nodes[tb].type == NodeType::Identifier) {
            const auto &id = ctx.nodes[tb].as.ident;
            std::string name(id.name, id.length);
            bool boxed = false;
            std::string_view cpp;
            if (!id.is_global && !id.is_captured && is_local(name, boxed, cpp) && !boxed
                && std::find(state.native_numbers.begin(), state.native_numbers.end(), name)
                    == state.native_numbers.end()
                && !state.hoisted_tables.count(name) && !state.pure_numeric_arrays.count(name)
                && !state.int_numeric_arrays.count(name))
                reads[name].push_back({ idx, gk });
        }
        collect_read_guard_sites(tb, depth + 1, reads);
        collect_read_guard_sites(n.as.table_access.key, depth + 1, reads);
        return;
    }
    case NodeType::BinaryOp:
        collect_read_guard_sites(n.as.bin_op.left, depth + 1, reads);
        collect_read_guard_sites(n.as.bin_op.right, depth + 1, reads);
        return;
    case NodeType::UnaryOp:
        collect_read_guard_sites(n.as.unary_op.expr, depth + 1, reads);
        return;
    case NodeType::ParenExpression:
        collect_read_guard_sites(n.as.paren_expr.expr, depth + 1, reads);
        return;
    case NodeType::CallExpression:
        collect_read_guard_sites(n.as.call_expr.target, depth + 1, reads);
        for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
            collect_read_guard_sites(ctx.block_statements[n.as.call_expr.first_arg + i], depth + 1, reads);
        return;
    case NodeType::IntrinsicCall:
        for (uint32_t i = 0; i < n.as.intrinsic_call.arg_count; ++i)
            collect_read_guard_sites(ctx.block_statements[n.as.intrinsic_call.first_arg + i], depth + 1, reads);
        return;
    case NodeType::TableConstructor:
        for (uint32_t i = 0; i < n.as.table_cons.count; ++i) {
            collect_read_guard_sites(ctx.block_statements[n.as.table_cons.first_item + i * 2], depth + 1, reads);
            collect_read_guard_sites(ctx.block_statements[n.as.table_cons.first_item + i * 2 + 1], depth + 1, reads);
        }
        return;
    default:
        return;
    }
}

//------------------ emit_statement_guards: one table + array_size guard for repeated constant-index reads
void CodeEmitter::emit_statement_guards(uint32_t stmt_idx, std::vector<uint32_t> &added) {
    if (stmt_idx >= ctx.nodes.size())
        return;
    const auto &st = ctx.nodes[stmt_idx];
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> reads;
    auto add_values = [&](uint32_t first, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i)
            collect_read_guard_sites(ctx.block_statements[first + i], 0, reads);
    };
    switch (st.type) {
    case NodeType::LocalDecl:
        add_values(st.as.local_decl.first_value, st.as.local_decl.value_count);
        break;
    case NodeType::GlobalDeclStatement:
        add_values(st.as.global_decl.first_value, st.as.global_decl.value_count);
        break;
    case NodeType::Assignment:
        add_values(st.as.assign.first_value, st.as.assign.value_count);
        for (uint32_t i = 0; i < st.as.assign.target_count; ++i)
            collect_read_guard_sites(ctx.block_statements[st.as.assign.first_target + i], 0, reads);
        break;
    case NodeType::ReturnStatement:
        add_values(st.as.return_stmt.first_value, st.as.return_stmt.value_count);
        break;
    case NodeType::CallExpression:
        collect_read_guard_sites(stmt_idx, 0, reads);
        break;
    default:
        return;
    }
    uint32_t _gi = 0;
    for (auto &kv : reads) {
        if (kv.second.size() < 2)
            continue;
        bool boxed = false;
        std::string_view cpp;
        if (!is_local(kv.first, boxed, cpp) || boxed)
            continue;
        uint32_t maxk = 0;
        for (auto &r : kv.second)
            maxk = std::max(maxk, r.second);
        std::string g = "_tg" + std::to_string(stmt_idx) + "_" + std::to_string(_gi);
        std::string v = "_tgv" + std::to_string(stmt_idx) + "_" + std::to_string(_gi);
        ++_gi;
        out << "clx::LTable* " << g << " = nullptr;\n";
        out << "{ clx::LValue " << v << " = l_" << cpp << "; if (" << v << ".type == clx::ValueType::Table) { " << g
            << " = static_cast<clx::LTable*>(" << v << ".as_pointer()); if (" << g << "->array_size < " << maxk
            << ") " << g << " = nullptr; } }\n";
        for (auto &r : kv.second) {
            state.table_read_guards[r.first] = g;
            added.push_back(r.first);
        }
    }
}

//------------------ emitBlock: handles NodeType::Block
void CodeEmitter::emitBlock(const ASTNode &node, uint32_t node_idx, DeferredBlockScope *def) {
    bool prev_skip_braces = state.skip_block_braces;
    state.skip_block_braces = false;
    if (!prev_skip_braces)
        out << "{\n";
    size_t prev_native_count = state.native_numbers.size();
    bool needs_guard = false;
    for (uint32_t i = 0; i < node.as.block.count; ++i) {
        uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + i];
        const auto &stmt = ctx.nodes[stmt_idx];
        if (stmt.type == NodeType::LocalDecl) {
            if (state.dead_stmts.count(stmt_idx))
                continue;
            //------------------ a temp consumed by swap fusion never exists, so it needs no scope guard
            SwapIdiomMatch _swm;
            if (try_match_swap_idiom(node_idx, i, _swm))
                continue;
            for (uint32_t j = 0; j < stmt.as.local_decl.ident_count; ++j) {
                uint32_t id_idx = ctx.block_statements[stmt.as.local_decl.first_ident + j];
                std::string_view name(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                bool is_n = std::find(state.native_numbers.begin(), state.native_numbers.end(), name)
                    != state.native_numbers.end();
                bool is_cap = ctx.nodes[id_idx].as.ident.is_captured;
                if (!is_n || is_cap)
                    needs_guard = true;
            }
        }
    }
    if (needs_guard)
        out << "clx::FrameGuard _fg_block_" << node_idx << "(_fr);\n";
    auto prev_hoisted = state.hoisted_locals;
    state.hoisted_locals.clear();

    bool has_goto = false;
    for (uint32_t i = 0; i < node.as.block.count; ++i) {
        uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + i];
        auto t = ctx.nodes[stmt_idx].type;
        if (t == NodeType::GotoStatement) {
            has_goto = true;
            break;
        }
    }
    if (has_goto) {
        std::unordered_set<uint32_t> jump_crossed;
        for (uint32_t i = 0; i < node.as.block.count; ++i) {
            uint32_t g_idx = ctx.block_statements[node.as.block.first_statement + i];
            if (ctx.nodes[g_idx].type != NodeType::GotoStatement)
                continue;
            auto gt = state.goto_targets.find(g_idx);
            if (gt == state.goto_targets.end())
                continue;
            for (uint32_t j = i + 1; j < node.as.block.count; ++j) {
                uint32_t t_idx = ctx.block_statements[node.as.block.first_statement + j];
                if (ctx.nodes[t_idx].type == NodeType::LabelStatement && t_idx == gt->second) {
                    for (uint32_t k = i + 1; k < j; ++k) {
                        uint32_t c_idx = ctx.block_statements[node.as.block.first_statement + k];
                        if (ctx.nodes[c_idx].type == NodeType::LocalDecl)
                            jump_crossed.insert(c_idx);
                    }
                    break;
                }
            }
        }
        bool after_goto = false;
        for (uint32_t i = 0; i < node.as.block.count; ++i) {
            uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + i];
            const auto &st = ctx.nodes[stmt_idx];
            if (st.type == NodeType::GotoStatement)
                after_goto = true;
            if (st.type == NodeType::LabelStatement)
                after_goto = false;
            if ((after_goto || jump_crossed.count(stmt_idx)) && st.type == NodeType::LocalDecl) {
                bool hoist_last_is_call = false;
                if (st.as.local_decl.value_count > 0) {
                    uint32_t last_v
                        = ctx.block_statements[st.as.local_decl.first_value + st.as.local_decl.value_count - 1];
                    if (ctx.nodes[last_v].type == NodeType::CallExpression
                        || ctx.nodes[last_v].type == NodeType::Vararg)
                        hoist_last_is_call = true;
                }
                for (uint32_t j = 0; j < st.as.local_decl.ident_count; ++j) {
                    uint32_t id_idx = ctx.block_statements[st.as.local_decl.first_ident + j];
                    std::string_view nm(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                    if (state.hoisted_locals.count(nm))
                        continue;
                    bool is_cap = ctx.nodes[id_idx].as.ident.is_captured;
                    bool in_native = std::find(state.native_numbers.begin(), state.native_numbers.end(), nm)
                        != state.native_numbers.end();
                    if (is_cap) {
                        out << "clx::LUpValue l_" << nm << ";\n";
                        out << "l_" << nm << " = clx::make_upvalue(clx::LValue());\n";
                        out << "_fr.push(*l_" << nm << ");\n";
                    } else if (in_native) {
                        out << "double l_" << nm << ";\n";
                        out << "bool _intf_l_" << nm << " = false;\n";
                        out << "int64_t _ii_l_" << nm << " = 0;\n";
                    } else {
                        out << "clx::LValue l_" << nm << ";\n";
                        out << "_fr.push(l_" << nm << ");\n";
                    }
                    state.hoisted_locals.insert(nm);
                }
                if (hoist_last_is_call) {
                    out << "clx::MultiValue _mret_" << stmt_idx << ";\n";
                }
            }
        }
    }

    for (uint32_t _pi = 0; _pi < node.as.block.count; ++_pi) {
        uint32_t _ps = ctx.block_statements[node.as.block.first_statement + _pi];
        const auto &_pst = ctx.nodes[_ps];
        if (_pst.type != NodeType::LocalDecl && _pst.type != NodeType::GlobalDeclStatement
            && _pst.type != NodeType::Assignment)
            continue;
        uint32_t _ptc = _pst.type == NodeType::LocalDecl
            ? _pst.as.local_decl.ident_count
            : (_pst.type == NodeType::GlobalDeclStatement ? _pst.as.global_decl.ident_count
                                                          : _pst.as.assign.target_count);
        uint32_t _pvc = _pst.type == NodeType::LocalDecl
            ? _pst.as.local_decl.value_count
            : (_pst.type == NodeType::GlobalDeclStatement ? _pst.as.global_decl.value_count
                                                          : _pst.as.assign.value_count);
        uint32_t _pfv = _pst.type == NodeType::LocalDecl
            ? _pst.as.local_decl.first_value
            : (_pst.type == NodeType::GlobalDeclStatement ? _pst.as.global_decl.first_value
                                                          : _pst.as.assign.first_value);
        uint32_t _pft = _pst.type == NodeType::LocalDecl
            ? _pst.as.local_decl.first_ident
            : (_pst.type == NodeType::GlobalDeclStatement ? _pst.as.global_decl.first_ident
                                                          : _pst.as.assign.first_target);
        for (uint32_t _pj = 0; _pj < _pvc && _pj < _ptc; ++_pj) {
            uint32_t _pvi = ctx.block_statements[_pfv + _pj];
            if (ctx.nodes[_pvi].type != NodeType::FunctionDef)
                continue;
            uint32_t _pti = ctx.block_statements[_pft + _pj];
            if (ctx.nodes[_pti].type != NodeType::Identifier || ctx.nodes[_pti].as.ident.is_global)
                continue;
            std::string_view _pn(ctx.nodes[_pti].as.ident.name, ctx.nodes[_pti].as.ident.length);
            if (state.reassigned_vars.count(_pn))
                continue;
            bool _pf = state.fast_body_funcs.count(_pn) > 0 && state.slow_call_funcs.count(_pn) == 0;
            if (_pf)
                state.fast_callables.insert(_pn);
            state.direct_callables.insert(_pn);
        }
    }

    size_t prev_locals = locals.size();
    int redecl_scopes = 0;
    std::set<std::string_view> current_block_vars;

    //------------------ a block with labels keeps its statements in an inner scope so a goto cannot bypass their initializers
    uint32_t body_end = node.as.block.count;
    bool has_label = false;
    for (uint32_t i = 0; i < node.as.block.count; ++i) {
        uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + i];
        if (ctx.nodes[stmt_idx].type == NodeType::LabelStatement) {
            has_label = true;
            break;
        }
    }
    if (has_label)
        while (body_end > 0) {
            uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + body_end - 1];
            if (ctx.nodes[stmt_idx].type != NodeType::LabelStatement)
                break;
            --body_end;
        }
    if (has_label)
        out << "{\n";

    for (uint32_t i = 0; i < body_end; ++i) {
        uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + i];
        if (state.dead_stmts.count(stmt_idx))
            continue;
        const auto &stmt = ctx.nodes[stmt_idx];

        //------------------ array swap fusion: `local x = A[i]; A[j] = A[k]; A[l] = x` becomes one raw exchange,
        //------------------ dropping the boxed temp, its frame root and the per-store gap handling.
        TwoTempSwapMatch _tw;
        if (try_match_two_temp_swap(node_idx, i, _tw)) {
            emit_two_temp_swap(_tw, stmt_idx);
            i += 3;
            continue;
        }
        SwapIdiomMatch _sw;
        if (try_match_swap_idiom(node_idx, i, _sw)) {
            emit_swap_idiom(_sw, stmt_idx);
            i += 2;
            continue;
        }

        if (stmt.type == NodeType::LocalDecl) {
            bool creates_shadow = false;
            for (uint32_t j = 0; j < stmt.as.local_decl.ident_count; ++j) {
                uint32_t id_idx = ctx.block_statements[stmt.as.local_decl.first_ident + j];
                std::string_view name(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                if (current_block_vars.count(name))
                    creates_shadow = true;
            }
            if (creates_shadow) {
                out << "{\n";
                redecl_scopes++;
                current_block_vars.clear();
            }
            for (uint32_t j = 0; j < stmt.as.local_decl.ident_count; ++j) {
                uint32_t id_idx = ctx.block_statements[stmt.as.local_decl.first_ident + j];
                std::string_view name(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                current_block_vars.insert(name);
            }
        }

        if (stmt.type == NodeType::CallExpression) {
            out << "#line " << stmt.line << " \"" << ctx.filename << "\"\n";
        }
        if (stmt.line > 0 && !state.in_fast_function && stmt_idx != state.suppress_stmt_site) {
            std::string _ssite = emit_call_site(stmt.line, false, false);
            out << "L->current_site = " << _ssite << ";\n";
        }
        std::vector<uint32_t> _guard_added;
        emit_statement_guards(stmt_idx, _guard_added);
        emit_node(stmt_idx);
        for (uint32_t _gn : _guard_added)
            state.table_read_guards.erase(_gn);
        if (stmt.type != NodeType::Block && stmt.type != NodeType::Assignment
            && stmt.type != NodeType::GlobalDeclStatement && stmt.type != NodeType::LocalDecl
            && stmt.type != NodeType::BreakStatement && stmt.type != NodeType::ReturnStatement
            && stmt.type != NodeType::IfStatement && stmt.type != NodeType::WhileStatement
            && stmt.type != NodeType::RepeatStatement && stmt.type != NodeType::ForStatement
            && stmt.type != NodeType::GenericForStatement && stmt.type != NodeType::GotoStatement
            && stmt.type != NodeType::LabelStatement && stmt.type != NodeType::DoStatement) {
            out << ";\n";
        }
    }

    if (has_label) {
        out << "}\n";
        for (uint32_t i = body_end; i < node.as.block.count; ++i) {
            uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + i];
            if (state.dead_stmts.count(stmt_idx))
                continue;
            emit_node(stmt_idx);
        }
    }

    if (def) {
        def->prev_locals = prev_locals;
        def->prev_native_count = prev_native_count;
        def->prev_hoisted = prev_hoisted;
        def->close_braces = redecl_scopes;
        def->emit_close = !prev_skip_braces;
        return;
    }

    for (int i = 0; i < redecl_scopes; ++i) {
        out << "}\n";
    }

    locals.resize(prev_locals);
    state.native_numbers.resize(prev_native_count);
    state.hoisted_locals = prev_hoisted;
    state.skip_block_braces = prev_skip_braces;
    if (!prev_skip_braces)
        out << "}\n";
}

//------------------ emit_fast_variant: emits the `_fast_<name>_impl` Y-combinator body and the `_fast_<name>` wrapper

void CodeEmitter::emit_fast_variant(std::string_view name, uint32_t v_idx) {
    const auto &fn = ctx.nodes[v_idx];
    out << "auto _fast_" << name << "_impl = ";
    bool saved_emit_fast = state.emit_fast_lambda;
    bool saved_in_fast = state.in_fast_function;
    std::string_view saved_fast_func = state.current_fast_func;
    state.emit_fast_lambda = true;
    state.in_fast_function = true;
    state.current_fast_func = name;
    uint32_t saved_arena_fast = state.current_arena_func;
    state.current_arena_func = 0xFFFFFFFF;
    emit_node(v_idx);
    state.current_arena_func = saved_arena_fast;
    state.emit_fast_lambda = saved_emit_fast;
    state.in_fast_function = saved_in_fast;
    state.current_fast_func = saved_fast_func;
    out << ";\n";
    out << "#line " << fn.line << " \"" << ctx.filename << "\"\n";
    out << "auto _fast_" << name << " = [=](clx::FrameBase& _fr";
    for (uint32_t a = 0; a < state.func_param_counts[name]; ++a)
        out << ", double p" << a;
    //------------------ fast call entry: raisable stack-overflow check, clearing the pending site a body left while unwinding
    out << ") -> double {\n";
    out << "    clx::LState *_L = _fr.owner;\n";
    out << "    _L->stack_overflow_site = nullptr;\n";
    out << "    double _ret = _fast_" << name << "_impl(_fast_" << name << "_impl, _fr";
    for (uint32_t a = 0; a < state.func_param_counts[name]; ++a)
        out << ", p" << a;
    out << ");\n";
    out << "    if (_L->stack_overflow_site != nullptr) [[unlikely]]\n";
    out << "        clx::raise_stack_overflow(_L);\n";
    out << "    return _ret;\n";
    out << "};\n";
}

//------------------ emit_native_impl_def: Y-combinator native overload for a

void CodeEmitter::emit_native_impl_def(std::string_view name, uint32_t v_idx) {
    const auto &fn = ctx.nodes[v_idx];
    uint32_t nparams = fn.as.func_def.param_count;
    out << "auto native_" << name << "_impl = [=](auto& self, clx::LState* L";
    for (uint32_t a = 0; a < nparams; ++a)
        out << ", clx::LValue p" << a;
    out << ") -> clx::LValue {\n";

    state.native_emitted.insert(name);
    auto saved_native_func = state.current_native_func;
    bool saved_in_native = state.in_native_impl;
    state.emit_native_impl = true;
    state.in_native_impl = true;
    state.current_native_func = name;
    emit_node(v_idx);
    state.emit_native_impl = false;
    state.in_native_impl = saved_in_native;
    state.current_native_func = saved_native_func;
    out << ";\n";
    out << "#line " << fn.line << " \"" << ctx.filename << "\"\n";
    out << "auto native_" << name << " = [=](clx::LState* L";
    for (uint32_t a = 0; a < nparams; ++a)
        out << ", clx::LValue p" << a;
    out << ") -> clx::LValue { return native_" << name << "_impl(native_" << name << "_impl, L";
    for (uint32_t a = 0; a < nparams; ++a)
        out << ", p" << a;
    out << "); };\n";
    emit_dbl_impl_def(name, v_idx);
}

//------------------ emit_dbl_impl_def: triple-bound overload of a native-direct function, params from (double, flag, shadow)
void CodeEmitter::emit_dbl_impl_def(std::string_view name, uint32_t v_idx) {
    const auto &fn = ctx.nodes[v_idx];
    if (fn.type != NodeType::FunctionDef || fn.as.func_def.is_vararg)
        return;
    //------------------ void functions return stock zero values through the boxed impl, so no triple form is needed
    if (state.void_funcs.count(name) > 0)
        return;
    uint32_t nparams = fn.as.func_def.param_count;
    std::vector<std::string_view> seen(state.native_numbers.begin(), state.native_numbers.end());
    for (uint32_t i = 0; i < nparams; ++i) {
        uint32_t p_idx = ctx.block_statements[fn.as.func_def.first_param + i];
        if (p_idx >= ctx.nodes.size() || ctx.nodes[p_idx].type != NodeType::Identifier)
            return;
        std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
        if (ctx.nodes[p_idx].as.ident.is_captured)
            return;
        bool is_native_p = std::find(seen.begin(), seen.end(), pname) != seen.end()
            || state.param_numbers[v_idx].count(std::string(pname));
        if (!is_native_p)
            return;
        if (std::find(seen.begin(), seen.end(), pname) == seen.end())
            seen.push_back(pname);
    }

    out << "[[maybe_unused]] auto native_" << name << "_dbl_impl = [=](auto& self, clx::LState* L";
    for (uint32_t a = 0; a < nparams; ++a)
        out << ", double u_d" << a << ", bool u_f" << a << ", int64_t u_s" << a;
    out << ") -> clx::LValue {\n";

    state.native_dbl_emitted.insert(name);
    auto saved_native_func = state.current_native_func;
    bool saved_in_native = state.in_native_impl;
    bool saved_in_dbl = state.in_dbl_impl;
    state.emit_native_impl = true;
    state.emit_dbl_impl = true;
    state.in_native_impl = true;
    state.in_dbl_impl = true;
    state.current_native_func = name;
    emit_node(v_idx);
    state.emit_native_impl = false;
    state.emit_dbl_impl = false;
    state.in_native_impl = saved_in_native;
    state.in_dbl_impl = saved_in_dbl;
    state.current_native_func = saved_native_func;
    out << ";\n";
    out << "#line " << fn.line << " \"" << ctx.filename << "\"\n";
    out << "[[maybe_unused]] auto native_" << name << "_dbl = [=](clx::LState* L";
    for (uint32_t a = 0; a < nparams; ++a)
        out << ", double u_d" << a << ", bool u_f" << a << ", int64_t u_s" << a;
    out << ") -> clx::LValue { return native_" << name << "_dbl_impl(native_" << name << "_dbl_impl, L";
    for (uint32_t a = 0; a < nparams; ++a)
        out << ", u_d" << a << ", u_f" << a << ", u_s" << a;
    out << "); };\n";
}

//------------------ emit_multi_impl_def: tuple-struct overload for a multi-double function; the closure is still emitted
void CodeEmitter::emit_multi_impl_def(std::string_view name, uint32_t v_idx, uint32_t tuple_n) {
    const auto &fn = ctx.nodes[v_idx];
    uint32_t nparams = fn.as.func_def.param_count;
    out << "auto native_" << name << " = [=](clx::LState* L";
    for (uint32_t a = 0; a < nparams; ++a)
        out << ", clx::LValue p" << a;
    out << ") -> ClxTup" << tuple_n << " {\n";

    state.multi_emitted.insert(name);
    auto saved_multi_func = state.current_multi_func;
    uint32_t saved_multi_count = state.current_multi_count;
    bool saved_in_multi = state.in_multi_impl;
    state.emit_multi_impl = true;
    state.in_multi_impl = true;
    state.current_multi_func = name;
    state.current_multi_count = tuple_n;
    emit_node(v_idx);
    state.emit_multi_impl = false;
    state.in_multi_impl = saved_in_multi;
    state.current_multi_func = saved_multi_func;
    state.current_multi_count = saved_multi_count;
    out << ";\n";
}

//------------------ function_fast_unwind_safe: true when a longjmp can skip this generated body safely
bool CodeEmitter::function_fast_unwind_safe(uint32_t func_node_idx) {
    if (func_node_idx >= ctx.nodes.size())
        return false;
    const ASTNode &fn = ctx.nodes[func_node_idx];
    if (fn.type != NodeType::FunctionDef || fn.as.func_def.is_vararg)
        return false;
    bool ok = true;
    auto check_name = [&](std::string_view nm) {
        if (state.string_builders.count(nm) && !state.global_string_builders.count(nm)
            && !state.module_string_builders.count(nm))
            ok = false;
    };
    for (uint32_t i = 0; i < fn.as.func_def.param_count && ok; ++i) {
        uint32_t p = ctx.block_statements[fn.as.func_def.first_param + i];
        if (p >= ctx.nodes.size() || ctx.nodes[p].type != NodeType::Identifier) {
            ok = false;
            break;
        }
        if (ctx.nodes[p].as.ident.is_captured)
            ok = false;
        check_name(std::string_view(ctx.nodes[p].as.ident.name, ctx.nodes[p].as.ident.length));
    }
    auto scan = [&](auto &self, uint32_t idx) -> void {
        if (!ok || idx >= ctx.nodes.size())
            return;
        const ASTNode &n = ctx.nodes[idx];
        switch (n.type) {
        case NodeType::FunctionDef:
        case NodeType::Vararg:
        case NodeType::TableConstructor:
        case NodeType::GenericForStatement:
            ok = false;
            return;
        case NodeType::BinaryOp:
            if (n.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {
                ok = false;
                return;
            }
            self(self, n.as.bin_op.left);
            self(self, n.as.bin_op.right);
            return;
        case NodeType::UnaryOp:
            self(self, n.as.unary_op.expr);
            return;
        case NodeType::ParenExpression:
            self(self, n.as.paren_expr.expr);
            return;
        case NodeType::TableAccess:
            self(self, n.as.table_access.table);
            self(self, n.as.table_access.key);
            return;
        case NodeType::CallExpression: {
            if (n.as.call_expr.arg_count > 0) {
                uint32_t last = ctx.block_statements[n.as.call_expr.first_arg + n.as.call_expr.arg_count - 1];
                if (last < ctx.nodes.size()
                    && (ctx.nodes[last].type == NodeType::CallExpression || ctx.nodes[last].type == NodeType::Vararg)) {
                    ok = false;
                    return;
                }
            }
            self(self, n.as.call_expr.target);
            for (uint32_t i = 0; i < n.as.call_expr.arg_count && ok; ++i)
                self(self, ctx.block_statements[n.as.call_expr.first_arg + i]);
            return;
        }
        case NodeType::IntrinsicCall:
            for (uint32_t i = 0; i < n.as.intrinsic_call.arg_count && ok; ++i)
                self(self, ctx.block_statements[n.as.intrinsic_call.first_arg + i]);
            return;
        case NodeType::Block:
            for (uint32_t i = 0; i < n.as.block.count && ok; ++i)
                self(self, ctx.block_statements[n.as.block.first_statement + i]);
            return;
        case NodeType::LocalDecl: {
            for (uint32_t i = 0; i < n.as.local_decl.ident_count && ok; ++i) {
                uint32_t id = ctx.block_statements[n.as.local_decl.first_ident + i];
                if (id >= ctx.nodes.size() || ctx.nodes[id].type != NodeType::Identifier) {
                    ok = false;
                    return;
                }
                const auto &idn = ctx.nodes[id].as.ident;
                if (idn.is_captured || idn.attr == Attribute::Close) {
                    ok = false;
                    return;
                }
                check_name(std::string_view(idn.name, idn.length));
            }
            for (uint32_t i = 0; i < n.as.local_decl.value_count && ok; ++i)
                self(self, ctx.block_statements[n.as.local_decl.first_value + i]);
            return;
        }
        case NodeType::GlobalDeclStatement:
            if (n.as.global_decl.attr == Attribute::Close) {
                ok = false;
                return;
            }
            for (uint32_t i = 0; i < n.as.global_decl.value_count && ok; ++i)
                self(self, ctx.block_statements[n.as.global_decl.first_value + i]);
            return;
        case NodeType::Assignment:
            for (uint32_t i = 0; i < n.as.assign.target_count && ok; ++i)
                self(self, ctx.block_statements[n.as.assign.first_target + i]);
            for (uint32_t i = 0; i < n.as.assign.value_count && ok; ++i)
                self(self, ctx.block_statements[n.as.assign.first_value + i]);
            return;
        case NodeType::ReturnStatement:
            if (n.as.return_stmt.value_count > 1) {
                ok = false;
                return;
            }
            for (uint32_t i = 0; i < n.as.return_stmt.value_count && ok; ++i)
                self(self, ctx.block_statements[n.as.return_stmt.first_value + i]);
            return;
        case NodeType::IfStatement:
            self(self, n.as.if_stmt.condition);
            self(self, n.as.if_stmt.then_block);
            if (n.as.if_stmt.else_block != 0xFFFFFFFF)
                self(self, n.as.if_stmt.else_block);
            return;
        case NodeType::WhileStatement:
            self(self, n.as.while_stmt.condition);
            self(self, n.as.while_stmt.body_block);
            return;
        case NodeType::RepeatStatement:
            self(self, n.as.repeat_stmt.body_block);
            self(self, n.as.repeat_stmt.condition);
            return;
        case NodeType::ForStatement:
            self(self, n.as.for_stmt.start_expr);
            self(self, n.as.for_stmt.limit_expr);
            self(self, n.as.for_stmt.step_expr);
            self(self, n.as.for_stmt.body_block);
            return;
        case NodeType::DoStatement:
            self(self, n.as.do_stmt.body_block);
            return;
        case NodeType::Identifier: {
            const auto &idn = n.as.ident;
            check_name(std::string_view(idn.name, idn.length));
            return;
        }
        default:
            return;
        }
    };
    if (fn.as.func_def.body_block != 0xFFFFFFFF)
        scan(scan, fn.as.func_def.body_block);
    return ok;
}

//------------------ emitFunctionDef: handles NodeType::FunctionDef
void CodeEmitter::emitFunctionDef(const ASTNode &node, uint32_t node_idx) {
    bool is_raw = state.emit_raw_lambda;
    bool is_fast = state.emit_fast_lambda;
    bool is_multi = state.emit_multi_impl;
    bool is_native = state.emit_native_impl || is_multi;
    //------------------ is_dbl: triple-bound overload body, params bound from (double, int-flag, int-shadow) triples
    bool is_dbl = state.emit_dbl_impl;
    //------------------ fast_safe: the closure body can take the longjmp error path under pcall
    bool fast_safe = !is_raw && !is_fast && !is_native && !node.as.func_def.is_vararg && !is_dbl
        && function_fast_unwind_safe(node_idx);
    bool saved_emit_raw = state.emit_raw_lambda;
    bool saved_emit_fast = state.emit_fast_lambda;
    bool saved_emit_native = state.emit_native_impl;
    bool saved_emit_multi = state.emit_multi_impl;
    bool saved_emit_dbl = state.emit_dbl_impl;
    //------------------ a nested closure returns MultiValue even inside a fast function, so the fast path is saved and restored
    bool saved_in_fast_function = state.in_fast_function;
    std::string_view saved_fast_func_name = state.current_fast_func;
    if (!is_fast) {
        state.in_fast_function = false;
        state.current_fast_func = "";
    }
    state.emit_raw_lambda = false;
    state.emit_fast_lambda = false;
    state.emit_native_impl = false;
    state.emit_multi_impl = false;
    state.emit_dbl_impl = false;
    bool prev_in_func = state.in_function_def;
    state.in_function_def = true;
    std::string prev_vararg_table = state.current_vararg_table;
    state.current_vararg_table.clear();

    auto saved_direct_callables = state.direct_callables;
    auto saved_fast_callables = state.fast_callables;
    auto saved_native_emitted = state.native_emitted;
    auto saved_native_dbl_emitted = state.native_dbl_emitted;
    auto saved_hoisted = state.hoisted_tables;
    bool saved_in_native = state.in_native_impl;
    std::string_view saved_native_func = state.current_native_func;
    if (!is_native) {

        state.in_native_impl = false;
        state.current_native_func = "";
    }
    uint32_t saved_func_body = state.current_func_body;
    state.current_func_body = node.as.func_def.body_block;

    if (is_fast) {
        std::unordered_map<std::string_view, int> fast_param_counts;
        std::vector<std::string> fast_param_cpp;
        fast_param_cpp.reserve(node.as.func_def.param_count);
        for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
            uint32_t p_idx = ctx.block_statements[node.as.func_def.first_param + i];
            std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
            int cnt = fast_param_counts[pname]++;
            std::string unique = (cnt == 0) ? std::string(pname) : std::string(pname) + std::to_string(cnt);
            fast_param_cpp.push_back(std::move(unique));
        }
        //------------------ fast lambdas take the caller's frame: no LState of their own and a captured frame would dangle
        out << "[=](auto& self, clx::FrameBase& _fr";
        for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
            out << ", double l_" << fast_param_cpp[i];
        }
        out << ") -> double {\n";
        //------------------ a fast self-call bypasses the wrappers' depth check; the guard returns to stay unwind-free
        out << "if (clx::stack_probe() < _fr.owner->stack_low) [[unlikely]]\n";
        out << "{\n";
        out << "    if (!_fr.owner->stack_overflow_site)\n";
        out << "        _fr.owner->stack_overflow_site = _fr.owner->current_site;\n";
        out << "    return 0.0;\n";
        out << "}\n";

        size_t prev_locals = locals.size();
        size_t prev_native_count = state.native_numbers.size();
        for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
            uint32_t p_idx = ctx.block_statements[node.as.func_def.first_param + i];
            std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
            locals.push_back({ pname, fast_param_cpp[i], false });
            if (std::find(state.native_numbers.begin(), state.native_numbers.end(), pname)
                == state.native_numbers.end())
                state.native_numbers.push_back(pname);
        }

        if (node.as.func_def.body_block != 0xFFFFFFFF)
            emit_node(node.as.func_def.body_block);

        locals.resize(prev_locals);
        state.native_numbers.resize(prev_native_count);
        state.current_vararg_table = prev_vararg_table;
        state.in_function_def = prev_in_func;
        state.emit_raw_lambda = saved_emit_raw;
        state.emit_fast_lambda = saved_emit_fast;
        state.emit_native_impl = saved_emit_native;
        state.emit_multi_impl = saved_emit_multi;
        state.emit_dbl_impl = saved_emit_dbl;
        state.direct_callables = std::move(saved_direct_callables);
        state.fast_callables = std::move(saved_fast_callables);
        state.native_emitted = std::move(saved_native_emitted);
        state.native_dbl_emitted = std::move(saved_native_dbl_emitted);
        state.hoisted_tables = std::move(saved_hoisted);
        state.in_native_impl = saved_in_native;
        state.current_native_func = saved_native_func;
        state.current_func_body = saved_func_body;
        state.in_fast_function = saved_in_fast_function;
        state.current_fast_func = saved_fast_func_name;
        out << "return 0.0;\n}";
        return;
    }

    if (is_native) {

        //------------------ native impls are entered lambda-to-lambda (self(self, ...)), bypassing the call wrappers' depth check
        out << "clx::stack_check(L);\n";
        //------------------ the impl is a lambda, not a closure, so globals need the function's own _ENV rather than the capture
        if (body_uses_env(ctx, node.as.func_def.body_block))
            out << "clx::LValue _ENV = (L->current_func && L->current_func->env) ? clx::LValue(clx::ValueType::Table, "
                   "L->current_func->env) : clx::LValue(clx::ValueType::Table, L->_G);\n";
        out << "clx::Frame<16> _fr(L);\n";
        uint32_t prev_func_idx_n = state.current_func_idx;
        state.current_func_idx = node_idx;
        uint32_t saved_arena_native = state.current_arena_func;
        if (state.arena_table_sizes.count(node_idx)) {
            state.current_arena_func = node_idx;
            out << "clx::FuncArena _arena;\n";
            out << "clx::arena_init(&_arena, " << state.arena_table_sizes[node_idx] << ");\n";
        } else {
            state.current_arena_func = 0xFFFFFFFF;
        }

        size_t prev_native_count_n = state.native_numbers.size();
        size_t prev_locals_n = locals.size();
        std::unordered_map<std::string_view, int> nparam_name_counts;
        for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
            uint32_t p_idx = ctx.block_statements[node.as.func_def.first_param + i];
            std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
            int cnt = nparam_name_counts[pname]++;
            std::string cpp_name = (cnt == 0) ? std::string(pname) : std::string(pname) + std::to_string(cnt);
            bool is_cap = ctx.nodes[p_idx].as.ident.is_captured;
            bool force_generic = state.generic_body_func == node_idx;
            bool is_native_p = !force_generic
                && (std::find(state.native_numbers.begin(), state.native_numbers.end(), pname)
                        != state.native_numbers.end()
                    || (!is_cap && state.param_numbers[node_idx].count(std::string(pname))));
            if (is_cap) {
                if (state.constant_upvalues.count(pname)) {
                    out << "clx::LValue l_" << cpp_name << " = p" << i << ";\n";
                    out << "_fr.push(l_" << cpp_name << ");\n";
                    if (!state.pure_numeric_arrays.count(pname)) {
                        out << "auto l_" << cpp_name << "_csnap = clx::make_upvalue(l_" << cpp_name << ");\n";
                        state.const_snapshot_cells.push_back(std::string(cpp_name));
                    }
                } else {
                    out << "clx::LUpValue l_" << cpp_name << " = clx::make_upvalue(p" << i << ");\n";
                    out << "_fr.push(*l_" << cpp_name << ");\n";
                }
            } else if (is_native_p) {
                if (is_dbl) {
                    out << "double l_" << cpp_name << " = u_d" << i << ";\n";
                    out << "bool _intf_l_" << cpp_name << " = u_f" << i << ";\n";
                    out << "int64_t _ii_l_" << cpp_name << " = u_s" << i << ";\n";
                } else {
                    out << "double l_" << cpp_name << " = clx::coerce_number(L, p" << i << ");\n";
                    out << "bool _intf_l_" << cpp_name << " = p" << i << ".type == clx::ValueType::Int64;\n";
                    out << "int64_t _ii_l_" << cpp_name << " = p" << i << ".as_integer();\n";
                }
                if (std::find(state.native_numbers.begin(), state.native_numbers.end(), pname)
                    == state.native_numbers.end())
                    state.native_numbers.push_back(pname);
            } else {
                out << "clx::LValue l_" << cpp_name << " = p" << i << ";\n";
                emit_param_root(pname, cpp_name);
            }
            if (state.string_builders.count(pname) && !state.global_string_builders.count(pname)
                && !state.module_string_builders.count(pname)) {
                out << "clx::StringBuilder sb_" << cpp_name << ";\n";
            }
            bool nparam_is_boxed = is_cap && !state.constant_upvalues.count(pname);
            locals.push_back({ pname, cpp_name, nparam_is_boxed });
            locals.back().has_csnap = is_cap && !nparam_is_boxed && !state.pure_numeric_arrays.count(pname);
            if (state.string_builders.count(pname) && !state.global_string_builders.count(pname)
                && !state.module_string_builders.count(pname))
                locals.back().has_sb = true;
            if (!nparam_is_boxed) {
                bool np_native = std::find(state.native_numbers.begin(), state.native_numbers.end(), pname)
                    != state.native_numbers.end();
                locals.back().has_intf = np_native;
                locals.back().has_ii = np_native;
            }
        }

        if (node.as.func_def.body_block != 0xFFFFFFFF)
            emit_node(node.as.func_def.body_block);

        locals.resize(prev_locals_n);
        state.native_numbers.resize(prev_native_count_n);
        state.current_func_idx = prev_func_idx_n;
        state.current_arena_func = saved_arena_native;
        state.current_vararg_table = prev_vararg_table;
        state.in_function_def = prev_in_func;
        state.emit_raw_lambda = saved_emit_raw;
        state.emit_fast_lambda = saved_emit_fast;
        state.emit_native_impl = saved_emit_native;
        state.emit_multi_impl = saved_emit_multi;
        state.emit_dbl_impl = saved_emit_dbl;
        state.in_native_impl = saved_in_native;
        state.current_native_func = saved_native_func;
        state.native_emitted = std::move(saved_native_emitted);
        state.native_dbl_emitted = std::move(saved_native_dbl_emitted);
        state.hoisted_tables = std::move(saved_hoisted);
        state.current_func_body = saved_func_body;
        state.in_fast_function = saved_in_fast_function;
        state.current_fast_func = saved_fast_func_name;
        if (state.arena_table_sizes.count(node_idx))
            out << "clx::arena_reset(&_arena);\n";
        if (is_multi) {
            out << "return ClxTup" << state.current_multi_count << "{";
            for (uint32_t z = 0; z < state.current_multi_count; ++z)
                out << (z ? ", 0.0" : "0.0");
            out << "};\n}";
        } else {
            out << "return clx::LValue();\n}";
        }
        return;
    }

    bool one_body = false;
    if (!is_native && !is_fast && !node.as.func_def.is_vararg
        && node.as.func_def.body_block != 0xFFFFFFFF) {
        //------------------ a body where every reachable return yields exactly one value (and no path falls off the end) can expose a direct one-value invoke, so method calls skip MultiValue
        auto ret_value_single = [&](uint32_t expr) -> bool {
            while (expr < ctx.nodes.size() && ctx.nodes[expr].type == NodeType::ParenExpression) {
                if (ctx.nodes[expr].as.paren_expr.expr < ctx.nodes.size()
                    && ctx.nodes[ctx.nodes[expr].as.paren_expr.expr].type == NodeType::CallExpression)
                    return false;
                expr = ctx.nodes[expr].as.paren_expr.expr;
            }
            if (expr >= ctx.nodes.size())
                return false;
            const NodeType et = ctx.nodes[expr].type;
            return et != NodeType::CallExpression && et != NodeType::Vararg;
        };
        //------------------ every return anywhere in the body must yield exactly one non-call value: a multi-value return in any branch rejects the one-value body mode.
        auto all_returns_single = [&](auto &self, uint32_t nidx) -> bool {
            if (nidx >= ctx.nodes.size())
                return false;
            const ASTNode &n = ctx.nodes[nidx];
            switch (n.type) {
            case NodeType::ReturnStatement:
                return n.as.return_stmt.value_count == 1
                    && n.as.return_stmt.first_value != 0xFFFFFFFF
                    && ret_value_single(ctx.block_statements[n.as.return_stmt.first_value]);
            case NodeType::IfStatement:
                if (!self(self, n.as.if_stmt.then_block))
                    return false;
                if (n.as.if_stmt.else_block != 0xFFFFFFFF && !self(self, n.as.if_stmt.else_block))
                    return false;
                return true;
            case NodeType::DoStatement:
                return self(self, n.as.do_stmt.body_block);
            case NodeType::WhileStatement:
                return self(self, n.as.while_stmt.body_block);
            case NodeType::RepeatStatement:
                return self(self, n.as.repeat_stmt.body_block);
            case NodeType::ForStatement:
                return self(self, n.as.for_stmt.body_block);
            case NodeType::GenericForStatement:
                return self(self, n.as.generic_for.body_block);
            case NodeType::Block:
                for (uint32_t i = 0; i < n.as.block.count; ++i)
                    if (!self(self, ctx.block_statements[n.as.block.first_statement + i]))
                        return false;
                return true;
            default:
                return true;
            }
        };
        //------------------ the body must return on every path (no fall-through), so the one-value wrapper never changes the result count of a body that ends implicitly.
        auto always_returns = [&](auto &self, uint32_t nidx) -> bool {
            if (nidx >= ctx.nodes.size())
                return false;
            const ASTNode &n = ctx.nodes[nidx];
            switch (n.type) {
            case NodeType::ReturnStatement:
                return true;
            case NodeType::IfStatement:
                return n.as.if_stmt.else_block != 0xFFFFFFFF && self(self, n.as.if_stmt.then_block)
                    && self(self, n.as.if_stmt.else_block);
            case NodeType::DoStatement:
                return self(self, n.as.do_stmt.body_block);
            case NodeType::Block:
                for (uint32_t i = 0; i < n.as.block.count; ++i)
                    if (self(self, ctx.block_statements[n.as.block.first_statement + i]))
                        return true;
                return false;
            default:
                return false;
            }
        };
        const ASTNode &body = ctx.nodes[node.as.func_def.body_block];
        if (body.type == NodeType::Block && all_returns_single(all_returns_single, node.as.func_def.body_block)
            && always_returns(always_returns, node.as.func_def.body_block)) {
            one_body = true;
        }
    }

    if (!is_raw)
        out << "L->create_closure_lua(";
    if (!state.ref_capture.empty()) {
        out << "[=, &" << state.ref_capture << "]";
    } else {
        out << "[=]";
    }
    out << "(clx::LState* L, const clx::LValue* args, size_t arg_count) mutable -> "
        << (one_body ? "clx::LValue {\n" : "clx::MultiValue {\n");
    if (!state.raw_lambda_cell.empty()) {
        bool param_shadows = false;
        for (uint32_t pi = 0; pi < node.as.func_def.param_count; ++pi) {
            uint32_t pp = ctx.block_statements[node.as.func_def.first_param + pi];
            if (pp < ctx.nodes.size() && ctx.nodes[pp].type == NodeType::Identifier
                && std::string_view(ctx.nodes[pp].as.ident.name, ctx.nodes[pp].as.ident.length)
                    == state.raw_lambda_cell) {
                param_shadows = true;
                break;
            }
        }
        if (!param_shadows)
            out << "const clx::LValue& l_" << state.raw_lambda_cell << " = *l_" << state.raw_lambda_cell << "_cell;\n";
    }

    uint32_t saved_arena_func = state.current_arena_func;
    if (state.arena_table_sizes.count(node_idx)) {
        state.current_arena_func = node_idx;
        out << "clx::FuncArena _arena;\n";
        out << "clx::arena_init(&_arena, " << state.arena_table_sizes[node_idx] << ");\n";
    } else {
        state.current_arena_func = 0xFFFFFFFF;
    }
    //------------------ _va_count/_va_args exist solely in vararg functions: skip the declarations otherwise
    if (node.as.func_def.is_vararg) {
        out << "size_t _va_count = (arg_count > " << node.as.func_def.param_count << ") ? (arg_count - "
            << node.as.func_def.param_count << ") : 0;\n";
        out << "const clx::LValue* _va_args = _va_count > 0 ? (args + " << node.as.func_def.param_count
            << ") : nullptr;\n";
    }

    uint32_t prev_func_idx = state.current_func_idx;
    state.current_func_idx = node_idx;
    out << "clx::Frame<16> _fr(L);\n";
    if (node.as.func_def.is_vararg)
        out << "for (size_t _vi = 0; _vi < _va_count; ++_vi) _fr.push(_va_args[_vi]);\n";

    size_t prev_native_count_for_params = state.native_numbers.size();

    std::unordered_map<std::string_view, int> param_name_counts;
    std::vector<std::string> param_cpp_names;
    param_cpp_names.reserve(node.as.func_def.param_count);
    for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
        uint32_t p_idx = ctx.block_statements[node.as.func_def.first_param + i];
        std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
        int cnt = param_name_counts[pname]++;
        std::string unique;
        if (cnt == 0)
            unique = std::string(pname);
        else
            unique = std::string(pname) + std::to_string(cnt);
        param_cpp_names.push_back(std::move(unique));
    }
    std::string vararg_cpp_name;
    if (node.as.func_def.is_vararg && node.as.func_def.named_vararg_ident != 0xFFFFFFFF) {
        std::string_view vaname(ctx.nodes[node.as.func_def.named_vararg_ident].as.ident.name,
            ctx.nodes[node.as.func_def.named_vararg_ident].as.ident.length);
        auto it = param_name_counts.find(vaname);
        if (it != param_name_counts.end()) {
            vararg_cpp_name = std::string(vaname) + std::to_string(it->second);
            param_name_counts[vaname]++;
        } else {
            vararg_cpp_name = std::string(vaname);
            param_name_counts[vaname] = 1;
        }
    }

    for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
        uint32_t p_idx = ctx.block_statements[node.as.func_def.first_param + i];
        std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
        const std::string &cpp_name = param_cpp_names[i];
        bool is_cap = ctx.nodes[p_idx].as.ident.is_captured;
        bool force_generic = state.generic_body_func == node_idx;
        bool is_native = !force_generic
            && (std::find(state.native_numbers.begin(), state.native_numbers.end(), pname)
                    != state.native_numbers.end()
                || (!is_cap && state.param_numbers[node_idx].count(std::string(pname))));

        if (is_cap) {
            if (state.constant_upvalues.count(pname)) {
                out << "clx::LValue l_" << cpp_name << " = (" << i << " < arg_count) ? args[" << i
                    << "] : clx::LValue();\n";
                out << "_fr.push(l_" << cpp_name << ");\n";
                if (!state.pure_numeric_arrays.count(pname)) {
                    out << "auto l_" << cpp_name << "_csnap = clx::make_upvalue(l_" << cpp_name << ");\n";
                    state.const_snapshot_cells.push_back(std::string(cpp_name));
                }
            } else {
                out << "clx::LUpValue l_" << cpp_name << ";\n";
                out << "l_" << cpp_name << " = clx::make_upvalue((" << i << " < arg_count) ? args[" << i
                    << "] : clx::LValue());\n";
                out << "_fr.push(*l_" << cpp_name << ");\n";
            }
        } else if (is_native) {
            //------------------ coerce_number keeps stock's arithmetic coercion (a numeric string is parsed, a non-number raises)
            out << "double l_" << cpp_name << " = (" << i << " < arg_count) ? clx::coerce_number(L, args[" << i
                << "]) : 0.0;\n";
            out << "bool _intf_l_" << cpp_name << " = (" << i << " < arg_count) && args[" << i
                << "].type == clx::ValueType::Int64;\n";
            out << "int64_t _ii_l_" << cpp_name << " = _intf_l_" << cpp_name << " ? args[" << i
                << "].val.payload.i64 : 0;\n";
            if (std::find(state.native_numbers.begin(), state.native_numbers.end(), pname)
                == state.native_numbers.end())
                state.native_numbers.push_back(pname);
        } else {
            out << "clx::LValue l_" << cpp_name << " = (" << i << " < arg_count) ? args[" << i
                << "] : clx::LValue();\n";
            emit_param_root(pname, cpp_name);
        }
        if (state.string_builders.count(pname) && !state.global_string_builders.count(pname)
            && !state.module_string_builders.count(pname)) {
            out << "clx::StringBuilder sb_" << cpp_name << ";\n";
        }
    }

    if (node.as.func_def.is_vararg && node.as.func_def.named_vararg_ident != 0xFFFFFFFF) {
        std::string_view vaname(ctx.nodes[node.as.func_def.named_vararg_ident].as.ident.name,
            ctx.nodes[node.as.func_def.named_vararg_ident].as.ident.length);
        out << "clx::LValue l_" << vararg_cpp_name << " = L->create_table(_va_count, 1);\n";
        out << "clx::LTable* _t_" << vararg_cpp_name << " = static_cast<clx::LTable*>(l_" << vararg_cpp_name
            << ".as_pointer());\n";
        out << "_t_" << vararg_cpp_name
            << "->settable(clx::LValue(L->intern_string(\"n\")), clx::integer(static_cast<int64_t>(_va_count)));\n";
        out << "for (size_t i = 0; i < _va_count; ++i) {\n";
        out << "    _t_" << vararg_cpp_name << "->settable(clx::integer(static_cast<int64_t>(i + 1)), _va_args[i]);\n";
        out << "}\n";
        out << "_fr.push(l_" << vararg_cpp_name << ");\n";
        state.current_vararg_table = vararg_cpp_name;
    }

    size_t prev_locals = locals.size();
    for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
        uint32_t p_idx = ctx.block_statements[node.as.func_def.first_param + i];
        std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
        const std::string &cpp_name = param_cpp_names[i];
        bool is_cap = ctx.nodes[p_idx].as.ident.is_captured;
        bool param_is_boxed = is_cap && !state.constant_upvalues.count(pname);
        locals.push_back({ pname, cpp_name, param_is_boxed });
        locals.back().has_csnap = is_cap && !param_is_boxed && !state.pure_numeric_arrays.count(pname);
        if (state.string_builders.count(pname) && !state.global_string_builders.count(pname)
            && !state.module_string_builders.count(pname))
            locals.back().has_sb = true;
        if (!param_is_boxed) {
            bool p_native = std::find(state.native_numbers.begin(), state.native_numbers.end(), pname)
                != state.native_numbers.end();
            locals.back().has_intf = p_native;
            locals.back().has_ii = p_native;
        }
    }
    if (node.as.func_def.is_vararg && node.as.func_def.named_vararg_ident != 0xFFFFFFFF) {
        std::string_view vaname(ctx.nodes[node.as.func_def.named_vararg_ident].as.ident.name,
            ctx.nodes[node.as.func_def.named_vararg_ident].as.ident.length);
        locals.push_back({ vaname, vararg_cpp_name, false });
    }

    bool saved_one_value_body = state.in_one_value_body;
    state.in_one_value_body = one_body;
    if (node.as.func_def.body_block != 0xFFFFFFFF) {
        emit_node(node.as.func_def.body_block);
    }
    state.in_one_value_body = saved_one_value_body;

    locals.resize(prev_locals);
    state.native_numbers.resize(prev_native_count_for_params);
    state.current_vararg_table = prev_vararg_table;
    state.in_function_def = prev_in_func;
    state.emit_raw_lambda = saved_emit_raw;
    state.emit_fast_lambda = saved_emit_fast;
    state.emit_native_impl = saved_emit_native;
    state.emit_multi_impl = saved_emit_multi;
    state.emit_dbl_impl = saved_emit_dbl;
    state.in_native_impl = saved_in_native;
    state.current_native_func = saved_native_func;
    state.native_emitted = std::move(saved_native_emitted);
    state.native_dbl_emitted = std::move(saved_native_dbl_emitted);
    state.hoisted_tables = std::move(saved_hoisted);
    state.current_func_body = saved_func_body;
    state.current_func_idx = prev_func_idx;
    state.direct_callables = std::move(saved_direct_callables);
    state.fast_callables = std::move(saved_fast_callables);
    state.in_fast_function = saved_in_fast_function;
    state.current_fast_func = saved_fast_func_name;
    if (state.arena_table_sizes.count(node_idx))
        out << "clx::arena_reset(&_arena);\n";
    state.current_arena_func = saved_arena_func;
    out << (one_body ? "return clx::LValue();\n" : "return clx::MultiValue();\n");
    out << "}";
    if (!is_raw) {
        out << ", static_cast<clx::LTable*>(" << env_cpp() << ".as_pointer())";
        std::string cells = gc_cells_arg(std::string(state.raw_lambda_cell), node_idx);
        if (!cells.empty())
            out << ", " << cells;
        if (fast_safe)
            out << ", true";
        out << ")";
    }
}

//------------------ try_emit_sb_return_concat: append trailing string literals to a builder and intern once
bool CodeEmitter::try_emit_sb_return_concat(uint32_t node_idx, uint32_t v_idx) {
    v_idx = unwrap_parens(ctx, v_idx);
    if (v_idx >= ctx.nodes.size() || ctx.nodes[v_idx].type != NodeType::BinaryOp
        || ctx.nodes[v_idx].as.bin_op.op != static_cast<int>(BinaryOp::Concat))
        return false;

    uint32_t base = 0xFFFFFFFF;
    std::vector<std::string_view> tails;
    bool ok = true;
    auto collect = [&](auto &self, uint32_t i) -> void {
        if (!ok)
            return;
        i = unwrap_parens(ctx, i);
        if (i >= ctx.nodes.size()) {
            ok = false;
            return;
        }
        const auto &n = ctx.nodes[i];
        if (n.type == NodeType::BinaryOp && n.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {
            self(self, n.as.bin_op.left);
            self(self, n.as.bin_op.right);
        } else if (base == 0xFFFFFFFF) {
            if (n.type != NodeType::Identifier || n.as.ident.is_global || n.as.ident.is_captured) {
                ok = false;
                return;
            }
            base = i;
        } else if (n.type == NodeType::String) {
            tails.emplace_back(n.as.string.text, n.as.string.length);
        } else {
            ok = false;
        }
    };
    collect(collect, v_idx);
    if (!ok || base == 0xFFFFFFFF || tails.empty())
        return false;

    std::string_view name(ctx.nodes[base].as.ident.name, ctx.nodes[base].as.ident.length);
    if (!state.string_builders.count(name) || state.global_string_builders.count(name)
        || state.module_string_builders.count(name))
        return false;
    bool found = false;
    for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
        if (it->name == name) {
            if (!it->has_sb || it->is_boxed)
                return false;
            found = true;
            break;
        }
    }
    if (!found)
        return false;

    out << "if (sb_" << name << ".empty()) sb_" << name << ".append(L, l_" << name << ");\n";
    for (std::string_view s : tails) {
        out << "sb_" << name << ".append(\"" << cpp_escape(s) << "\", " << s.size() << ");\n";
    }
    out << "clx::LValue _rv_" << node_idx << " = clx::LValue(sb_" << name << ".to_string(L));\n";
    return true;
}

//------------------ emitReturnStatement: handles NodeType::ReturnStatement
void CodeEmitter::emitReturnStatement(const ASTNode &node, uint32_t node_idx) {
    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
    uint32_t v_count = node.as.return_stmt.value_count;
    uint32_t first_v = node.as.return_stmt.first_value;

    if (state.in_one_value_body) {
        if (v_count == 0) {
            out << "return clx::LValue();\n";
            return;
        }
        out << "clx::LValue _rv_one = ";
        emit_node(ctx.block_statements[first_v]);
        out << ";\n";
        if (state.current_arena_func != 0xFFFFFFFF)
            out << "clx::arena_reset(&_arena);\n";
        out << "return _rv_one;\n";
        return;
    }

    //------------------ frames unlink by RAII at return, so the return expression is evaluated with the full root set live
    if (state.in_fast_function) {
        if (v_count == 0) {
            if (state.current_arena_func != 0xFFFFFFFF)
                out << "clx::arena_reset(&_arena);\n";
            out << "return 0.0;\n";
        } else {
            if (state.current_arena_func != 0xFFFFFFFF)
                out << "clx::arena_reset(&_arena);\n";
            out << "return ";
            emit_native(ctx.block_statements[first_v]);
            out << ";\n";
        }
        return;
    }

    if (state.in_multi_impl) {
        if (state.current_arena_func != 0xFFFFFFFF)
            out << "clx::arena_reset(&_arena);\n";
        if (v_count == state.current_multi_count) {
            out << "return ClxTup" << state.current_multi_count << "{";
            for (uint32_t v = 0; v < v_count; ++v) {
                if (v)
                    out << ", ";
                out << "static_cast<double>(";
                emit_native(ctx.block_statements[first_v + v]);
                out << ")";
            }
            out << "};\n";
        } else if (v_count == 1) {
            uint32_t rv = ctx.block_statements[first_v];
            bool emitted_tuple_call = false;
            if (rv < ctx.nodes.size() && ctx.nodes[rv].type == NodeType::CallExpression) {
                const auto &ce = ctx.nodes[rv].as.call_expr;
                if (ce.target < ctx.nodes.size() && ctx.nodes[ce.target].type == NodeType::Identifier
                    && !ctx.nodes[ce.target].as.ident.is_global) {
                    std::string_view callee(ctx.nodes[ce.target].as.ident.name, ctx.nodes[ce.target].as.ident.length);
                    out << "return ";
                    emit_multi_call(callee, ce.first_arg, ce.arg_count);
                    out << ";\n";
                    emitted_tuple_call = true;
                }
            }
            if (!emitted_tuple_call) {
                out << "return ClxTup" << state.current_multi_count << "{static_cast<double>(";
                emit_native(rv);
                out << ")";
                for (uint32_t z = 1; z < state.current_multi_count; ++z)
                    out << ", 0.0";
                out << "};\n";
            }
        } else {
            out << "return ClxTup" << state.current_multi_count << "{";
            for (uint32_t z = 0; z < state.current_multi_count; ++z)
                out << (z ? ", 0.0" : "0.0");
            out << "};\n";
        }
        return;
    }

    if (state.in_native_impl) {

        if (state.current_arena_func != 0xFFFFFFFF)
            out << "clx::arena_reset(&_arena);\n";
        if (v_count == 0) {
            out << "return clx::LValue();\n";
        } else if (v_count == 1 && state.current_arena_func == 0xFFFFFFFF
            && try_emit_sb_return_concat(node_idx, ctx.block_statements[first_v])) {
            out << "return _rv_" << node_idx << ";\n";
        } else {
            out << "clx::LValue _rv_" << node_idx << " = ";
            emit_node(ctx.block_statements[first_v]);
            out << ";\n";
            out << "return _rv_" << node_idx << ";\n";
        }
        return;
    }

    if (v_count == 0) {
        if (state.in_function_def) {
            if (state.current_arena_func != 0xFFFFFFFF)
                out << "clx::arena_reset(&_arena);\n";
            out << "return clx::MultiValue();\n";
        } else {
            out << "return clx::LValue();\n";
        }
        return;
    }

    if (v_count == 1 && state.current_arena_func == 0xFFFFFFFF
        && try_emit_sb_return_concat(node_idx, ctx.block_statements[first_v])) {
        if (state.in_function_def)
            out << "return clx::MultiValue(_rv_" << node_idx << ");\n";
        else
            out << "return _rv_" << node_idx << ";\n";
        return;
    }

    bool last_is_call = false;
    uint32_t last_v_idx = ctx.block_statements[first_v + v_count - 1];
    if (ctx.nodes[last_v_idx].type == NodeType::CallExpression) {
        last_is_call = true;
    }

    if (v_count == 1 && last_is_call) {
        const auto &call_node = ctx.nodes[last_v_idx];
        bool is_direct = false;
        std::string_view fname;
        uint32_t tgt = call_node.as.call_expr.target;
        bool ret_is_method = false;
        bool ret_name_short = false;
        if (ctx.nodes[tgt].type == NodeType::TableAccess) {
            if (call_node.as.call_expr.arg_count > 0
                && ctx.block_statements[call_node.as.call_expr.first_arg] == ctx.nodes[tgt].as.table_access.table) {
                ret_is_method = true;
                ret_name_short = true;
            } else {
                ret_name_short = true;
            }
        } else if (ctx.nodes[tgt].type == NodeType::Identifier && ctx.nodes[tgt].as.ident.is_global) {
            ret_name_short = true;
        }
        if (ctx.nodes[tgt].type == NodeType::Identifier && !ctx.nodes[tgt].as.ident.is_global) {
            fname = std::string_view(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            if (state.direct_callables.count(fname))
                is_direct = true;
        }

        //------------------ unboxed tailcall: triple overload with double-ready args, same shapes as the native tailcall
        if (!fname.empty() && state.in_function_def && !dbl_self_ref(tgt)
            && state.void_funcs.count(fname) == 0
            && dbl_call_eligible(tgt, call_node.as.call_expr.first_arg, call_node.as.call_expr.arg_count)) {
            if (state.current_arena_func != 0xFFFFFFFF)
                out << "clx::arena_reset(&_arena);\n";
            if (state.in_native_impl) {
                out << "clx::LValue _rv_" << node_idx << " = ";
                try_emit_dbl_call(tgt, call_node.as.call_expr.first_arg, call_node.as.call_expr.arg_count);
                out << ";\n";
                out << "return _rv_" << node_idx << ";\n";
            } else {
                out << "clx::MultiValue _mv_" << node_idx << " = clx::MultiValue(";
                try_emit_dbl_call(tgt, call_node.as.call_expr.first_arg, call_node.as.call_expr.arg_count);
                out << ");\n";
                out << "return _mv_" << node_idx << ";\n";
            }
            return;
        }

        //------------------ native-direct tailcall: exact-1 callee, exact

        //------------------ void callees fall through to generic forwarding: they yield zero values, not one nil
        if (!fname.empty() && state.in_function_def && state.void_funcs.count(fname) == 0
            && native_call_eligible(tgt, call_node.as.call_expr.first_arg, call_node.as.call_expr.arg_count)) {
            if (state.current_arena_func != 0xFFFFFFFF)
                out << "clx::arena_reset(&_arena);\n";
            if (state.in_native_impl) {
                out << "clx::LValue _rv_" << node_idx << " = ";
                try_emit_native_call(tgt, call_node.as.call_expr.first_arg, call_node.as.call_expr.arg_count, false);
                out << ";\n";
                out << "return _rv_" << node_idx << ";\n";
            } else {
                out << "clx::MultiValue _mv_" << node_idx << " = clx::MultiValue(";
                try_emit_native_call(tgt, call_node.as.call_expr.first_arg, call_node.as.call_expr.arg_count, false);
                out << ");\n";
                out << "return _mv_" << node_idx << ";\n";
            }
            return;
        }

        //------------------ builtin intrinsic alias tail call: raw call before generic dispatch (arity checks stay in the cfunc)
        if (!is_direct && !fname.empty() && state.reassigned_vars.count(std::string(fname)) == 0
            && state.fast_callables.count(std::string(fname)) == 0) {
            auto _ait = state.intrinsic_aliases.find(std::string(fname));
            if (_ait != state.intrinsic_aliases.end() && _ait->second->intrinsic
                && call_node.as.call_expr.arg_count >= _ait->second->min_args) {
                if (state.in_function_def && state.current_arena_func != 0xFFFFFFFF)
                    out << "clx::arena_reset(&_arena);\n";
                ASTNode _tmp { };
                _tmp.type = NodeType::IntrinsicCall;
                _tmp.line = call_node.line;
                _tmp.as.intrinsic_call.cname = _ait->second->intrinsic;
                _tmp.as.intrinsic_call.first_arg = call_node.as.call_expr.first_arg;
                _tmp.as.intrinsic_call.arg_count = call_node.as.call_expr.arg_count;
                if (state.in_function_def) {
                    out << "return clx::MultiValue(";
                    emitIntrinsicCall(_tmp, last_v_idx);
                    out << ");\n";
                } else {
                    out << "return ";
                    emitIntrinsicCall(_tmp, last_v_idx);
                    out << ";\n";
                }
                return;
            }
        }

        out << "{\n";
        //------------------ the call is this function's return value: a yield here leaves nothing but a return to run
        std::string _cs = emit_call_site(call_node.line, ret_is_method, ret_name_short, !func_has_close_guard());
        bool last_expands = false;
        uint32_t last_arg = 0xFFFFFFFF;
        if (call_node.as.call_expr.arg_count > 0) {
            last_arg = ctx.block_statements[call_node.as.call_expr.first_arg + call_node.as.call_expr.arg_count - 1];
            if (ctx.nodes[last_arg].type == NodeType::CallExpression || ctx.nodes[last_arg].type == NodeType::Vararg)
                last_expands = true;
        }

        if (last_expands) {
            bool last_raw_vararg = ctx.nodes[last_arg].type == NodeType::Vararg && state.current_vararg_table.empty();
            bool pure_vararg_call = last_raw_vararg && call_node.as.call_expr.arg_count == 1;
            out << "    size_t _ssave_dyn = _fr.mark();\n";
            if (!pure_vararg_call) {
                out << "    clx::DynArgs _dyn_buf;\n";
                for (uint32_t a = 0; a < call_node.as.call_expr.arg_count - 1; ++a) {
                    if (a > 0)
                        out << "    _fr.push(_dyn_buf[" << (a - 1) << "]);\n";
                    out << "    _dyn_buf.push_back(";
                    emit_node(ctx.block_statements[call_node.as.call_expr.first_arg + a]);
                    out << ");\n";
                }
                if (call_node.as.call_expr.arg_count > 1)
                    out << "    _fr.push(_dyn_buf[" << (call_node.as.call_expr.arg_count - 2) << "]);\n";
                if (last_raw_vararg) {
                    out << "    for (size_t _va_i = 0; _va_i < _va_count; ++_va_i) _dyn_buf.push_back(_va_args[_va_i]);\n";
                } else {
                    state.expect_multivalue = true;
                    out << "    clx::MultiValue _mret = ";
                    emit_node(last_arg);
                    out << ";\n";
                    state.expect_multivalue = false;
                    out << "    for (size_t _mi = 0; _mi < _mret.count; ++_mi) _dyn_buf.push_back(_mret[_mi]);\n";
                }
            }
            const char *call_args_expr = pure_vararg_call ? "_va_args" : "_dyn_buf.data()";
            const char *call_count_expr = pure_vararg_call ? "_va_count" : "_dyn_buf.size()";
            if (is_direct) {
                if (state.in_function_def) {
                    if (state.current_arena_func != 0xFFFFFFFF)
                        out << "    clx::arena_reset(&_arena);\n";
                    out << "    for (size_t i = 0; i < " << call_count_expr << "; ++i) _fr.push(" << call_args_expr << "[i]);\n";
                    out << "    clx::MultiValue _res = clx::call_cfunc_direct(L, " << impl_call(fname) << ", "
                        << call_args_expr << ", " << call_count_expr << ");\n";
                    out << "    return _res;\n";
                } else {
                    out << "    clx::MultiValue _res = clx::call_cfunc_direct(L, " << impl_call(fname) << ", "
                        << call_args_expr << ", " << call_count_expr << ");\n";
                    out << "    _fr.restore(_ssave_dyn);\n";
                    out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                }
            } else if (!fname.empty() && state.builtin_aliases.count(std::string(fname))
                && state.reassigned_vars.count(std::string(fname)) == 0) {
                const std::string &_bi_cf = state.builtin_aliases.at(std::string(fname));
                if (state.in_function_def) {
                    out << "    clx::MultiValue _res = clx::call_cfunc_rooted(L, clx::" << _bi_cf << ", " << call_args_expr
                        << ", " << call_count_expr << ");\n";
                    out << "    return _res;\n";
                } else {
                    out << "    clx::MultiValue _res = clx::call_cfunc_rooted(L, clx::" << _bi_cf << ", " << call_args_expr
                        << ", " << call_count_expr << ");\n";
                    out << "    _fr.restore(_ssave_dyn);\n";
                    out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                }
            } else if (state.in_function_def) {
                if (state.current_arena_func != 0xFFFFFFFF)
                    out << "    clx::arena_reset(&_arena);\n";
                if (!pure_vararg_call)
                    out << "    for (size_t _mi_r = 0; _mi_r < _dyn_buf.size(); ++_mi_r) _fr.push(_dyn_buf[_mi_r]);\n";
                out << "    clx::MultiValue _res = clx::call_lua(L, ";
                emit_node(tgt);
                out << ", " << call_args_expr << ", " << call_count_expr << ", " << _cs << ");\n";
                out << "    return _res;\n";
            } else {
                if (!pure_vararg_call)
                    out << "    for (size_t _mi_r = 0; _mi_r < _dyn_buf.size(); ++_mi_r) _fr.push(_dyn_buf[_mi_r]);\n";
                out << "    clx::MultiValue _res = clx::call_lua(L, ";
                emit_node(tgt);
                out << ", " << call_args_expr << ", " << call_count_expr << ", " << _cs << ");\n";
                out << "    _fr.restore(_ssave_dyn);\n";
                out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
            }
        } else {
            if (call_node.as.call_expr.arg_count > 0) {
                out << "    size_t _ssave_ret = _fr.mark();\n";
                out << "    clx::LValue args_" << last_v_idx << "[" << call_node.as.call_expr.arg_count << "];\n";
                for (uint32_t a = 0; a < call_node.as.call_expr.arg_count; ++a) {
                    bool later_may_allocate = false;
                    for (uint32_t b = a + 1; b < call_node.as.call_expr.arg_count; ++b) {
                        if (arg_may_allocate(ctx, state, ctx.block_statements[call_node.as.call_expr.first_arg + b]))
                            later_may_allocate = true;
                    }
                    out << "    args_" << last_v_idx << "[" << a << "] = ";
                    emit_node(ctx.block_statements[call_node.as.call_expr.first_arg + a]);
                    out << ";\n";
                    if (later_may_allocate
                        && !arg_already_rooted(ctx, state, ctx.block_statements[call_node.as.call_expr.first_arg + a]))
                        out << "    _fr.push(args_" << last_v_idx << "[" << a << "]);\n";
                }
                if (is_direct) {
                    if (state.in_function_def) {
                        if (state.current_arena_func != 0xFFFFFFFF)
                            out << "    clx::arena_reset(&_arena);\n";
                        out << "    clx::MultiValue _res = clx::call_cfunc_direct(L, " << impl_call(fname) << ", args_"
                            << last_v_idx << ", " << call_node.as.call_expr.arg_count << ");\n";
                        out << "    return _res;\n";
                    } else {
                        out << "    clx::MultiValue _res = clx::call_cfunc_direct(L, " << impl_call(fname) << ", args_"
                            << last_v_idx << ", " << call_node.as.call_expr.arg_count << ");\n";
                        out << "    _fr.restore(_ssave_ret);\n";
                        out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                    }
                } else if (!fname.empty() && state.builtin_aliases.count(std::string(fname))
                    && state.reassigned_vars.count(std::string(fname)) == 0) {
                    const std::string &_bi_cf = state.builtin_aliases.at(std::string(fname));
                    if (state.in_function_def) {
                        out << "    clx::MultiValue _res = clx::call_cfunc_rooted(L, clx::" << _bi_cf << ", args_"
                            << last_v_idx << ", " << call_node.as.call_expr.arg_count << ");\n";
                        out << "    return _res;\n";
                    } else {
                        out << "    clx::MultiValue _res = clx::call_cfunc_rooted(L, clx::" << _bi_cf << ", args_"
                            << last_v_idx << ", " << call_node.as.call_expr.arg_count << ");\n";
                        out << "    _fr.restore(_ssave_ret);\n";
                        out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                    }
                } else if (state.in_function_def) {
                    if (state.current_arena_func != 0xFFFFFFFF)
                        out << "    clx::arena_reset(&_arena);\n";
                    if (arg_may_allocate(ctx, state, tgt)) {
                        for (uint32_t _a = 0; _a < call_node.as.call_expr.arg_count; ++_a)
                            if (!arg_already_rooted(ctx, state, ctx.block_statements[call_node.as.call_expr.first_arg + _a]))
                                out << "    _fr.push(args_" << last_v_idx << "[" << _a << "]);\n";
                    }
                    out << "    clx::MultiValue _res = clx::call_lua(L, ";
                    emit_node(tgt);
                    out << ", args_" << last_v_idx << ", " << call_node.as.call_expr.arg_count << ", " << _cs << ");\n";
                    out << "    return _res;\n";
                } else {
                    if (arg_may_allocate(ctx, state, tgt)) {
                        for (uint32_t _a = 0; _a < call_node.as.call_expr.arg_count; ++_a)
                            if (!arg_already_rooted(ctx, state, ctx.block_statements[call_node.as.call_expr.first_arg + _a]))
                                out << "    _fr.push(args_" << last_v_idx << "[" << _a << "]);\n";
                    }
                    out << "    clx::MultiValue _res = clx::call_lua(L, ";
                    emit_node(tgt);
                    out << ", args_" << last_v_idx << ", " << call_node.as.call_expr.arg_count << ", " << _cs << ");\n";
                    out << "    _fr.restore(_ssave_ret);\n";
                    out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                }
            } else {
                if (is_direct) {
                    if (state.in_function_def) {
                        if (state.current_arena_func != 0xFFFFFFFF)
                            out << "    clx::arena_reset(&_arena);\n";
                        out << "    CLX_MUSTTAIL return " << impl_call(fname) << "(L, nullptr, 0);\n";
                    } else {
                        out << "    clx::MultiValue _res = " << impl_call(fname) << "(L, nullptr, 0);\n";
                        out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                    }
                } else if (!fname.empty() && state.builtin_aliases.count(std::string(fname))
                    && state.reassigned_vars.count(std::string(fname)) == 0) {
                    const std::string &_bi_cf = state.builtin_aliases.at(std::string(fname));
                    if (state.in_function_def) {
                        out << "    return clx::" << _bi_cf << "(L, nullptr, 0);\n";
                    } else {
                        out << "    clx::MultiValue _res = clx::" << _bi_cf << "(L, nullptr, 0);\n";
                        out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                    }
                } else {
                    if (state.in_function_def) {
                        if (state.current_arena_func != 0xFFFFFFFF)
                            out << "    clx::arena_reset(&_arena);\n";
                        out << "    clx::MultiValue _res = clx::call_function(L, ";
                        emit_node(tgt);
                        out << ", nullptr, 0, " << _cs << ");\n";
                        out << "    return _res;\n";
                    } else {
                        out << "    clx::MultiValue _res = clx::call_function(L, ";
                        emit_node(tgt);
                        out << ", nullptr, 0, " << _cs << ");\n";
                        out << "    return (_res.count > 0) ? _res[0] : clx::LValue();\n";
                    }
                }
            }
        }
        out << "}\n";
        return;
    }

    bool has_vararg = false;
    for (size_t i = 0; i < v_count; ++i) {
        if (ctx.nodes[ctx.block_statements[first_v + i]].type == NodeType::Vararg)
            has_vararg = true;
    }

    out << "{\n";
    if (!last_is_call && !has_vararg && state.in_function_def && v_count == 1) {
        out << "    clx::LValue _ret_val = ";
        emit_node(ctx.block_statements[first_v]);
        out << ";\n";
        if (state.current_arena_func != 0xFFFFFFFF)
            out << "    clx::arena_reset(&_arena);\n";
        out << "    return clx::MultiValue(_ret_val);\n";
        out << "}\n";
        return;
    }
    if (!last_is_call && !has_vararg) {
        out << "    size_t _rg_rbase = _fr.mark();\n";
        out << "    clx::LValue _ret_args[" << std::max(1u, v_count) << "];\n";
        for (size_t i = 0; i < v_count; ++i) {
            out << "    _ret_args[" << i << "] = ";
            emit_node(ctx.block_statements[first_v + i]);
            out << ";\n";
            out << "    _fr.push(_ret_args[" << i << "]);\n";
        }
        if (state.in_function_def) {
            if (state.current_arena_func != 0xFFFFFFFF)
                out << "    clx::arena_reset(&_arena);\n";
            out << "    return clx::MultiValue(_ret_args, " << v_count << ", L);\n";
        } else {
            out << "    _fr.restore(_rg_rbase);\n";
            out << "    return _ret_args[0];\n";
        }
    } else {
        out << "    size_t _rg_rbase = _fr.mark();\n";
        out << "    std::vector<clx::LValue> _ret_vals;\n";
        for (size_t i = 0; i < v_count; ++i) {
            uint32_t v_idx = ctx.block_statements[first_v + i];
            if (i == v_count - 1 && (last_is_call || ctx.nodes[v_idx].type == NodeType::Vararg)) {
                state.expect_multivalue = true;
                out << "    clx::MultiValue _mret = ";
                emit_node(v_idx);
                out << ";\n";
                state.expect_multivalue = false;
                out << "    for (size_t m = 0; m < _mret.count; ++m) {\n";
                out << "        _ret_vals.push_back(_mret[m]);\n";
                out << "        _fr.push(_mret[m]);\n";
                out << "    }\n";
            } else {
                out << "    clx::LValue _tmp_" << node_idx << "_" << i << " = ";
                emit_node(v_idx);
                out << ";\n";
                out << "    _ret_vals.push_back(_tmp_" << node_idx << "_" << i << ");\n";
                out << "    _fr.push(_tmp_" << node_idx << "_" << i << ");\n";
            }
        }
        if (state.in_function_def) {
            if (state.current_arena_func != 0xFFFFFFFF)
                out << "    clx::arena_reset(&_arena);\n";
            out << "    return clx::MultiValue(_ret_vals, L);\n";
        } else {
            out << "    _fr.restore(_rg_rbase);\n";
            out << "    return (!_ret_vals.empty()) ? _ret_vals[0] : clx::LValue();\n";
        }
    }
    out << "}\n";
}

//------------------ emitDoStatement: handles NodeType::DoStatement
void CodeEmitter::emitDoStatement(const ASTNode &node, uint32_t node_idx) {
    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
    size_t prev_locals = locals.size();
    if (node.as.do_stmt.body_block != 0xFFFFFFFF)
        emit_node(node.as.do_stmt.body_block);
    locals.resize(prev_locals);
}

//------------------ emitIfStatement: handles NodeType::IfStatement
void CodeEmitter::emitIfStatement(const ASTNode &node, uint32_t node_idx) {
    CmpSwapMatch _csm;
    if (try_match_cmp_swap(node_idx, _csm)) {
        emit_cmp_swap(_csm, node_idx);
        if (node.as.if_stmt.else_block != 0xFFFFFFFF) {
            out << "else\n";
            emit_node(node.as.if_stmt.else_block);
        }
        return;
    }
    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
    out << "if (";
    emit_condition(node.as.if_stmt.condition);
    out << ")\n";
    if (node.as.if_stmt.then_block != 0xFFFFFFFF)
        emit_node(node.as.if_stmt.then_block);
    if (node.as.if_stmt.else_block != 0xFFFFFFFF) {
        out << "else\n";
        emit_node(node.as.if_stmt.else_block);
    }
}

//------------------ emitWhileStatement: handles NodeType::WhileStatement
void CodeEmitter::emitWhileStatement(const ASTNode &node, uint32_t node_idx) {
    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
    out << "{\n";
    std::vector<std::string_view> _added_ht;
    emit_loop_table_hoists(node.as.while_stmt.body_block, _added_ht);
    out << "while (";
    emit_condition(node.as.while_stmt.condition);
    out << ")\n";
    if (node.as.while_stmt.body_block != 0xFFFFFFFF)
        emit_node(node.as.while_stmt.body_block);
    restore_loop_table_hoists(_added_ht);
    out << "}\n";
}

//------------------ emitRepeatStatement: handles NodeType::RepeatStatement
void CodeEmitter::emitRepeatStatement(const ASTNode &node, uint32_t node_idx) {
    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
    out << "{\n";
    std::vector<std::string_view> _added_ht;
    emit_loop_table_hoists(node.as.repeat_stmt.body_block, _added_ht);
    out << "do\n";
    DeferredBlockScope defer;
    bool saved_skip = state.skip_block_braces;
    if (node.as.repeat_stmt.body_block != 0xFFFFFFFF) {
        const ASTNode &body = ctx.nodes[node.as.repeat_stmt.body_block];
        bool body_is_block = body.type == NodeType::Block;
        state.skip_block_braces = false;
        if (body_is_block)
            emitBlock(body, node.as.repeat_stmt.body_block, &defer);
        else
            emit_node(node.as.repeat_stmt.body_block);
    }
    out << "if (";
    emit_condition(node.as.repeat_stmt.condition);
    out << ") break;\n";
    for (int i = 0; i < defer.close_braces; ++i)
        out << "}\n";
    if (defer.emit_close)
        out << "}\n";
    locals.resize(defer.prev_locals);
    state.native_numbers.resize(defer.prev_native_count);
    state.hoisted_locals = defer.prev_hoisted;
    state.skip_block_braces = saved_skip;
    restore_loop_table_hoists(_added_ht);
    out << "while (true);\n";
    out << "}\n";
}

//------------------ emitBreakStatement: handles NodeType::BreakStatement
void CodeEmitter::emitBreakStatement(const ASTNode &node, uint32_t node_idx) {
    out << "break;";
}

}
