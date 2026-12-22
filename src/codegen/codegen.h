// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  codegen.h · CodeGen Header                 │
// └─────────────────────────────────────────────┘

#ifndef CODEGEN_H
#define CODEGEN_H

#include "../optimizer/analysis_state.h"
#include "../syntax/nodes.h"
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <vector>

namespace clx {

//------------------ DeferredBlockScope: state emitBlock captures
struct DeferredBlockScope {
    size_t prev_locals = 0;
    size_t prev_native_count = 0;
    std::set<std::string_view> prev_hoisted;
    int close_braces = 0;
    bool emit_close = false;
};

//------------------ LocalVar: tracks a local variable's name, boxed status, and has_sb flag
struct LocalVar {
    std::string_view name;
    std::string cpp_name;
    bool is_boxed;
    bool has_sb = false;
    bool has_csnap = false;
    bool has_intf = false;
    bool has_ii = false;
    bool is_int_counter = false;
    //------------------ is_native_int: the local is declared as a C++ int64_t, not an LValue or a flagged double
    bool is_native_int = false;
    //------------------ is_type_tag: the local holds a clx::ValueType tag from type(), not an LValue string
    bool is_type_tag = false;
    LocalVar() = default;

    LocalVar(std::string_view n, bool boxed)
        : name(n)
        , cpp_name()
        , is_boxed(boxed) { }

    LocalVar(std::string_view n, std::string cpp, bool boxed)
        : name(n)
        , cpp_name(std::move(cpp))
        , is_boxed(boxed) { }
};

//------------------ lookup_builtin: maps "module.func" to its clx:: CFunc symbol name, else nullptr
const char *lookup_builtin(std::string_view module, std::string_view func);

//------------------ CodeEmitter: generates C++ source from the AST.
class CodeEmitter {
public:
    //------------------ CodeEmitter: constructs emitter for a given AST context, output file, and analysis results
    CodeEmitter(const ASTContext &context, const char *output_path, AnalysisState &analysis);

    //------------------ emit: generates C++ code for the AST rooted at root_node; c_linkage exports luaopen_* for a loadable module
    void emit(uint32_t root_node, std::string_view module_name, bool c_linkage = false);

private:
    const ASTContext &ctx;
    std::ostringstream out;
    std::string output_path;
    std::vector<LocalVar> locals;
    AnalysisState &state;

    //------------------ env_cpp: C++ expression naming the scope's environment (_ENV may shadow it)
    std::string env_cpp();

    //------------------ is_local: checks if name is a local and sets out_is_boxed
    bool is_local(std::string_view name, bool &out_is_boxed);
    //------------------ function_fast_unwind_safe: body has no RAII local a pcall longjmp would skip
    bool function_fast_unwind_safe(uint32_t func_node_idx);

    //------------------ gc_cells_arg: initializer list of in-scope upvalue cells for GC rooting of escaped closures. body_root is the FunctionDef node: only cells its body can name are listed. 0xFFFFFFFF roots them all.
    std::string gc_cells_arg(const std::string &exclude = "", uint32_t body_root = 0xFFFFFFFF);

    //------------------ CallSiteEntry: interned call-site descriptor emitted into the per-TU `_sites[]` table
    struct CallSiteEntry {
        int line;
        bool is_method;
        bool name_short;
        bool is_tail;
    };

    std::vector<CallSiteEntry> call_sites;
    std::map<uint64_t, uint32_t> call_site_ids;
    //------------------ method_site_seq: unique C++ name for each generated per-call-site method cache
    uint32_t method_site_seq = 0;
    //------------------ field_site_seq: unique C++ name for each generated per-site property cache
    uint32_t field_site_seq = 0;
    //------------------ close_guard_funcs: per-function memo of list_has_close_guard for the current function body
    std::map<uint32_t, bool> close_guard_funcs;
    std::string call_site_table();
    bool is_local(std::string_view name, bool &out_is_boxed, std::string_view &out_cpp_name);

    //------------------ name_shadows: true when the name already binds an enclosing local or upvalue
    bool name_shadows(std::string_view name) const;

    //------------------ note_global_ref: records a global read for filtered std registration (_G/_ENV force full)
    void note_global_ref(std::string_view name);

