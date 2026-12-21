// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  functions.cpp · Function callability passes│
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

//------------------ pass_callables: function index, direct/fast-callable qualification, native-direct funcs
void pass_callables(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    auto &known_numbers = sk.known_numbers;
    auto &disqualified = sk.disqualified;
    auto &array_bounds = sk.array_bounds;
    auto &loop_limits = sk.loop_limits;
    auto &loop_limit_conflicts = sk.loop_limit_conflicts;
    auto &func_defs = sk.func_defs;
    auto &call_to_func = sk.call_to_func;
    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::LocalDecl || node.type == NodeType::GlobalDeclStatement) {
            uint32_t i_count
                = (node.type == NodeType::LocalDecl) ? node.as.local_decl.ident_count : node.as.global_decl.ident_count;
            uint32_t f_ident
                = (node.type == NodeType::LocalDecl) ? node.as.local_decl.first_ident : node.as.global_decl.first_ident;
            uint32_t f_value
                = (node.type == NodeType::LocalDecl) ? node.as.local_decl.first_value : node.as.global_decl.first_value;
            uint32_t v_count
                = (node.type == NodeType::LocalDecl) ? node.as.local_decl.value_count : node.as.global_decl.value_count;

            if (i_count == 1 && v_count == 1) {
                uint32_t t_idx = ctx.block_statements[f_ident];
                uint32_t v_idx = ctx.block_statements[f_value];
                if (ctx.nodes[t_idx].type == NodeType::Identifier && ctx.nodes[v_idx].type == NodeType::FunctionDef) {
                    std::string_view fname(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                    if (state.reassigned_vars.count(fname) == 0) {
                        state.func_param_counts[fname] = ctx.nodes[v_idx].as.func_def.param_count;
                        state.func_param_native[fname]
                            = std::vector<bool>(ctx.nodes[v_idx].as.func_def.param_count, true);
                        func_defs.push_back({ fname, v_idx });
                    }
                }
            }
        } else if (node.type == NodeType::Assignment) {
            if (node.as.assign.target_count == 1 && node.as.assign.value_count == 1) {
                uint32_t t_idx = ctx.block_statements[node.as.assign.first_target];
                uint32_t v_idx = ctx.block_statements[node.as.assign.first_value];
                if (ctx.nodes[t_idx].type == NodeType::Identifier && ctx.nodes[v_idx].type == NodeType::FunctionDef) {
                    std::string_view fname(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                    if (state.reassigned_vars.count(fname) == 0) {
                        state.func_param_counts[fname] = ctx.nodes[v_idx].as.func_def.param_count;
                        state.func_param_native[fname]
                            = std::vector<bool>(ctx.nodes[v_idx].as.func_def.param_count, true);
                        func_defs.push_back({ fname, v_idx });
                    }
                }
            }
        }
    }

    for (const auto &fdef : func_defs) {
        auto cb = [&](uint32_t idx) {
            if (ctx.nodes[idx].type == NodeType::CallExpression)
                call_to_func[idx] = fdef.first;
        };
        traverse_node(ctx, ctx.nodes[fdef.second].as.func_def.body_block, cb);
    }

    //------------------ math.type reports "integer"/"float", so every parameter it inspects stays a boxed LValue
    for (const auto &fdef : func_defs) {
        auto &native_vec = state.func_param_native[fdef.first];
        const auto &fn = ctx.nodes[fdef.second].as.func_def;
        std::vector<std::string_view> pnames;
        for (size_t p = 0; p < fn.param_count; ++p) {
            uint32_t p_idx = ctx.block_statements[fn.first_param + p];
            pnames.push_back(std::string_view(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length));
        }
        auto cb = [&](uint32_t idx) {
            const auto &cn = ctx.nodes[idx];
            if (cn.type != NodeType::CallExpression)
                return;
            uint32_t tgt = cn.as.call_expr.target;
            if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::TableAccess)
                return;
            const auto &ta = ctx.nodes[tgt].as.table_access;
            if (ta.table >= ctx.nodes.size() || ctx.nodes[ta.table].type != NodeType::Identifier
                || ta.key >= ctx.nodes.size() || ctx.nodes[ta.key].type != NodeType::String)
                return;
            if (std::string_view(ctx.nodes[ta.table].as.ident.name, ctx.nodes[ta.table].as.ident.length) != "math"
                || std::string_view(ctx.nodes[ta.key].as.string.text, ctx.nodes[ta.key].as.string.length) != "type")
                return;
            for (uint32_t ai = 0; ai < cn.as.call_expr.arg_count; ++ai) {
                uint32_t a_idx = ctx.block_statements[cn.as.call_expr.first_arg + ai];
                if (a_idx >= ctx.nodes.size() || ctx.nodes[a_idx].type != NodeType::Identifier)
                    continue;
                std::string_view an(ctx.nodes[a_idx].as.ident.name, ctx.nodes[a_idx].as.ident.length);
                for (size_t p = 0; p < pnames.size(); ++p) {
                    if (pnames[p] == an)
                        native_vec[p] = false;
                }
            }
        };
        traverse_node(ctx, fn.body_block, cb);
    }

    std::set<std::string_view> escaped_funcs;
    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        const auto &n = ctx.nodes[i];

        auto check_escape = [&](uint32_t idx) {
            while (idx != 0xFFFFFFFF && idx < ctx.nodes.size() && ctx.nodes[idx].type == NodeType::ParenExpression) {
                idx = ctx.nodes[idx].as.paren_expr.expr;
            }
            if (idx != 0xFFFFFFFF && idx < ctx.nodes.size() && ctx.nodes[idx].type == NodeType::Identifier) {
                escaped_funcs.insert(std::string_view(ctx.nodes[idx].as.ident.name, ctx.nodes[idx].as.ident.length));
            }
        };

        if (n.type == NodeType::CallExpression) {
            for (uint32_t a = 0; a < n.as.call_expr.arg_count; ++a)
                check_escape(ctx.block_statements[n.as.call_expr.first_arg + a]);
        } else if (n.type == NodeType::ReturnStatement) {
            for (uint32_t a = 0; a < n.as.return_stmt.value_count; ++a)
                check_escape(ctx.block_statements[n.as.return_stmt.first_value + a]);
        } else if (n.type == NodeType::TableConstructor) {
            for (uint32_t a = 0; a < n.as.table_cons.count; ++a)
                check_escape(ctx.block_statements[n.as.table_cons.first_item + a * 2 + 1]);
        } else if (n.type == NodeType::Assignment) {
            for (uint32_t a = 0; a < n.as.assign.value_count; ++a)
                check_escape(ctx.block_statements[n.as.assign.first_value + a]);
        } else if (n.type == NodeType::LocalDecl) {
            for (uint32_t a = 0; a < n.as.local_decl.value_count; ++a)
                check_escape(ctx.block_statements[n.as.local_decl.first_value + a]);
        } else if (n.type == NodeType::GenericForStatement) {
            for (uint32_t i = 0; i < n.as.generic_for.iter_count; ++i)
                check_escape(ctx.block_statements[n.as.generic_for.first_iter + i]);
        } else if (n.type == NodeType::TableAccess) {
            check_escape(n.as.table_access.key);
        } else if (n.type == NodeType::BinaryOp) {
            check_escape(n.as.bin_op.left);
            check_escape(n.as.bin_op.right);
        } else if (n.type == NodeType::UnaryOp) {
            check_escape(n.as.unary_op.expr);
        }
    }

    for (auto fname : escaped_funcs) {
        if (state.func_param_native.count(fname)) {
            for (size_t p = 0; p < state.func_param_native[fname].size(); ++p) {
                state.func_param_native[fname][p] = false;
            }
        }
    }

    {
        std::set<std::string_view> table_locals;
        auto note_table_local = [&](uint32_t target_idx, uint32_t value_idx) {
            if (target_idx >= ctx.nodes.size() || value_idx >= ctx.nodes.size())
                return;
            const auto &t = ctx.nodes[target_idx];
            const auto &vin = ctx.nodes[value_idx];
            if (t.type != NodeType::Identifier || t.as.ident.is_global)
                return;
            bool is_table = vin.type == NodeType::TableConstructor;
            if (!is_table && vin.type == NodeType::CallExpression) {
                uint32_t tgt = vin.as.call_expr.target;
                if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier
                    ) {
                    std::string_view cn(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
                    is_table = (cn == "setmetatable");
                }
            }
            if (is_table)
                table_locals.insert(std::string_view(t.as.ident.name, t.as.ident.length));
        };
        for (const auto &nd : ctx.nodes) {
            if (nd.type == NodeType::LocalDecl) {
                for (uint32_t i = 0; i < nd.as.local_decl.ident_count && i < nd.as.local_decl.value_count; ++i)
                    note_table_local(ctx.block_statements[nd.as.local_decl.first_ident + i],
                        ctx.block_statements[nd.as.local_decl.first_value + i]);
            } else if (nd.type == NodeType::Assignment) {
                for (uint32_t i = 0; i < nd.as.assign.target_count && i < nd.as.assign.value_count; ++i)
                    note_table_local(ctx.block_statements[nd.as.assign.first_target + i],
                        ctx.block_statements[nd.as.assign.first_value + i]);
            }
        }

        std::map<std::string_view, uint32_t> func_by_name;
        for (const auto &fdef : func_defs)
            func_by_name[fdef.first] = fdef.second;

        for (const auto &nd : ctx.nodes) {
            if (nd.type != NodeType::CallExpression)
                continue;
            uint32_t tgt = nd.as.call_expr.target;
            if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier)
                continue;
            std::string_view callee(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            auto fit = func_by_name.find(callee);
            if (fit == func_by_name.end())
                continue;
            const auto &fn = ctx.nodes[fit->second].as.func_def;
            auto &nvec = state.func_param_native[callee];
            for (uint32_t ai = 0; ai < nd.as.call_expr.arg_count && ai < nvec.size(); ++ai) {
                uint32_t a_idx = ctx.block_statements[nd.as.call_expr.first_arg + ai];
                if (a_idx >= ctx.nodes.size())
                    continue;
                const auto &an = ctx.nodes[a_idx];
                bool not_a_number = an.type == NodeType::TableConstructor || an.type == NodeType::String
                    || an.type == NodeType::TrueLiteral || an.type == NodeType::FalseLiteral
                    || an.type == NodeType::NilLiteral || an.type == NodeType::FunctionDef;
                if (!not_a_number && an.type == NodeType::Identifier)
                    not_a_number = table_locals.count(
                        std::string_view(an.as.ident.name, an.as.ident.length)) > 0;
                if (!not_a_number)
                    continue;
                nvec[ai] = false;
                if (ai < fn.param_count) {
                    uint32_t p_idx = ctx.block_statements[fn.first_param + ai];
                    if (p_idx < ctx.nodes.size() && ctx.nodes[p_idx].type == NodeType::Identifier) {
                        std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
                        disqualified.insert(pname);
                        known_numbers.erase(pname);
                    }
                }
            }
        }
    }

    for (auto fname : escaped_funcs) {
        for (const auto &fdef : func_defs) {
            if (fdef.first == fname) {
                uint32_t f_idx = fdef.second;
                const auto &fn = ctx.nodes[f_idx];
                for (size_t p = 0; p < fn.as.func_def.param_count; ++p) {
                    uint32_t p_idx = ctx.block_statements[fn.as.func_def.first_param + p];
                    std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
                    disqualified.insert(pname);
                    known_numbers.erase(pname);
                }
            }
        }
    }

    bool changed;
    int safety_limit = 100;
    do {
        changed = false;
        if (--safety_limit <= 0)
            break;

        for (const auto &node : ctx.nodes) {
            if (node.type == NodeType::LocalDecl || node.type == NodeType::GlobalDeclStatement) {
                if (node.type == NodeType::GlobalDeclStatement && node.as.global_decl.is_wildcard)
                    continue;
                uint32_t i_count = (node.type == NodeType::LocalDecl) ? node.as.local_decl.ident_count
                                                                      : node.as.global_decl.ident_count;
                uint32_t f_ident = (node.type == NodeType::LocalDecl) ? node.as.local_decl.first_ident
                                                                      : node.as.global_decl.first_ident;
                uint32_t f_value = (node.type == NodeType::LocalDecl) ? node.as.local_decl.first_value
                                                                      : node.as.global_decl.first_value;
                uint32_t v_count = (node.type == NodeType::LocalDecl) ? node.as.local_decl.value_count
                                                                      : node.as.global_decl.value_count;

                for (uint32_t i = 0; i < i_count; ++i) {
                    uint32_t id_idx = ctx.block_statements[f_ident + i];
                    std::string_view name(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                    uint32_t val_idx = (i < v_count) ? ctx.block_statements[f_value + i] : 0xFFFFFFFF;

                    if (disqualified.count(name)) {
                        if (known_numbers.erase(name))
                            changed = true;
                    } else if (ctx.nodes[id_idx].as.ident.is_captured || ctx.nodes[id_idx].as.ident.is_global) {
                        disqualified.insert(name);
                        if (known_numbers.erase(name))
                            changed = true;
                    } else if (yields_number(ctx, state, val_idx, &known_numbers)) {
                        if (known_numbers.insert(name).second)
                            changed = true;
                    } else {
                        disqualified.insert(name);
                        if (known_numbers.erase(name))
                            changed = true;
                    }
                }
            } else if (node.type == NodeType::Assignment) {
                for (uint32_t i = 0; i < node.as.assign.target_count; ++i) {
                    uint32_t t_idx = ctx.block_statements[node.as.assign.first_target + i];
                    const auto &t_node = ctx.nodes[t_idx];
                    if (t_node.type == NodeType::Identifier) {
                        std::string_view name(t_node.as.ident.name, t_node.as.ident.length);
                        uint32_t val_idx = (i < node.as.assign.value_count)
                            ? ctx.block_statements[node.as.assign.first_value + i]
                            : 0xFFFFFFFF;

                        if (disqualified.count(name)) {
                            if (known_numbers.erase(name))
                                changed = true;
                        } else if (t_node.as.ident.is_global) {
                            disqualified.insert(name);
                            if (known_numbers.erase(name))
                                changed = true;
                        } else if (yields_number(ctx, state, val_idx, &known_numbers)) {
                            if (!disqualified.count(name) && known_numbers.insert(name).second)
                                changed = true;
                        } else {
                            disqualified.insert(name);
                            if (known_numbers.erase(name))
                                changed = true;
                        }
                    }
                }
            } else if (node.type == NodeType::GenericForStatement) {
                for (uint32_t i = 0; i < node.as.generic_for.var_count; ++i) {
                    uint32_t v_idx = ctx.block_statements[node.as.generic_for.first_var + i];
                    if (ctx.nodes[v_idx].type == NodeType::Identifier) {
                        std::string_view name(ctx.nodes[v_idx].as.ident.name, ctx.nodes[v_idx].as.ident.length);
                        if (disqualified.insert(name).second) {
                            known_numbers.erase(name);
                            changed = true;
                        }
                    }
                }
            }
        }
    } while (changed);

    for (auto &[fname, is_native_vec] : state.func_param_native) {
        for (const auto &fdef : func_defs) {
            if (fdef.first == fname) {
                uint32_t f_idx = fdef.second;
                const auto &fn = ctx.nodes[f_idx];
                for (size_t p = 0; p < fn.as.func_def.param_count && p < is_native_vec.size(); ++p) {
                    uint32_t p_idx = ctx.block_statements[fn.as.func_def.first_param + p];
                    if (ctx.nodes[p_idx].type == NodeType::Identifier) {
                        std::string_view pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
                        if (disqualified.find(pname) != disqualified.end()) {
                            is_native_vec[p] = false;
                        }
                    }
                }
            }
        }
    }

    for (auto &[fname, is_native_vec] : state.func_param_native) {
        for (const auto &fdef : func_defs) {
            if (fdef.first != fname)
                continue;
            const auto &fn = ctx.nodes[fdef.second];
            std::set<std::string_view> pnames;
            for (size_t p = 0; p < fn.as.func_def.param_count && p < is_native_vec.size(); ++p) {
                uint32_t pi = ctx.block_statements[fn.as.func_def.first_param + p];
                if (ctx.nodes[pi].type == NodeType::Identifier)
                    pnames.insert(std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length));
            }
            if (pnames.empty())
                continue;
            auto &native_vec = is_native_vec;
            auto nil_scan = [&](auto &self, uint32_t nidx) -> void {
                if (nidx >= ctx.nodes.size())
                    return;
                const auto &n = ctx.nodes[nidx];
                if (n.type == NodeType::BinaryOp && n.as.bin_op.op == static_cast<int>(BinaryOp::Eq)) {
                    auto try_disqualify = [&](uint32_t a, uint32_t b) {
                        if (ctx.nodes[a].type != NodeType::Identifier || ctx.nodes[b].type != NodeType::NilLiteral)
                            return;
                        std::string_view nm(ctx.nodes[a].as.ident.name, ctx.nodes[a].as.ident.length);
                        if (!pnames.count(nm))
                            return;
                        for (size_t p = 0; p < fn.as.func_def.param_count; ++p) {
                            uint32_t pi = ctx.block_statements[fn.as.func_def.first_param + p];
                            if (ctx.nodes[pi].type == NodeType::Identifier
                                && std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length) == nm) {
                                native_vec[p] = false;
                                break;
                            }
                        }
                    };
                    try_disqualify(n.as.bin_op.left, n.as.bin_op.right);
                    try_disqualify(n.as.bin_op.right, n.as.bin_op.left);
                }
                if (n.type == NodeType::Block)
                    for (uint32_t i = 0; i < n.as.block.count; ++i)
                        self(self, ctx.block_statements[n.as.block.first_statement + i]);
            };
            nil_scan(nil_scan, fn.as.func_def.body_block);
        }
    }

    state.func_param_body = state.func_param_native;

    bool params_changed;
    do {
        params_changed = false;
        for (uint32_t n_idx = 0; n_idx < ctx.nodes.size(); ++n_idx) {
            const auto &node = ctx.nodes[n_idx];
            if (node.type == NodeType::CallExpression) {
                uint32_t tgt = node.as.call_expr.target;
                if (ctx.nodes[tgt].type == NodeType::Identifier && !ctx.nodes[tgt].as.ident.is_global) {
                    std::string_view fname(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
                    if (state.func_param_native.count(fname)) {
                        std::string_view current_func = call_to_func.count(n_idx) ? call_to_func[n_idx] : "";
                        std::set<std::string_view> current_params;
                        if (!current_func.empty() && state.func_param_native.count(current_func)) {
                            uint32_t c_fdef_idx = 0xFFFFFFFF;
                            for (auto fd : func_defs)
                                if (fd.first == current_func)
                                    c_fdef_idx = fd.second;
                            if (c_fdef_idx != 0xFFFFFFFF) {
                                const auto &fn = ctx.nodes[c_fdef_idx];
                                for (size_t p = 0; p < fn.as.func_def.param_count; ++p) {
                                    if (state.func_param_native[current_func][p]) {
                                        uint32_t p_idx = ctx.block_statements[fn.as.func_def.first_param + p];
                                        current_params.insert(std::string_view(
                                            ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length));
                                    }
                                }
                            }
                        }

                        for (size_t p = 0; p < state.func_param_counts[fname]; ++p) {
                            if (state.func_param_native[fname][p]) {
                                if (p < node.as.call_expr.arg_count) {
                                    uint32_t arg_idx = ctx.block_statements[node.as.call_expr.first_arg + p];
                                    if (!yields_number(
                                            ctx, state, arg_idx, &known_numbers, current_func, &current_params)) {
                                        state.func_param_native[fname][p] = false;
                                        params_changed = true;
                                    }
                                } else {
                                    state.func_param_native[fname][p] = false;
                                    params_changed = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    } while (params_changed);

    for (const auto &fdef : func_defs) {
        if (function_returns_native(ctx, state, fdef.second, fdef.first, &known_numbers)) {
            state.native_return_funcs.insert(fdef.first);
        }
    }

    //------------------ native-direct qualification: LOCAL, non-reassigned,

    for (const auto &ldnode : ctx.nodes) {
        uint32_t t_idx = 0xFFFFFFFF;
        uint32_t v_idx = 0xFFFFFFFF;
        if (ldnode.type == NodeType::LocalDecl) {
            if (ldnode.as.local_decl.ident_count != 1 || ldnode.as.local_decl.value_count != 1)
                continue;
            t_idx = ctx.block_statements[ldnode.as.local_decl.first_ident];
            v_idx = ctx.block_statements[ldnode.as.local_decl.first_value];
        } else if (ldnode.type == NodeType::Assignment) {
            //------------------ assignment-defined functions qualify under the same checks; forward references fall back to the cell path
            if (ldnode.as.assign.target_count != 1 || ldnode.as.assign.value_count != 1)
                continue;
            t_idx = ctx.block_statements[ldnode.as.assign.first_target];
            v_idx = ctx.block_statements[ldnode.as.assign.first_value];
        } else {
            continue;
        }
        if (ctx.nodes[t_idx].type != NodeType::Identifier || ctx.nodes[t_idx].as.ident.is_global)
            continue;
        if (ctx.nodes[v_idx].type != NodeType::FunctionDef)
            continue;
        std::string_view fname(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
        if (state.reassigned_vars.count(fname))
            continue;
        {
            const auto &fn = ctx.nodes[v_idx];
            if (!fn.as.func_def.is_vararg) {
                bool nd_ok = true;
                bool nd_single = true;
                bool nd_callret = false;
                auto nd_scan = [&](auto &self, uint32_t nidx) -> void {
                    if (!nd_ok || nidx == 0xFFFFFFFF || nidx >= ctx.nodes.size())
                        return;
                    const auto &n = ctx.nodes[nidx];
                    if (n.type == NodeType::FunctionDef) {

                        nd_ok = false;
                        return;
                    }
                    if (n.type == NodeType::Identifier) {
                        //------------------ globals resolve through _G like locals; only nested closures are unsound (cells freeze by-value params)
                        return;
                    }
                    if (n.type == NodeType::Vararg) {
                        nd_ok = false;
                        return;
                    }
                    if (n.type == NodeType::ReturnStatement) {
                        if (n.as.return_stmt.value_count != 1)
                            nd_single = false;
                        if (n.as.return_stmt.value_count > 1)
                            nd_ok = false;
                        if (n.as.return_stmt.value_count == 1) {
                            uint32_t rv = ctx.block_statements[n.as.return_stmt.first_value];
                            while (rv < ctx.nodes.size() && ctx.nodes[rv].type == NodeType::ParenExpression)
                                rv = ctx.nodes[rv].as.paren_expr.expr;
                            if (rv < ctx.nodes.size() && ctx.nodes[rv].type == NodeType::CallExpression)
                                nd_callret = true;
                        }
                    }
                    if (!nd_ok)
                        return;
                    if (n.type == NodeType::Block) {
                        for (uint32_t i = 0; i < n.as.block.count; ++i)
                            self(self, ctx.block_statements[n.as.block.first_statement + i]);
                    } else if (n.type == NodeType::LocalDecl || n.type == NodeType::GlobalDeclStatement
                        || n.type == NodeType::Assignment) {
                        uint32_t vc = (n.type == NodeType::LocalDecl)
                            ? n.as.local_decl.value_count
                            : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.value_count
                                                                         : n.as.assign.value_count);
                        uint32_t fv = (n.type == NodeType::LocalDecl)
                            ? n.as.local_decl.first_value
                            : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_value
                                                                         : n.as.assign.first_value);
                        for (uint32_t i = 0; i < vc; ++i)
                            self(self, ctx.block_statements[fv + i]);

                        uint32_t tc = (n.type == NodeType::LocalDecl)
                            ? n.as.local_decl.ident_count
                            : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.ident_count
                                                                         : n.as.assign.target_count);
                        uint32_t ft = (n.type == NodeType::LocalDecl)
                            ? n.as.local_decl.first_ident
                            : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_ident
                                                                         : n.as.assign.first_target);
                        for (uint32_t i = 0; i < tc; ++i)
                            self(self, ctx.block_statements[ft + i]);
                    } else if (n.type == NodeType::BinaryOp) {
                        self(self, n.as.bin_op.left);
                        self(self, n.as.bin_op.right);
                    } else if (n.type == NodeType::UnaryOp) {
                        self(self, n.as.unary_op.expr);
                    } else if (n.type == NodeType::CallExpression) {
                        self(self, n.as.call_expr.target);
                        for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
                            self(self, ctx.block_statements[n.as.call_expr.first_arg + i]);
                    } else if (n.type == NodeType::IfStatement) {
                        self(self, n.as.if_stmt.condition);
                        self(self, n.as.if_stmt.then_block);
                        self(self, n.as.if_stmt.else_block);
                    } else if (n.type == NodeType::WhileStatement) {
                        self(self, n.as.while_stmt.condition);
                        self(self, n.as.while_stmt.body_block);
                    } else if (n.type == NodeType::RepeatStatement) {
                        self(self, n.as.repeat_stmt.body_block);
                        self(self, n.as.repeat_stmt.condition);
                    } else if (n.type == NodeType::ForStatement) {
                        self(self, n.as.for_stmt.start_expr);
                        self(self, n.as.for_stmt.limit_expr);
                        self(self, n.as.for_stmt.step_expr);
                        self(self, n.as.for_stmt.body_block);
                    } else if (n.type == NodeType::GenericForStatement) {
                        for (uint32_t i = 0; i < n.as.generic_for.iter_count; ++i)
                            self(self, ctx.block_statements[n.as.generic_for.first_iter + i]);
                        self(self, n.as.generic_for.body_block);
                    } else if (n.type == NodeType::DoStatement) {
                        self(self, n.as.do_stmt.body_block);
                    } else if (n.type == NodeType::TableConstructor) {
                        for (uint32_t i = 0; i < n.as.table_cons.count; ++i) {
                            self(self, ctx.block_statements[n.as.table_cons.first_item + i * 2]);
                            self(self, ctx.block_statements[n.as.table_cons.first_item + i * 2 + 1]);
                        }
                    } else if (n.type == NodeType::TableAccess) {
                        self(self, n.as.table_access.table);
                        self(self, n.as.table_access.key);
                    } else if (n.type == NodeType::ReturnStatement) {
                        for (uint32_t i = 0; i < n.as.return_stmt.value_count; ++i)
                            self(self, ctx.block_statements[n.as.return_stmt.first_value + i]);
                    } else if (n.type == NodeType::ParenExpression) {
                        self(self, n.as.paren_expr.expr);
                    }
                };
                nd_scan(nd_scan, fn.as.func_def.body_block);

                //------------------ void functions skip the all-paths-return proof: every path falls through to the trailing nil return
                bool has_return = false;
                for (uint32_t oi = 0; oi < ctx.nodes.size(); ++oi) {
                    auto oit = state.node_func_owner.find(oi);
                    if (oit != state.node_func_owner.end() && oit->second == v_idx
                        && ctx.nodes[oi].type == NodeType::ReturnStatement) {
                        has_return = true;
                        break;
                    }
                }
                bool nd_exact = nd_ok && nd_single && !nd_callret;
                if (nd_exact && has_return) {

                    auto apr = [&](auto &self, uint32_t bidx) -> bool {
                        if (bidx == 0xFFFFFFFF || bidx >= ctx.nodes.size())
                            return false;
                        if (ctx.nodes[bidx].type != NodeType::Block)
                            return false;
                        const auto &blk = ctx.nodes[bidx];
                        for (uint32_t i = 0; i < blk.as.block.count; ++i) {
                            uint32_t si = ctx.block_statements[blk.as.block.first_statement + i];
                            if (si >= ctx.nodes.size())
                                continue;
                            const auto &st = ctx.nodes[si];
                            if (st.type == NodeType::ReturnStatement)
                                return true;
                            if (st.type == NodeType::IfStatement) {
                                bool then_r = self(self, st.as.if_stmt.then_block);
                                uint32_t eb = st.as.if_stmt.else_block;

                                bool else_r = false;
                                if (eb != 0xFFFFFFFF && eb < ctx.nodes.size()) {
                                    if (ctx.nodes[eb].type == NodeType::IfStatement) {
                                        uint32_t db = eb;
                                        else_r = true;
                                        while (db != 0xFFFFFFFF && db < ctx.nodes.size()
                                            && ctx.nodes[db].type == NodeType::IfStatement) {
                                            if (!self(self, ctx.nodes[db].as.if_stmt.then_block)) {
                                                else_r = false;
                                                break;
                                            }
                                            db = ctx.nodes[db].as.if_stmt.else_block;
                                        }
                                        if (else_r)
                                            else_r = self(self, db);
                                    } else {
                                        else_r = self(self, eb);
                                    }
                                }
                                if (then_r && else_r)
                                    return true;
                            } else if (st.type == NodeType::DoStatement) {
                                if (self(self, st.as.do_stmt.body_block))
                                    return true;
                            }
                        }
                        return false;
                    };
                    if (!apr(apr, fn.as.func_def.body_block))
                        nd_exact = false;
                }
                if (nd_exact) {

                    uint32_t nparams = fn.as.func_def.param_count;
                    auto sscan = [&](auto &self, uint32_t nidx) -> void {
                        if (!nd_exact || nidx == 0xFFFFFFFF || nidx >= ctx.nodes.size())
                            return;
                        const auto &n = ctx.nodes[nidx];
                        //------------------ the native impls are self-recursive lambdas without a name slot, so a bare value reference stays boxed
                        if (n.type == NodeType::Identifier && !n.as.ident.is_global
                            && std::string_view(n.as.ident.name, n.as.ident.length) == fname) {
                            nd_exact = false;
                            return;
                        }
                        if (n.type == NodeType::CallExpression) {
                            for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
                                self(self, ctx.block_statements[n.as.call_expr.first_arg + i]);
                            if (!nd_exact)
                                return;
                            uint32_t tg = n.as.call_expr.target;
                            if (tg < ctx.nodes.size() && ctx.nodes[tg].type == NodeType::Identifier
                                && !ctx.nodes[tg].as.ident.is_global
                                && std::string_view(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length) == fname
                                && (n.as.call_expr.arg_count != nparams)) {
                                nd_exact = false;
                                return;
                            }
                            if (tg < ctx.nodes.size() && ctx.nodes[tg].type == NodeType::Identifier
                                && !ctx.nodes[tg].as.ident.is_global
                                && std::string_view(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length) == fname
                                && n.as.call_expr.arg_count > 0) {
                                uint32_t la
                                    = ctx.block_statements[n.as.call_expr.first_arg + n.as.call_expr.arg_count - 1];
                                if (la < ctx.nodes.size()
                                    && (ctx.nodes[la].type == NodeType::CallExpression
                                        || ctx.nodes[la].type == NodeType::Vararg))
                                    nd_exact = false;
                            }
                        }
                        if (!nd_exact)
                            return;
                        if (n.type == NodeType::Block) {
                            for (uint32_t i = 0; i < n.as.block.count; ++i)
                                self(self, ctx.block_statements[n.as.block.first_statement + i]);
                        } else if (n.type == NodeType::LocalDecl || n.type == NodeType::GlobalDeclStatement
                            || n.type == NodeType::Assignment) {
                            uint32_t vc = (n.type == NodeType::LocalDecl)
                                ? n.as.local_decl.value_count
                                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.value_count
                                                                             : n.as.assign.value_count);
                            uint32_t fv = (n.type == NodeType::LocalDecl)
                                ? n.as.local_decl.first_value
                                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_value
                                                                             : n.as.assign.first_value);
                            for (uint32_t i = 0; i < vc; ++i)
                                self(self, ctx.block_statements[fv + i]);
                        } else if (n.type == NodeType::BinaryOp) {
                            self(self, n.as.bin_op.left);
                            self(self, n.as.bin_op.right);
                        } else if (n.type == NodeType::UnaryOp) {
                            self(self, n.as.unary_op.expr);
                        } else if (n.type == NodeType::CallExpression) {
                            //------------------ a plain Identifier target is the call itself, not a value use (else every self-recursive fn is disqualified)
                            if (ctx.nodes[n.as.call_expr.target].type != NodeType::Identifier)
                                self(self, n.as.call_expr.target);
                            for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
                                self(self, ctx.block_statements[n.as.call_expr.first_arg + i]);
                        } else if (n.type == NodeType::IfStatement) {
                            self(self, n.as.if_stmt.condition);
                            self(self, n.as.if_stmt.then_block);
                            self(self, n.as.if_stmt.else_block);
                        } else if (n.type == NodeType::WhileStatement) {
                            self(self, n.as.while_stmt.condition);
                            self(self, n.as.while_stmt.body_block);
                        } else if (n.type == NodeType::RepeatStatement) {
                            self(self, n.as.repeat_stmt.body_block);
                            self(self, n.as.repeat_stmt.condition);
                        } else if (n.type == NodeType::ForStatement) {
                            self(self, n.as.for_stmt.start_expr);
                            self(self, n.as.for_stmt.limit_expr);
                            self(self, n.as.for_stmt.step_expr);
                            self(self, n.as.for_stmt.body_block);
                        } else if (n.type == NodeType::GenericForStatement) {
                            for (uint32_t i = 0; i < n.as.generic_for.iter_count; ++i)
                                self(self, ctx.block_statements[n.as.generic_for.first_iter + i]);
                            self(self, n.as.generic_for.body_block);
                        } else if (n.type == NodeType::DoStatement) {
                            self(self, n.as.do_stmt.body_block);
                        } else if (n.type == NodeType::TableConstructor) {
                            for (uint32_t i = 0; i < n.as.table_cons.count; ++i) {
                                self(self, ctx.block_statements[n.as.table_cons.first_item + i * 2]);
                                self(self, ctx.block_statements[n.as.table_cons.first_item + i * 2 + 1]);
                            }
                        } else if (n.type == NodeType::TableAccess) {
                            self(self, n.as.table_access.table);
                            self(self, n.as.table_access.key);
                        } else if (n.type == NodeType::ReturnStatement) {
                            for (uint32_t i = 0; i < n.as.return_stmt.value_count; ++i)
                                self(self, ctx.block_statements[n.as.return_stmt.first_value + i]);
                        } else if (n.type == NodeType::FunctionDef) {
                            self(self, n.as.func_def.body_block);
                        } else if (n.type == NodeType::ParenExpression) {
                            self(self, n.as.paren_expr.expr);
                        }
                    };
                    sscan(sscan, fn.as.func_def.body_block);
                }
                if (nd_ok && nd_exact) {
                    state.native_direct_funcs.insert(fname);
                    if (!has_return)
                        state.void_funcs.insert(fname);
                }
            }
        }
    }


    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        if (ctx.nodes[i].type == NodeType::TableAccess) {
            std::string t_str = get_ast_string(ctx, ctx.nodes[i].as.table_access.table);
            uint32_t base_k_idx = ctx.nodes[i].as.table_access.key;
            if (ctx.nodes[base_k_idx].type == NodeType::BinaryOp) {
                int op = ctx.nodes[base_k_idx].as.bin_op.op;
                if (op == static_cast<int>(BinaryOp::Add) || op == static_cast<int>(BinaryOp::Sub)) {
                    base_k_idx = ctx.nodes[base_k_idx].as.bin_op.left;
                }
            }
            std::string k_str = get_ast_string(ctx, base_k_idx);

            if (!t_str.empty() && !k_str.empty() && array_bounds.count(t_str) && loop_limits.count(k_str)
                && !loop_limit_conflicts[k_str]) {
                uint32_t bound_expr = array_bounds[t_str];
                uint32_t loop_expr = loop_limits[k_str];

                if (bound_expr == loop_expr) {
                    state.bce_safe_nodes.insert(i);
                } else {
                    std::string b_str = get_ast_string(ctx, bound_expr);
                    std::string l_str = get_ast_string(ctx, loop_expr);
                    if (!b_str.empty() && !l_str.empty()) {
                        if (b_str == l_str)
                            state.bce_safe_nodes.insert(i);
                        else if (l_str.find(b_str + " -") == 0)
                            state.bce_safe_nodes.insert(i);
                    } else {
                        double bd = 0, ld = 0;
                        int64_t bi = 0, li = 0;
                        bool bint, lint;
                        if (is_literal_number(ctx, bound_expr, bd, bi, bint)
                            && is_literal_number(ctx, loop_expr, ld, li, lint)) {
                            if (bd >= ld)
                                state.bce_safe_nodes.insert(i);
                        }
                    }
                }
            }
        }
    }

    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::String) {
            std::string_view s(node.as.string.text, node.as.string.length);
            if (state.string_pool_index.find(s) == state.string_pool_index.end()) {
                state.string_pool_index[s] = state.string_pool.size();
                state.string_pool.push_back(s);
            }
        }
        if (node.type == NodeType::Identifier) {
            std::string_view s(node.as.ident.name, node.as.ident.length);
            if (state.string_pool_index.find(s) == state.string_pool_index.end()) {
                state.string_pool_index[s] = state.string_pool.size();
                state.string_pool.push_back(s);
            }
        }
    }
}

