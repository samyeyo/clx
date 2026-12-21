// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  helpers.h · Shared codegen helpers         │
// └─────────────────────────────────────────────┘

#pragma once

#include "codegen.h"
#include <functional>
#include <set>
#include <string>
#include <string_view>

namespace clx {

//------------------ is_zero_number_literal: is a node a numeric literal equal to zero?
bool is_zero_number_literal(const ASTContext &ctx, uint32_t n_idx);

//------------------ arg_may_allocate: evaluating this argument can allocate or run user code, so earlier
//------------------ arguments must stay rooted until it finishes; later ones are rooted by the call helper
bool arg_may_allocate(const ASTContext &ctx, const AnalysisState &state, uint32_t n_idx);

//------------------ arg_already_rooted: this argument value is a non-GC constant or an unmodified local whose storage is already in a frame root, so an earlier call arg does not need another root entry
bool arg_already_rooted(const ASTContext &ctx, const AnalysisState &state, uint32_t n_idx);

//------------------ collect_string_builder_refs: walk an argument subtree and collect string-builder locals
void collect_string_builder_refs(
    const ASTContext &ctx, uint32_t n_idx, const std::set<std::string_view> &sb_set, std::set<std::string_view> &out);

//------------------ collect_hoisted_tables: table-typed locals indexed under a loop body (nested functions pruned, plain identifiers only).
void collect_hoisted_tables(const ASTContext &ctx, uint32_t n_idx, const std::set<std::string, std::less<>> &tbl_set,
    std::set<std::string_view> &out);

//------------------ OwnScan: result of scanning a statement for a local used in a by-reference position
struct OwnScan {
    bool materialized = false;
};

//------------------ scan_own: `name` where emitted text binds a by-ref operand (in memory anyway; rooting wasted); nested blocks via on_block.
void scan_own(const ASTContext &ctx, const AnalysisState &state, uint32_t idx, std::string_view name, OwnScan &res,
    std::function<void(uint32_t)> &on_block, bool by_ref);

//------------------ local_register_friendly: no use passes the local by reference, so snapshot re-rooting keeps it in a register.
bool local_register_friendly(
    const ASTContext &ctx, const AnalysisState &state, uint32_t body_idx, std::string_view name);

//------------------ kIdentUseUnsafe: sentinel returned by count_ident_uses when a subtree cannot be analysed
constexpr int kIdentUseUnsafe = 1000;

//------------------ count_ident_uses: Identifier uses of `name` in a subtree; kIdentUseUnsafe on an unhandled node
int count_ident_uses(const ASTContext &ctx, uint32_t idx, std::string_view name, uint32_t skip_a, uint32_t skip_b);

//------------------ lua_decode_string: decodes Lua escape sequences in a string literal body
std::string lua_decode_string(std::string_view s);

//------------------ cpp_escape: escapes a string for embedding in a C++ string literal
std::string cpp_escape(std::string_view s);

//------------------ type_tag_mask: ValueType bits for a Lua type name, 0 when the name is not a type
uint32_t type_tag_mask(std::string_view name);

//------------------ unwrap_parens: strip parentheses around an AST expression
uint32_t unwrap_parens(const ASTContext &ctx, uint32_t idx);

}