    //------------------ int_flag_expr: C++ bool expression for the runtime integer subtype of an expression
    std::string int_flag_expr(uint32_t expr_idx, int depth);
    //------------------ int_value_expr: exact C++ int64 expression for an integral node; ok reports failure
    std::string int_value_expr(uint32_t expr_idx, int depth, bool *ok = nullptr);
    //------------------ int_shadow_expr: exact int64 shadow value, guarded only when evaluating it can trap on stale shadows
    std::string int_shadow_expr(uint32_t expr_idx, const std::string &flag_expr);
    //------------------ int_key_expr: exact C++ int64 text for a key known to be an integer, or an empty string
    std::string int_key_expr(uint32_t key_idx);
    //------------------ emit_pure_array_index: emit the 1-based index expression for a promoted numeric array read
    void emit_pure_array_index(std::string_view table_name, uint32_t key_idx);
    //------------------ emit_pure_array_write_index: emit the 0-based index expression for a promoted numeric array write
    void emit_pure_array_write_index(uint32_t key_idx);
    //------------------ numeric_key_expr: LValue key for a numeric node, preserving an exact Int64 subtype
    std::string numeric_key_expr(uint32_t key_idx, std::string_view kd);
    //------------------ fast_call_box_flag: C++ bool expression restoring the return subtype of a fast call
    std::string fast_call_box_flag(std::string_view fname, uint32_t first_arg, uint32_t arg_count);

    //------------------ box_native_identifier: boxes a native double local/param, restoring Int64 via its runtime flag.
    void box_native_identifier(std::string_view emit_name, std::string_view lua_name);

    //------------------ var_reassigned_non_int: checks if a variable receives any new non-integer value
    bool var_reassigned_non_int(std::string_view name, uint32_t block_idx, uint32_t exclude_value_node = 0xFFFFFFFF);

    //------------------ var_reassigned_non_number: checks if a variable receives a value that may be nil
    bool var_reassigned_non_number(std::string_view name, uint32_t block_idx, uint32_t exclude_value_node = 0xFFFFFFFF);

    //------------------ emit_call_site: emits one static CallSite descriptor and returns its address expression
    std::string emit_call_site(int line, bool is_method, bool name_short, bool is_tail = false);


    //------------------ func_has_close_guard: true when the current body may run a __close before a tail return completes
    bool func_has_close_guard();

    //------------------ emit_node: dispatches to the emitXxx method matching node's type
    void emit_node(uint32_t node_idx);

    //------------------ emit_native: emits an expression coerced to a raw C++ double
    void emit_native(uint32_t n_idx);

    //------------------ emit_condition: emits a boolean C++ expression for use in `if`/`while`
    void emit_condition(uint32_t c_idx);

    //------------------ emitXxx: emission logic for one AST NodeType, called from emit_node's dispatcher
    void emitIntrinsicCall(const ASTNode &node, uint32_t node_idx);
    //------------------ emitExternFunction: emits clx::cfunction for one name from an extern block
    void emitExternFunction(const ASTNode &node, uint32_t node_idx);
    //------------------ emit_intrinsic_native_body: raw double-context emission of an IntrinsicCall
    void emit_intrinsic_native_body(const ASTNode &node);
    void emitCallExpression(const ASTNode &node, uint32_t node_idx);

    //------------------ impl_call: call expression for a direct-callable's impl, deref-ing heap holder cells
    std::string impl_call(std::string_view fname);
    //------------------ hoisted_table_ptr: header pointer for a hoisted index-base local, else ""; callers emit the checked path.
    std::string hoisted_table_ptr(uint32_t table_idx);

    //------------------ try_emit_array_cmp: numeric fast path for two hoisted array reads; want_bool skips boxing
    bool try_emit_array_cmp(int cmp_op, uint32_t l_idx, uint32_t r_idx, bool want_bool = false);

    //------------------ try_emit_type_tag_cmp: direct ValueType check for type(x) == "name" and local tag comparisons
    bool try_emit_type_tag_cmp(uint32_t l_idx, uint32_t r_idx, int op, bool want_bool);

    //------------------ SwapIdiomMatch: a proven `local x = A[i]; A[j] = A[k]; A[l] = x` sequence eligible for fusion.
    struct SwapIdiomMatch {
        uint32_t temp_ident = 0xFFFFFFFF;
        uint32_t table_ident = 0xFFFFFFFF;
        uint32_t read_a = 0xFFFFFFFF;
        uint32_t read_b = 0xFFFFFFFF;
        uint32_t key_a = 0xFFFFFFFF;
        uint32_t key_b = 0xFFFFFFFF;
    };