//------------------ tuple_value_ok: a multi-return value position the tuple impl can emit (coercing ops need no proof)
static bool tuple_value_ok(const ASTContext &ctx, const AnalysisState &state, uint32_t node_idx,
    const std::set<std::string_view> *known_numbers, std::string_view self_name,
    const std::set<std::string_view> *param_numbers) {
    uint32_t nidx = node_idx;
    while (nidx < ctx.nodes.size() && ctx.nodes[nidx].type == NodeType::ParenExpression)
        nidx = ctx.nodes[nidx].as.paren_expr.expr;
    if (nidx == 0xFFFFFFFF || nidx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[nidx];
    if (n.type == NodeType::Number || n.type == NodeType::Integer)
        return true;
    if (n.type == NodeType::BinaryOp) {
        int op = n.as.bin_op.op;
        return op == static_cast<int>(BinaryOp::Add) || op == static_cast<int>(BinaryOp::Sub)
            || op == static_cast<int>(BinaryOp::Mul) || op == static_cast<int>(BinaryOp::Div)
            || op == static_cast<int>(BinaryOp::Mod) || op == static_cast<int>(BinaryOp::Pow)
            || op == static_cast<int>(BinaryOp::FloorDiv);
    }
    if (n.type == NodeType::UnaryOp && n.as.unary_op.op == static_cast<int>(UnaryOp::Minus))
        return true;
    return yields_number(ctx, state, nidx, known_numbers, self_name, param_numbers);
}

//------------------ pass_multi_native: functions returning 2-4 native doubles through a tuple struct
void pass_multi_native(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    (void)root_node;
    auto &func_defs = sk.func_defs;
    auto &known_numbers = sk.known_numbers;
    for (const auto &fdef : func_defs) {
        uint32_t f_idx = fdef.second;
        if (state.reassigned_vars.count(fdef.first))
            continue;
        if (state.multi_native_return_counts.count(std::string(fdef.first)))
            continue;
        if (f_idx >= ctx.nodes.size() || ctx.nodes[f_idx].type != NodeType::FunctionDef)
            continue;
        const auto &fn = ctx.nodes[f_idx];
        if (fn.as.func_def.is_vararg)
            continue;
        uint32_t nparams = fn.as.func_def.param_count;
        std::set<std::string_view> pnums;
        auto pnit = state.func_param_native.find(fdef.first);
        if (pnit != state.func_param_native.end()) {
            for (size_t p = 0; p < nparams && p < pnit->second.size(); ++p) {
                if (!pnit->second[p])
                    continue;
                uint32_t pi = ctx.block_statements[fn.as.func_def.first_param + p];
                if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier)
                    pnums.insert(std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length));
            }
        }
        bool ok = true;
        for (uint32_t i = 0; i < ctx.nodes.size() && ok; ++i) {
            auto oit = state.node_func_owner.find(i);
            if (oit == state.node_func_owner.end() || oit->second != f_idx)
                continue;
            const auto &nd = ctx.nodes[i];
            if (nd.type == NodeType::FunctionDef && i != f_idx)
                ok = false;
            else if (nd.type == NodeType::Vararg)
                ok = false;
            else if (nd.type == NodeType::Identifier && nd.as.ident.is_global)
                ok = false;
            else if (nd.type == NodeType::CallExpression) {
                uint32_t tg = nd.as.call_expr.target;
                if (tg < ctx.nodes.size() && ctx.nodes[tg].type == NodeType::Identifier
                    && !ctx.nodes[tg].as.ident.is_global
                    && std::string_view(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length) == fdef.first)
                    ok = false;
            }
        }
        if (!ok)
            continue;
        uint32_t ret_count = 0;
        uint32_t tuple_n = 0;
        for (uint32_t i = 0; i < ctx.nodes.size() && ok; ++i) {
            auto oit = state.node_func_owner.find(i);
            if (oit == state.node_func_owner.end() || oit->second != f_idx)
                continue;
            if (ctx.nodes[i].type != NodeType::ReturnStatement)
                continue;
            const auto &rs = ctx.nodes[i].as.return_stmt;
            ++ret_count;
            if (rs.value_count == 1) {
                uint32_t rv = ctx.block_statements[rs.first_value];
                bool passthrough = false;
                if (rv < ctx.nodes.size() && ctx.nodes[rv].type == NodeType::CallExpression) {
                    const auto &ce = ctx.nodes[rv].as.call_expr;
                    if (ce.target < ctx.nodes.size() && ctx.nodes[ce.target].type == NodeType::Identifier
                        && !ctx.nodes[ce.target].as.ident.is_global) {
                        std::string callee(
                            ctx.nodes[ce.target].as.ident.name, ctx.nodes[ce.target].as.ident.length);
                        auto cit = state.multi_native_return_counts.find(callee);
                        if (cit != state.multi_native_return_counts.end()) {
                            auto pcit = state.func_param_counts.find(std::string_view(callee));
                            uint32_t need = (pcit != state.func_param_counts.end()) ? pcit->second : 0xFFFFFFFF;
                            if (ce.arg_count == need) {
                                bool expands = false;
                                if (ce.arg_count > 0) {
                                    uint32_t la = ctx.block_statements[ce.first_arg + ce.arg_count - 1];
                                    if (la < ctx.nodes.size()
                                        && (ctx.nodes[la].type == NodeType::CallExpression
                                            || ctx.nodes[la].type == NodeType::Vararg))
                                        expands = true;
                                }
                                if (!expands && (tuple_n == 0 || tuple_n == cit->second)) {
                                    tuple_n = cit->second;
                                    passthrough = true;
                                }
                            }
                        }
                    }
                }
                if (!passthrough)
                    ok = false;
            } else if (rs.value_count >= 2 && rs.value_count <= 4) {
                if (tuple_n == 0)
                    tuple_n = rs.value_count;
                else if (tuple_n != rs.value_count)
                    ok = false;
                for (uint32_t v = 0; v < rs.value_count && ok; ++v) {
                    uint32_t vi = ctx.block_statements[rs.first_value + v];
                    if (!tuple_value_ok(ctx, state, vi, &known_numbers, fdef.first, &pnums))
                        ok = false;
                }
            } else {
                ok = false;
            }
        }
        if (!ok || ret_count == 0 || tuple_n < 2 || tuple_n > 4)
            continue;
        state.multi_native_return_counts.emplace(std::string(fdef.first), tuple_n);
    }
}

}