    //------------------ try_match_swap_idiom: true when pos..pos+2 of a block swap two slots of one hoisted table
    bool try_match_swap_idiom(uint32_t block_idx, uint32_t pos, SwapIdiomMatch &m);

    //------------------ emit_swap_idiom: raw two-slot exchange on a hoisted array, generic stores when unproven
    void emit_swap_idiom(const SwapIdiomMatch &m, uint32_t tag);

    //------------------ TwoTempSwapMatch: a two-local array exchange eligible for guarded fusion.
    struct TwoTempSwapMatch {
        uint32_t table_ident = 0xFFFFFFFF;
        uint32_t key_a = 0xFFFFFFFF;
        uint32_t key_b = 0xFFFFFFFF;
    };

    //------------------ try_match_two_temp_swap: recognize an exchange with two nonescaping local values.
    bool try_match_two_temp_swap(uint32_t block_idx, uint32_t pos, TwoTempSwapMatch &m);

    //------------------ emit_two_temp_swap: exchange present array slots or perform the original operations.
    void emit_two_temp_swap(const TwoTempSwapMatch &m, uint32_t tag);

    //------------------ CmpSwapMatch: an `if (A[i] </<=/>/>= A[j])` guard whose then-block is exactly the
    //------------------ swap idiom on the same two slots. Fusing them evaluates the keys once and proves
    //------------------ the bounds/tags once for both the compare and the exchange.
    struct CmpSwapMatch {
        uint32_t table_ident = 0xFFFFFFFF;
        uint32_t ord_l = 0xFFFFFFFF;
        uint32_t ord_r = 0xFFFFFFFF;
        uint32_t key_ol = 0xFFFFFFFF;
        uint32_t key_or = 0xFFFFFFFF;
        int cmp_op = 0;
        uint32_t cond_line = 0;
        uint32_t body_line = 0;
    };

    //------------------ try_match_cmp_swap: true for a fused compare+swap `if` that has no else branch
    bool try_match_cmp_swap(uint32_t if_idx, CmpSwapMatch &m);

    //------------------ emit_cmp_swap: one guard lattice feeding a native compare and, when true, a raw exchange
    void emit_cmp_swap(const CmpSwapMatch &m, uint32_t tag);

    //------------------ local_root_snapshot_ok: every use lowers inline, so a snapshot root can keep the local in a register.
    bool local_root_snapshot_ok(std::string_view lua_name);

    //------------------ emit_local_root: root a block local; never-reassigned locals use a snapshot slot and stay in registers.
    void emit_local_root(std::string_view name);

    //------------------ frame_root_exempt: this block local is in nogc_locals (never holds a GC object) — no frame slot.
    bool frame_root_exempt(std::string_view name);

    //------------------ emit_param_root: frame root for a parameter/generic-for variable (bound at header, not by LocalDecl).
    void emit_param_root(std::string_view lua_name, std::string_view cpp_name);

    //------------------ emit_statement_guards: one LTable* + array_size guard for repeated constant-index reads in a statement
    void emit_statement_guards(uint32_t stmt_idx, std::vector<uint32_t> &added);
    //------------------ collect_read_guard_sites: gathers constant-index reads of one local table under a node
    void collect_read_guard_sites(uint32_t idx, int depth,
        std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> &reads);

    //------------------ emit_loop_table_hoists: hoist an LTable* per loop for definitely-tabled locals; added collects names to restore.
    void emit_loop_table_hoists(uint32_t body_idx, std::vector<std::string_view> &added);

    //------------------ restore_loop_table_hoists: removes names registered by emit_loop_table_hoists
    void restore_loop_table_hoists(const std::vector<std::string_view> &added);
    void emitParenExpression(const ASTNode &node, uint32_t node_idx);
    void emitLabelStatement(const ASTNode &node, uint32_t node_idx);
    void emitGotoStatement(const ASTNode &node, uint32_t node_idx);
    void emitBlock(const ASTNode &node, uint32_t node_idx, DeferredBlockScope *defer = nullptr);
    void emitFunctionDef(const ASTNode &node, uint32_t node_idx);
    void emit_native_impl_def(std::string_view name, uint32_t v_idx);
    //------------------ emit_fast_variant: emits the `_fast_<name>_impl` body and `_fast_<name>` wrapper
    void emit_fast_variant(std::string_view name, uint32_t v_idx);
    //------------------ emit_dbl_impl_def: triple-bound (double, int-flag, int-shadow) overload of a native-direct fn
    void emit_dbl_impl_def(std::string_view name, uint32_t v_idx);
    //------------------ emit_multi_impl_def: tuple-struct native overload for a multi-double function
    void emit_multi_impl_def(std::string_view name, uint32_t v_idx, uint32_t tuple_n);
    //------------------ args_need_sb_decl: an arg needs a string-builder local that no enclosing builder declares
    bool args_need_sb_decl(uint32_t first_arg, uint32_t arg_count);

    bool native_call_eligible(
        uint32_t target_idx, uint32_t first_arg, uint32_t arg_count, bool allow_trailing_single = false, int depth = 0);
    //------------------ trailing_single_call: trailing arg provably yielding exactly one value, so no expansion
    uint32_t trailing_single_call(uint32_t first_arg, uint32_t arg_count, int depth = 0);
    bool try_emit_native_call(uint32_t target_idx, uint32_t first_arg, uint32_t arg_count, bool wrap_multi,
        bool allow_trailing_single = false);
    //------------------ unboxed_arg_ok: arg whose double, int-flag and int-shadow are all exact
    bool unboxed_arg_ok(uint32_t arg_idx, int depth = 0);
    //------------------ dbl_call_eligible: native-direct callee with a triple overload, exact arity, double-ready args
    bool dbl_call_eligible(uint32_t target_idx, uint32_t first_arg, uint32_t arg_count);
    //------------------ dbl_self_ref: target names the triple body being emitted, so the wrapper name is unusable
    bool dbl_self_ref(uint32_t target_idx);
    bool try_emit_dbl_call(uint32_t target_idx, uint32_t first_arg, uint32_t arg_count);
    //------------------ multi call helpers: exact-arity tuple calls bypass the closure + MultiValue path
    bool multi_call_eligible(uint32_t target_idx, uint32_t first_arg, uint32_t arg_count, uint32_t &out_n);
    void emit_multi_call(std::string_view fname, uint32_t first_arg, uint32_t arg_count);
    void emitReturnStatement(const ASTNode &node, uint32_t node_idx);
    //------------------ try_emit_sb_return_concat: append trailing string literals to a builder and intern once
    bool try_emit_sb_return_concat(uint32_t node_idx, uint32_t v_idx);
    //------------------ emitAssignmentLike: handles GlobalDeclStatement, LocalDecl, and Assignment
    void emitAssignmentLike(const ASTNode &node, uint32_t node_idx);
    void emitDoStatement(const ASTNode &node, uint32_t node_idx);
    void emitUnaryOp(const ASTNode &node, uint32_t node_idx);
    void emitBinaryOp(const ASTNode &node, uint32_t node_idx);
    void emitTrueLiteral(const ASTNode &node, uint32_t node_idx);
    void emitFalseLiteral(const ASTNode &node, uint32_t node_idx);
    void emitNilLiteral(const ASTNode &node, uint32_t node_idx);
    void emitTableOp(int bin_op, uint32_t lhs_tbl, uint32_t lhs_key, uint32_t const_idx, bool nil_ok);
    void emitNumber(const ASTNode &node, uint32_t node_idx);
    void emitInteger(const ASTNode &node, uint32_t node_idx);
    void emitIdentifier(const ASTNode &node, uint32_t node_idx);
    void emitString(const ASTNode &node, uint32_t node_idx);
    void emitIfStatement(const ASTNode &node, uint32_t node_idx);
    void emitWhileStatement(const ASTNode &node, uint32_t node_idx);
    void emitRepeatStatement(const ASTNode &node, uint32_t node_idx);
    void emitForStatement(const ASTNode &node, uint32_t node_idx);
    void emitGenericForStatement(const ASTNode &node, uint32_t node_idx);
    void emitTableConstructor(const ASTNode &node, uint32_t node_idx);
    void emitTableAccess(const ASTNode &node, uint32_t node_idx);
    //------------------ emitTableAccessRegular: the unguarded table read/fallback path
    void emitTableAccessRegular(const ASTNode &node, uint32_t node_idx);
    void emitVararg(const ASTNode &node, uint32_t node_idx);
    void emitBreakStatement(const ASTNode &node, uint32_t node_idx);
};

}

#endif
