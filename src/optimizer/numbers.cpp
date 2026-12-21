// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  numbers.cpp · Numeric analysis passes      │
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

//------------------ pass_constants_and_bounds: constant upvalues, global constants, loop/array bounds
void pass_constants_and_bounds(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    auto &known_numbers = sk.known_numbers;
    auto &disqualified = sk.disqualified;
    auto &for_vars = sk.for_vars;
    auto &array_bounds = sk.array_bounds;
    auto &loop_limits = sk.loop_limits;
    auto &loop_limit_conflicts = sk.loop_limit_conflicts;
    auto &param_names = sk.param_names;
    state.constant_upvalues.clear();
    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::Identifier && node.as.ident.is_captured) {
            std::string_view name(node.as.ident.name, node.as.ident.length);
            if (state.reassigned_vars.count(name) == 0 && for_vars.count(name) == 0)
                state.constant_upvalues.insert(name);
        }
    }

    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::Identifier && (node.as.ident.is_captured || node.as.ident.is_global)) {
            disqualified.insert(std::string_view(node.as.ident.name, node.as.ident.length));
        }
    }

    std::set<std::string_view> single_writes;
    std::map<std::string_view, int> writes;
    bool globals_dynamic_here = false;
    for (const auto &gn : ctx.nodes) {
        if (gn.type == NodeType::Assignment) {
            for (uint32_t ti = 0; ti < gn.as.assign.target_count; ++ti) {
                uint32_t t = ctx.block_statements[gn.as.assign.first_target + ti];
                if (t < ctx.nodes.size() && ctx.nodes[t].type == NodeType::Identifier
                    && ctx.nodes[t].as.ident.is_global)
                    writes[std::string_view(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length)]++;
            }
        } else if (gn.type == NodeType::GlobalDeclStatement) {
            if (gn.as.global_decl.is_wildcard)
                globals_dynamic_here = true;
            for (uint32_t ti = 0; ti < gn.as.global_decl.ident_count; ++ti) {
                uint32_t t = ctx.block_statements[gn.as.global_decl.first_ident + ti];
                if (t < ctx.nodes.size() && ctx.nodes[t].type == NodeType::Identifier)
                    writes[std::string_view(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length)]++;
            }
        } else if (gn.type == NodeType::Identifier && gn.as.ident.is_global) {
            std::string_view nm(gn.as.ident.name, gn.as.ident.length);
            if (nm == "_G" || nm == "_ENV")
                globals_dynamic_here = true;
        } else if (gn.type == NodeType::CallExpression) {
            uint32_t t = gn.as.call_expr.target;
            while (t < ctx.nodes.size() && ctx.nodes[t].type == NodeType::ParenExpression)
                t = ctx.nodes[t].as.paren_expr.expr;
            if (t < ctx.nodes.size() && ctx.nodes[t].type == NodeType::Identifier
                && ctx.nodes[t].as.ident.is_global) {
                std::string_view nm(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length);
                if (nm == "rawset" || nm == "setfenv" || nm == "load" || nm == "loadstring"
                    || nm == "loadfile" || nm == "dofile" || nm == "require")
                    globals_dynamic_here = true;
            }
        }
    }
    for (const auto &kv : writes) {
        if (kv.second == 1)
            single_writes.insert(kv.first);
    }
    std::vector<uint32_t> node_order(ctx.nodes.size(), 0xFFFFFFFF);
    {
        uint32_t seq = 0;
        auto order_cb = [&](uint32_t idx) {
            if (node_order[idx] == 0xFFFFFFFF)
                node_order[idx] = seq++;
        };
        traverse_node(ctx, root_node, order_cb);
    }
    auto can_fold_global = [&](std::string_view name, uint32_t stmt_idx, uint32_t target_idx) -> bool {
        if (globals_dynamic_here || state.external_globals_dynamic)
            return false;
        if (state.external_global_writes.count(std::string(name)))
            return false;
        auto wc = writes.find(name);
        if (wc == writes.end() || wc->second != 1)
            return false;
        uint32_t stmt_order = (stmt_idx < node_order.size()) ? node_order[stmt_idx] : 0xFFFFFFFF;
        if (stmt_order == 0xFFFFFFFF)
            return false;
        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            if (i == stmt_idx || i == target_idx)
                continue;
            const auto &rn = ctx.nodes[i];
            if (rn.type != NodeType::Identifier || !rn.as.ident.is_global)
                continue;
            if (std::string_view(rn.as.ident.name, rn.as.ident.length) != name)
                continue;
            if (node_order[i] != 0xFFFFFFFF && node_order[i] < stmt_order)
                return false;
        }
        return true;
    };

    if (root_node < ctx.nodes.size() && ctx.nodes[root_node].type == NodeType::Block) {
        const ASTNode &root_block = ctx.nodes[root_node];
        for (uint32_t i = 0; i < root_block.as.block.count; ++i) {
            uint32_t stmt_idx = ctx.block_statements[root_block.as.block.first_statement + i];
            const ASTNode &stmt = ctx.nodes[stmt_idx];

            if (stmt.type == NodeType::GlobalDeclStatement && !stmt.as.global_decl.is_wildcard) {
                if (stmt.as.global_decl.ident_count == 1 && stmt.as.global_decl.value_count == 1) {
                    uint32_t id_idx = ctx.block_statements[stmt.as.global_decl.first_ident];
                    uint32_t val_idx = ctx.block_statements[stmt.as.global_decl.first_value];
                    double out_d;
                    int64_t out_i;
                    bool is_int;
                    if (is_literal_number(ctx, val_idx, out_d, out_i, is_int)) {
                        std::string_view name(ctx.nodes[id_idx].as.ident.name, ctx.nodes[id_idx].as.ident.length);
                        if (can_fold_global(name, stmt_idx, id_idx))
                            state.global_constants[name] = out_d;
                    }
                }
            } else if (stmt.type == NodeType::Assignment) {
                if (stmt.as.assign.target_count == 1 && stmt.as.assign.value_count == 1) {
                    uint32_t t_idx = ctx.block_statements[stmt.as.assign.first_target];
                    uint32_t val_idx = ctx.block_statements[stmt.as.assign.first_value];
                    if (ctx.nodes[t_idx].type == NodeType::Identifier && ctx.nodes[t_idx].as.ident.is_global) {
                        double out_d;
                        int64_t out_i;
                        bool is_int;
                        if (is_literal_number(ctx, val_idx, out_d, out_i, is_int)) {
                            std::string_view name(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                            if (can_fold_global(name, stmt_idx, t_idx))
                                state.global_constants[name] = out_d;
                        } else if (val_idx < ctx.nodes.size()
                            && ctx.nodes[val_idx].type == NodeType::BinaryOp
                            && ctx.nodes[val_idx].as.bin_op.op == static_cast<int>(BinaryOp::Or)) {
                            uint32_t oleft = ctx.nodes[val_idx].as.bin_op.left;
                            uint32_t oright = ctx.nodes[val_idx].as.bin_op.right;
                            if (oleft < ctx.nodes.size() && ctx.nodes[oleft].type == NodeType::Identifier
                                && ctx.nodes[oleft].as.ident.is_global && oright < ctx.nodes.size()
                                && is_literal_number(ctx, oright, out_d, out_i, is_int)) {
                                std::string_view name(
                                    ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                                std::string_view lname(
                                    ctx.nodes[oleft].as.ident.name, ctx.nodes[oleft].as.ident.length);
                                if (name == lname && single_writes.count(name)
                                    && can_fold_global(name, stmt_idx, t_idx))
                                    state.global_constants[name] = out_d;
                            }
                        }
                    }
                }
            }
        }
    }

    //------------------ alias_shadow_names: params and loop vars that would shadow a local std-builtin alias
    std::set<std::string, std::less<>> alias_shadow_names;
    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::FunctionDef) {
            for (uint32_t i = 0; i < node.as.func_def.param_count; ++i) {
                uint32_t pi = ctx.block_statements[node.as.func_def.first_param + i];
                if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier)
                    alias_shadow_names.insert(std::string(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length));
            }
            uint32_t vgi = node.as.func_def.named_vararg_ident;
            if (vgi != 0xFFFFFFFF && vgi < ctx.nodes.size() && ctx.nodes[vgi].type == NodeType::Identifier)
                alias_shadow_names.insert(std::string(ctx.nodes[vgi].as.ident.name, ctx.nodes[vgi].as.ident.length));
        } else if (node.type == NodeType::ForStatement && node.as.for_stmt.var_ident < ctx.nodes.size()
            && ctx.nodes[node.as.for_stmt.var_ident].type == NodeType::Identifier) {
            const auto &vn = ctx.nodes[node.as.for_stmt.var_ident];
            alias_shadow_names.insert(std::string(vn.as.ident.name, vn.as.ident.length));
        } else if (node.type == NodeType::GenericForStatement) {
            for (uint32_t i = 0; i < node.as.generic_for.var_count; ++i) {
                uint32_t vi = ctx.block_statements[node.as.generic_for.first_var + i];
                if (vi < ctx.nodes.size() && ctx.nodes[vi].type == NodeType::Identifier)
                    alias_shadow_names.insert(std::string(ctx.nodes[vi].as.ident.name, ctx.nodes[vi].as.ident.length));
            }
        }
    }

    //------------------ builtin_field_writes/builtin_module_writes: assignments that disable static lowering for a key
    state.builtin_field_writes.clear();
    state.builtin_module_writes.clear();
    std::map<std::string_view, std::string_view> string_constants;
    for (const auto &node : ctx.nodes) {
        uint32_t _st = 0, _stc = 0, _sv = 0, _svc = 0;
        if (node.type == NodeType::LocalDecl) {
            _st = node.as.local_decl.first_ident;
            _stc = node.as.local_decl.ident_count;
            _sv = node.as.local_decl.first_value;
            _svc = node.as.local_decl.value_count;
        } else if (node.type == NodeType::Assignment) {
            _st = node.as.assign.first_target;
            _stc = node.as.assign.target_count;
            _sv = node.as.assign.first_value;
            _svc = node.as.assign.value_count;
        } else {
            continue;
        }
        if (_stc != 1 || _svc != 1)
            continue;
        uint32_t _t = ctx.block_statements[_st];
        uint32_t _v = ctx.block_statements[_sv];
        if (_t >= ctx.nodes.size() || _v >= ctx.nodes.size())
            continue;
        const auto &_tn = ctx.nodes[_t];
        const auto &_vn = ctx.nodes[_v];
        if (_tn.type != NodeType::Identifier || _tn.as.ident.is_global || _vn.type != NodeType::String)
            continue;
        std::string_view _nm(_tn.as.ident.name, _tn.as.ident.length);
        if (state.reassigned_vars.count(_nm))
            continue;
        string_constants[_nm] = std::string_view(_vn.as.string.text, _vn.as.string.length);
    }
    for (const auto &node : ctx.nodes) {
        uint32_t first_t = 0, t_count = 0;
        if (node.type == NodeType::Assignment) {
            first_t = node.as.assign.first_target;
            t_count = node.as.assign.target_count;
        } else if (node.type == NodeType::GlobalDeclStatement) {
            first_t = node.as.global_decl.first_ident;
            t_count = node.as.global_decl.ident_count;
        } else {
            continue;
        }
        for (uint32_t i = 0; i < t_count; ++i) {
            uint32_t t = ctx.block_statements[first_t + i];
            if (t >= ctx.nodes.size())
                continue;
            const auto &tn = ctx.nodes[t];
            if (tn.type == NodeType::Identifier) {
                std::string_view nm(tn.as.ident.name, tn.as.ident.length);
                if (is_std_module_name(nm))
                    state.builtin_module_writes.insert(std::string(nm));
                continue;
            }
            if (tn.type != NodeType::TableAccess)
                continue;
            std::vector<uint32_t> path;
            uint32_t cur = t;
            while (cur < ctx.nodes.size() && ctx.nodes[cur].type == NodeType::TableAccess) {
                path.push_back(ctx.nodes[cur].as.table_access.key);
                cur = ctx.nodes[cur].as.table_access.table;
            }
            if (cur >= ctx.nodes.size() || ctx.nodes[cur].type != NodeType::Identifier)
                continue;
            std::reverse(path.begin(), path.end());
            std::string_view root(ctx.nodes[cur].as.ident.name, ctx.nodes[cur].as.ident.length);
            bool root_is_g = root == "_G";
            bool root_is_mod = is_std_module_name(root);
            if (!root_is_g && !root_is_mod)
                continue;
            auto key_str = [&](uint32_t ki) -> std::string_view {
                if (ki >= ctx.nodes.size() || ctx.nodes[ki].type != NodeType::String)
                    return { };
                return std::string_view(ctx.nodes[ki].as.string.text, ctx.nodes[ki].as.string.length);
            };
            //------------------ dynamic-key write: any module field could be replaced
            std::string_view k0 = path.empty() ? std::string_view { } : key_str(path[0]);
            if (k0.empty() && path.size() == 1 && ctx.nodes[path[0]].type == NodeType::Identifier) {
                std::string_view _kn(ctx.nodes[path[0]].as.ident.name, ctx.nodes[path[0]].as.ident.length);
                auto _sc = string_constants.find(_kn);
                if (_sc != string_constants.end())
                    k0 = _sc->second;
            }
            if (k0.empty()) {
                if (root_is_g) {
                    for (const auto &m : kStdModules)
                        state.builtin_module_writes.insert(std::string(m));
                } else {
                    state.builtin_module_writes.insert(std::string(root));
                }
                continue;
            }
            if (root_is_g && is_std_module_name(k0)) {
                //------------------ _G.module[.field] = ... resolves one level against the module
                if (path.size() == 1)
                    state.builtin_module_writes.insert(std::string(k0));
                else if (!key_str(path[1]).empty() && path.size() == 2)
                    state.builtin_field_writes.insert(std::string(k0) + "." + std::string(key_str(path[1])));
                else
                    state.builtin_module_writes.insert(std::string(k0));
                continue;
            }
            if (path.size() == 1) {
                std::string fk(root);
                fk += '.';
                fk.append(k0.data(), k0.size());
                state.builtin_field_writes.insert(std::move(fk));
            } else if (root_is_g) {
                //------------------ _G.<non-module>[...] = ... cannot be a registry field chain
                std::string fk(root);
                fk += '.';
                fk.append(k0.data(), k0.size());
                state.builtin_field_writes.insert(std::move(fk));
            } else {
                state.builtin_module_writes.insert(std::string(root));
            }
        }
    }

    //------------------ alias registration: locals bound to registry std functions gain intrinsic/cfunc/numeric lowering
    state.numeric_builtin_aliases.clear();
    state.intrinsic_aliases.clear();
    state.builtin_aliases.clear();
    for (const auto &node : ctx.nodes) {
        uint32_t first_t = 0, t_count = 0, first_v = 0, v_count = 0;
        if (node.type == NodeType::LocalDecl) {
            first_t = node.as.local_decl.first_ident;
            t_count = node.as.local_decl.ident_count;
            first_v = node.as.local_decl.first_value;
            v_count = node.as.local_decl.value_count;
        } else if (node.type == NodeType::Assignment) {
            first_t = node.as.assign.first_target;
            t_count = node.as.assign.target_count;
            first_v = node.as.assign.first_value;
            v_count = node.as.assign.value_count;
        } else {
            continue;
        }
        uint32_t pair = std::min(t_count, v_count);
        for (uint32_t i = 0; i < pair; ++i) {
            uint32_t t = ctx.block_statements[first_t + i];
            uint32_t v = ctx.block_statements[first_v + i];
            if (t >= ctx.nodes.size() || v >= ctx.nodes.size())
                continue;
            const auto &tn = ctx.nodes[t];
            if (tn.type != NodeType::Identifier || tn.as.ident.is_global)
                continue;
            std::string_view alias(tn.as.ident.name, tn.as.ident.length);
            if (state.reassigned_vars.count(alias) || alias_shadow_names.count(alias))
                continue;
            const BuiltinEntry *be = nullptr;
            const auto &vn = ctx.nodes[v];
            if (vn.type == NodeType::TableAccess) {
                uint32_t ti = vn.as.table_access.table;
                uint32_t ki = vn.as.table_access.key;
                if (ti >= ctx.nodes.size() || ki >= ctx.nodes.size())
                    continue;
                if (ctx.nodes[ti].type != NodeType::Identifier || ctx.nodes[ki].type != NodeType::String)
                    continue;
                std::string_view mod(ctx.nodes[ti].as.ident.name, ctx.nodes[ti].as.ident.length);
                if (!ctx.nodes[ti].as.ident.is_global)
                    continue;
                std::string_view key(ctx.nodes[ki].as.string.text, ctx.nodes[ki].as.string.length);
                if (!builtin_field_ok(state, mod, key))
                    continue;
                be = builtin_lookup(mod, key);
            } else if (vn.type == NodeType::Identifier && vn.as.ident.is_global) {
                std::string_view gname(vn.as.ident.name, vn.as.ident.length);
                if (!builtin_field_ok(state, "_G", gname))
                    continue;
                be = builtin_lookup("_G", gname);
            } else {
                continue;
            }
            if (!be || !be->alias_ok)
                continue;
            if (be->intrinsic)
                state.intrinsic_aliases[std::string(alias)] = be;
            if (be->cfunc)
                state.builtin_aliases[std::string(alias)] = be->cfunc;
            if (be->numeric)
                state.numeric_builtin_aliases.insert(std::string(alias));
        }
    }

    auto block_writes_table = [&](auto &self, uint32_t block_idx, std::string_view table_name) -> bool {
        if (block_idx == 0xFFFFFFFF || block_idx >= ctx.nodes.size())
            return false;
        const auto &block = ctx.nodes[block_idx];
        if (block.type != NodeType::Block)
            return false;
        for (uint32_t i = 0; i < block.as.block.count; ++i) {
            uint32_t s_idx = ctx.block_statements[block.as.block.first_statement + i];
            const auto &stmt = ctx.nodes[s_idx];
            if (stmt.type == NodeType::Assignment) {
                for (uint32_t t = 0; t < stmt.as.assign.target_count; ++t) {
                    uint32_t tgt = ctx.block_statements[stmt.as.assign.first_target + t];
                    auto table_of_target = [&](auto &self2, uint32_t node_idx) -> uint32_t {
                        const auto &n = ctx.nodes[node_idx];
                        if (n.type == NodeType::TableAccess)
                            return self2(self2, n.as.table_access.table);
                        return node_idx;
                    };
                    uint32_t base = table_of_target(table_of_target, tgt);
                    if (base < ctx.nodes.size() && ctx.nodes[base].type == NodeType::Identifier) {
                        std::string_view base_name(ctx.nodes[base].as.ident.name, ctx.nodes[base].as.ident.length);
                        if (base_name == table_name)
                            return true;
                    }
                }
            } else if (stmt.type == NodeType::Block) {
                if (self(self, s_idx, table_name))
                    return true;
            } else if (stmt.type == NodeType::ForStatement) {
                if (self(self, stmt.as.for_stmt.body_block, table_name))
                    return true;
            } else if (stmt.type == NodeType::WhileStatement) {
                if (self(self, stmt.as.while_stmt.body_block, table_name))
                    return true;
            } else if (stmt.type == NodeType::RepeatStatement) {
                if (self(self, stmt.as.repeat_stmt.body_block, table_name))
                    return true;
            } else if (stmt.type == NodeType::IfStatement) {
                if (stmt.as.if_stmt.then_block < ctx.nodes.size() && self(self, stmt.as.if_stmt.then_block, table_name))
                    return true;
                if (stmt.as.if_stmt.else_block != 0xFFFFFFFF && self(self, stmt.as.if_stmt.else_block, table_name))
                    return true;
            }
        }
        return false;
    };

    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::Block) {
            std::map<uint32_t, uint32_t> pending_tables;

            for (uint32_t i = 0; i < node.as.block.count; ++i) {
                uint32_t stmt_idx = ctx.block_statements[node.as.block.first_statement + i];
                const ASTNode &stmt = ctx.nodes[stmt_idx];

                if (stmt.type == NodeType::LocalDecl && stmt.as.local_decl.value_count == 1) {
                    uint32_t val_idx = ctx.block_statements[stmt.as.local_decl.first_value];
                    if (ctx.nodes[val_idx].type == NodeType::TableConstructor
                        && ctx.nodes[val_idx].as.table_cons.count == 0) {
                        pending_tables[ctx.block_statements[stmt.as.local_decl.first_ident]] = val_idx;
                    }
                } else if (stmt.type == NodeType::Assignment && stmt.as.assign.value_count == 1) {
                    uint32_t val_idx = ctx.block_statements[stmt.as.assign.first_value];
                    if (ctx.nodes[val_idx].type == NodeType::TableConstructor
                        && ctx.nodes[val_idx].as.table_cons.count == 0) {
                        pending_tables[ctx.block_statements[stmt.as.assign.first_target]] = val_idx;
                    }
                } else if (stmt.type == NodeType::ForStatement) {
                    auto has_forward_ref
                        = [&](uint32_t expr_node, const std::vector<std::string> &pending_names) -> bool {
                        std::vector<uint32_t> stack = { expr_node };
                        while (!stack.empty()) {
                            uint32_t nid = stack.back();
                            stack.pop_back();
                            const auto &n = ctx.nodes[nid];
                            if (n.type == NodeType::Identifier && !n.as.ident.is_global) {
                                std::string_view nm(n.as.ident.name, n.as.ident.length);
                                for (auto &pn : pending_names) {
                                    if (nm == pn)
                                        return true;
                                }
                                continue;
                            }
                            auto push = [&](uint32_t child) {
                                if (child != 0xFFFFFFFF && child < ctx.nodes.size())
                                    stack.push_back(child);
                            };
                            switch (n.type) {
                            case NodeType::BinaryOp:
                                push(n.as.bin_op.left);
                                push(n.as.bin_op.right);
                                break;
                            case NodeType::UnaryOp:
                                push(n.as.unary_op.expr);
                                break;
                            case NodeType::ParenExpression:
                                push(n.as.paren_expr.expr);
                                break;
                            case NodeType::CallExpression: {
                                for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
                                    push(ctx.block_statements[n.as.call_expr.first_arg + i]);
                                push(n.as.call_expr.target);
                                break;
                            }
                            case NodeType::TableAccess:
                                push(n.as.table_access.table);
                                push(n.as.table_access.key);
                                break;
                            case NodeType::IntrinsicCall: {
                                for (uint32_t i = 0; i < n.as.intrinsic_call.arg_count; ++i)
                                    push(ctx.block_statements[n.as.intrinsic_call.first_arg + i]);
                                break;
                            }
                            default:
                                break;
                            }
                        }
                        return false;
                    };
                    std::vector<std::string> _pending_names;
                    for (auto &_pp : pending_tables) {
                        _pending_names.push_back(get_ast_string(ctx, _pp.first));
                    }
                    for (auto &pair : pending_tables) {
                        uint32_t table_node = pair.second;
                        if (state.table_presize.find(table_node) == state.table_presize.end()) {
                            std::string table_name = get_ast_string(ctx, pair.first);
                            bool hw = !table_name.empty()
                                && block_writes_table(block_writes_table, stmt.as.for_stmt.body_block, table_name);
                            if (hw && !has_forward_ref(stmt.as.for_stmt.limit_expr, _pending_names)) {
                                state.table_presize[table_node] = stmt.as.for_stmt.limit_expr;
                                if (!table_name.empty())
                                    array_bounds[table_name] = stmt.as.for_stmt.limit_expr;
                            }
                        }
                    }
                    pending_tables.clear();
                }
            }
        }

        if (node.type == NodeType::ForStatement) {
            std::string_view name(ctx.nodes[node.as.for_stmt.var_ident].as.ident.name,
                ctx.nodes[node.as.for_stmt.var_ident].as.ident.length);
            known_numbers.insert(name);

            uint32_t limit_expr = node.as.for_stmt.limit_expr;
            if (limit_expr < ctx.nodes.size() && ctx.nodes[limit_expr].type == NodeType::Identifier) {
                std::string_view lim_name(ctx.nodes[limit_expr].as.ident.name, ctx.nodes[limit_expr].as.ident.length);
                known_numbers.insert(lim_name);
            }

            std::string vname = get_ast_string(ctx, node.as.for_stmt.var_ident);
            if (!vname.empty()) {
                if (loop_limits.count(vname) && loop_limits[vname] != node.as.for_stmt.limit_expr) {
                    std::string l1 = get_ast_string(ctx, loop_limits[vname]);
                    std::string l2 = get_ast_string(ctx, node.as.for_stmt.limit_expr);
                    if (l1 != l2)
                        loop_limit_conflicts[vname] = true;
                }
                loop_limits[vname] = node.as.for_stmt.limit_expr;
            }
        }
    }

    for (const auto &nd : ctx.nodes) {
        if (nd.type == NodeType::FunctionDef) {
            for (size_t p = 0; p < nd.as.func_def.param_count; ++p) {
                uint32_t pi = ctx.block_statements[nd.as.func_def.first_param + p];
                if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier) {
                    auto pn = std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length);
                    param_names.insert(pn);
                }
            }
        }
    }

    for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
        const auto &node = ctx.nodes[ni];
        if (node.type != NodeType::ForStatement)
            continue;
        uint32_t var = node.as.for_stmt.var_ident;
        if (var >= ctx.nodes.size() || ctx.nodes[var].type != NodeType::Identifier)
            continue;
        auto nm = std::string_view(ctx.nodes[var].as.ident.name, ctx.nodes[var].as.ident.length);
        if (param_names.count(nm))
            continue;
        double sd = 0;
        int64_t si = 0;
        bool sint = false;
        bool int_start = is_literal_number(ctx, node.as.for_stmt.start_expr, sd, si, sint) && sint;
        bool int_step = node.as.for_stmt.step_expr == 0xFFFFFFFF;
        if (!int_step) {
            double td = 0;
            int64_t ti = 0;
            bool tint = false;
            int_step = is_literal_number(ctx, node.as.for_stmt.step_expr, td, ti, tint) && tint;
        }
        if (int_start && int_step) {
            std::string s(nm);
            if (!state.native_integers.count(s))
                state.native_integers.insert(s);
        }
    }
}

//------------------ collect_numeric_loop_var_uses: identifiers that resolve to a numeric for-loop variable in scope
static void collect_numeric_loop_var_uses(const ASTContext &ctx, const AnalysisState &state,
    uint32_t root_node, std::set<uint32_t> &out) {
    struct Binding {
        bool loop_var;
        uint32_t owner;
    };
    std::vector<std::vector<std::pair<std::string_view, Binding>>> scopes;

    auto ident_name = [&](uint32_t idx) -> std::string_view {
        if (idx >= ctx.nodes.size() || ctx.nodes[idx].type != NodeType::Identifier)
            return {};
        return std::string_view(ctx.nodes[idx].as.ident.name, ctx.nodes[idx].as.ident.length);
    };
    auto add_binding = [&](std::string_view nm, bool loop_var, uint32_t owner) {
        if (!nm.empty() && !scopes.empty())
            scopes.back().emplace_back(nm, Binding{ loop_var, owner });
    };
    auto lookup = [&](std::string_view nm) -> const Binding * {
        for (auto s = scopes.rbegin(); s != scopes.rend(); ++s)
            for (auto b = s->rbegin(); b != s->rend(); ++b)
                if (b->first == nm)
                    return &b->second;
        return nullptr;
    };
    std::function<void(uint32_t)> walk = [&](uint32_t idx) {
        if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
            return;
        const auto &n = ctx.nodes[idx];
        switch (n.type) {
        case NodeType::Identifier: {
            if (n.as.ident.is_global)
                break;
            const Binding *b = lookup(std::string_view(n.as.ident.name, n.as.ident.length));
            if (b && b->loop_var && b->owner == owner_of_node(state, idx))
                out.insert(idx);
            break;
        }
        case NodeType::Block:
            scopes.emplace_back();
            for (uint32_t i = 0; i < n.as.block.count; ++i)
                walk(ctx.block_statements[n.as.block.first_statement + i]);
            scopes.pop_back();
            break;
        case NodeType::LocalDecl:
        case NodeType::GlobalDeclStatement: {
            bool is_local = n.type == NodeType::LocalDecl;
            uint32_t v_count = is_local ? n.as.local_decl.value_count : n.as.global_decl.value_count;
            uint32_t f_value = is_local ? n.as.local_decl.first_value : n.as.global_decl.first_value;
            uint32_t id_count = is_local ? n.as.local_decl.ident_count : n.as.global_decl.ident_count;
            uint32_t f_ident = is_local ? n.as.local_decl.first_ident : n.as.global_decl.first_ident;
            for (uint32_t i = 0; i < v_count; ++i)
                walk(ctx.block_statements[f_value + i]);
            uint32_t owner = owner_of_node(state, idx);
            for (uint32_t i = 0; i < id_count; ++i)
                add_binding(ident_name(ctx.block_statements[f_ident + i]), false, owner);
            break;
        }
        case NodeType::Assignment:
            for (uint32_t i = 0; i < n.as.assign.target_count; ++i)
                walk(ctx.block_statements[n.as.assign.first_target + i]);
            for (uint32_t i = 0; i < n.as.assign.value_count; ++i)
                walk(ctx.block_statements[n.as.assign.first_value + i]);
            break;
        case NodeType::BinaryOp:
            walk(n.as.bin_op.left);
            walk(n.as.bin_op.right);
            break;
        case NodeType::UnaryOp:
            walk(n.as.unary_op.expr);
            break;
        case NodeType::CallExpression:
            walk(n.as.call_expr.target);
            for (uint32_t i = 0; i < n.as.call_expr.arg_count; ++i)
                walk(ctx.block_statements[n.as.call_expr.first_arg + i]);
            break;
        case NodeType::IntrinsicCall:
            for (uint32_t i = 0; i < n.as.intrinsic_call.arg_count; ++i)
                walk(ctx.block_statements[n.as.intrinsic_call.first_arg + i]);
            break;
        case NodeType::IfStatement:
            walk(n.as.if_stmt.condition);
            walk(n.as.if_stmt.then_block);
            walk(n.as.if_stmt.else_block);
            break;
        case NodeType::WhileStatement:
            walk(n.as.while_stmt.condition);
            walk(n.as.while_stmt.body_block);
            break;
        case NodeType::RepeatStatement: {
            scopes.emplace_back();
            uint32_t body = n.as.repeat_stmt.body_block;
            if (body < ctx.nodes.size() && ctx.nodes[body].type == NodeType::Block) {
                const auto &bn = ctx.nodes[body];
                for (uint32_t i = 0; i < bn.as.block.count; ++i)
                    walk(ctx.block_statements[bn.as.block.first_statement + i]);
            } else {
                walk(body);
            }
            walk(n.as.repeat_stmt.condition);
            scopes.pop_back();
            break;
        }
        case NodeType::ForStatement:
            walk(n.as.for_stmt.start_expr);
            walk(n.as.for_stmt.limit_expr);
            walk(n.as.for_stmt.step_expr);
            scopes.emplace_back();
            add_binding(ident_name(n.as.for_stmt.var_ident), true, owner_of_node(state, idx));
            walk(n.as.for_stmt.body_block);
            scopes.pop_back();
            break;
        case NodeType::GenericForStatement: {
            for (uint32_t i = 0; i < n.as.generic_for.iter_count; ++i)
                walk(ctx.block_statements[n.as.generic_for.first_iter + i]);
            scopes.emplace_back();
            uint32_t owner = owner_of_node(state, idx);
            for (uint32_t i = 0; i < n.as.generic_for.var_count; ++i)
                add_binding(ident_name(ctx.block_statements[n.as.generic_for.first_var + i]), false, owner);
            walk(n.as.generic_for.body_block);
            scopes.pop_back();
            break;
        }
        case NodeType::DoStatement:
            walk(n.as.do_stmt.body_block);
            break;
        case NodeType::TableConstructor:
            for (uint32_t i = 0; i < n.as.table_cons.count; ++i) {
                walk(ctx.block_statements[n.as.table_cons.first_item + i * 2]);
                walk(ctx.block_statements[n.as.table_cons.first_item + i * 2 + 1]);
            }
            break;
        case NodeType::TableAccess:
            walk(n.as.table_access.table);
            walk(n.as.table_access.key);
            break;
        case NodeType::FunctionDef: {
            scopes.emplace_back();
            for (uint32_t i = 0; i < n.as.func_def.param_count; ++i)
                add_binding(ident_name(ctx.block_statements[n.as.func_def.first_param + i]), false, idx);
            if (n.as.func_def.is_vararg)
                add_binding(ident_name(n.as.func_def.named_vararg_ident), false, idx);
            walk(n.as.func_def.body_block);
            scopes.pop_back();
            break;
        }
        case NodeType::ReturnStatement:
            for (uint32_t i = 0; i < n.as.return_stmt.value_count; ++i)
                walk(ctx.block_statements[n.as.return_stmt.first_value + i]);
            break;
        case NodeType::ParenExpression:
            walk(n.as.paren_expr.expr);
            break;
        default:
            break;
        }
    };
    walk(root_node);
}

//------------------ pass_numeric_params: numeric parameter detection and native_numbers finalization
void pass_numeric_params(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    auto &known_numbers = sk.known_numbers;
    auto &disqualified = sk.disqualified;
    auto &param_names = sk.param_names;
    state.param_numbers.clear();

    std::set<std::string> numeric_params;

    for (uint32_t node_idx = 0; node_idx < ctx.nodes.size(); ++node_idx) {
        const auto &node = ctx.nodes[node_idx];
        if (node.type == NodeType::LocalDecl) {
            for (uint32_t ii = 0; ii < node.as.local_decl.ident_count; ++ii) {
                uint32_t idi = ctx.block_statements[node.as.local_decl.first_ident + ii];
                if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier)
                    continue;
                std::string nm(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
                if (known_numbers.count(nm) && !state.native_integers.count(nm)) {
                    uint32_t vi = (ii < node.as.local_decl.value_count)
                        ? ctx.block_statements[node.as.local_decl.first_value + ii]
                        : 0xFFFFFFFF;
                    if (is_purely_integer_expr(ctx, state, vi) && !reassigned_with_non_int(ctx, state, nm, node_idx))
                        state.native_integers.insert(std::string(nm));
                }
            }
        } else if (node.type == NodeType::Assignment) {
            for (uint32_t ii = 0; ii < node.as.assign.target_count; ++ii) {
                uint32_t ti = ctx.block_statements[node.as.assign.first_target + ii];
                if (ti >= ctx.nodes.size() || ctx.nodes[ti].type != NodeType::Identifier)
                    continue;
                std::string_view nm(ctx.nodes[ti].as.ident.name, ctx.nodes[ti].as.ident.length);
                if (known_numbers.count(nm) && !state.native_integers.count(std::string(nm))) {
                    uint32_t vi = (ii < node.as.assign.value_count)
                        ? ctx.block_statements[node.as.assign.first_value + ii]
                        : 0xFFFFFFFF;
                    if (is_purely_integer_expr(ctx, state, vi) && !reassigned_with_non_int(ctx, state, nm, node_idx))
                        state.native_integers.insert(std::string(nm));
                }
            }
        }
    }

    int _np_debug_node_count = 0;
    state.param_numbers.clear();
    std::map<std::string_view, uint32_t> func_name_node;
    for (const auto &node : ctx.nodes) {
        uint32_t first_t = 0, t_count = 0, first_v = 0, v_count = 0;
        if (node.type == NodeType::LocalDecl) {
            first_t = node.as.local_decl.first_ident;
            t_count = node.as.local_decl.ident_count;
            first_v = node.as.local_decl.first_value;
            v_count = node.as.local_decl.value_count;
        } else if (node.type == NodeType::Assignment) {
            first_t = node.as.assign.first_target;
            t_count = node.as.assign.target_count;
            first_v = node.as.assign.first_value;
            v_count = node.as.assign.value_count;
        } else {
            continue;
        }
        uint32_t pair = std::min(t_count, v_count);
        for (uint32_t i = 0; i < pair; ++i) {
            uint32_t t = ctx.block_statements[first_t + i];
            uint32_t v = ctx.block_statements[first_v + i];
            if (t >= ctx.nodes.size() || v >= ctx.nodes.size())
                continue;
            if (ctx.nodes[t].type != NodeType::Identifier || ctx.nodes[t].as.ident.is_global
                || ctx.nodes[v].type != NodeType::FunctionDef)
                continue;
            std::string_view fname(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length);
            if (!state.reassigned_vars.count(fname))
                func_name_node[fname] = v;
        }
    }
    std::map<uint32_t, std::vector<std::string_view>> func_def_params;
    for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
        const auto &nd = ctx.nodes[ni];
        if (nd.type != NodeType::FunctionDef)
            continue;
        _np_debug_node_count++;
        for (size_t p = 0; p < nd.as.func_def.param_count; ++p) {
            uint32_t pi = ctx.block_statements[nd.as.func_def.first_param + p];
            if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier)
                func_def_params[ni].push_back(
                    std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length));
        }
    }

    //------------------ metamethod_funcs: functions used as a __-prefixed table field; their parameters keep the runtime type
    std::set<uint32_t> metamethod_funcs;
    auto is_meta_key = [&](uint32_t kidx) {
        if (kidx >= ctx.nodes.size())
            return false;
        const auto &k = ctx.nodes[kidx];
        return k.type == NodeType::String && k.as.string.length >= 3 && k.as.string.text[0] == '_'
            && k.as.string.text[1] == '_';
    };
    for (const auto &node : ctx.nodes) {
        if (node.type == NodeType::TableConstructor) {
            for (uint32_t i = 0; i < node.as.table_cons.count; ++i) {
                uint32_t k = ctx.block_statements[node.as.table_cons.first_item + i * 2];
                uint32_t v = ctx.block_statements[node.as.table_cons.first_item + i * 2 + 1];
                if (v < ctx.nodes.size() && ctx.nodes[v].type == NodeType::FunctionDef && is_meta_key(k))
                    metamethod_funcs.insert(v);
            }
        } else if (node.type == NodeType::Assignment) {
            for (uint32_t i = 0; i < node.as.assign.target_count && i < node.as.assign.value_count; ++i) {
                uint32_t t = ctx.block_statements[node.as.assign.first_target + i];
                uint32_t v = ctx.block_statements[node.as.assign.first_value + i];
                if (t >= ctx.nodes.size() || v >= ctx.nodes.size())
                    continue;
                if (ctx.nodes[t].type != NodeType::TableAccess || ctx.nodes[v].type != NodeType::FunctionDef)
                    continue;
                if (is_meta_key(ctx.nodes[t].as.table_access.key))
                    metamethod_funcs.insert(v);
            }
        }
    }

    std::set<uint32_t> escaping_funcs;
    {
        std::set<uint32_t> decl_sites;
        std::set<uint32_t> call_targets;
        for (const auto &nd : ctx.nodes) {
            if (nd.type == NodeType::FunctionDef) {
                for (uint32_t p = 0; p < nd.as.func_def.param_count; ++p)
                    decl_sites.insert(ctx.block_statements[nd.as.func_def.first_param + p]);
            } else if (nd.type == NodeType::LocalDecl) {
                for (uint32_t i = 0; i < nd.as.local_decl.ident_count; ++i)
                    decl_sites.insert(ctx.block_statements[nd.as.local_decl.first_ident + i]);
            } else if (nd.type == NodeType::Assignment) {
                for (uint32_t i = 0; i < nd.as.assign.target_count; ++i)
                    decl_sites.insert(ctx.block_statements[nd.as.assign.first_target + i]);
            } else if (nd.type == NodeType::ForStatement) {
                decl_sites.insert(nd.as.for_stmt.var_ident);
            } else if (nd.type == NodeType::GenericForStatement) {
                for (uint32_t i = 0; i < nd.as.generic_for.var_count; ++i)
                    decl_sites.insert(ctx.block_statements[nd.as.generic_for.first_var + i]);
            } else if (nd.type == NodeType::CallExpression) {
                call_targets.insert(nd.as.call_expr.target);
            }
        }
        std::set<std::string_view> value_names;
        for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
            const auto &nd = ctx.nodes[ni];
            if (nd.type != NodeType::Identifier || nd.as.ident.is_global)
                continue;
            if (decl_sites.count(ni) || call_targets.count(ni))
                continue;
            value_names.insert(std::string_view(nd.as.ident.name, nd.as.ident.length));
        }
        std::set<uint32_t> named_funcs;
        for (const auto &kv : func_name_node) {
            named_funcs.insert(kv.second);
            if (value_names.count(kv.first))
                escaping_funcs.insert(kv.second);
        }
        for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
            if (ctx.nodes[ni].type == NodeType::FunctionDef && !named_funcs.count(ni))
                escaping_funcs.insert(ni);
        }
    }

    std::set<std::pair<uint32_t, std::string>> blocked_params;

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
        for (const auto &nd : ctx.nodes) {
            if (nd.type != NodeType::CallExpression)
                continue;
            uint32_t tgt = nd.as.call_expr.target;
            if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier)
                continue;
            std::string_view callee(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            auto cit = func_name_node.find(callee);
            if (cit == func_name_node.end())
                continue;
            const auto &fn = ctx.nodes[cit->second].as.func_def;
            for (uint32_t ai = 0; ai < nd.as.call_expr.arg_count && ai < fn.param_count; ++ai) {
                uint32_t a_idx = ctx.block_statements[nd.as.call_expr.first_arg + ai];
                if (a_idx >= ctx.nodes.size())
                    continue;
                const auto &an = ctx.nodes[a_idx];
                bool not_a_number = an.type == NodeType::TableConstructor || an.type == NodeType::String
                    || an.type == NodeType::TrueLiteral || an.type == NodeType::FalseLiteral
                    || an.type == NodeType::NilLiteral || an.type == NodeType::FunctionDef;
                if (!not_a_number && an.type == NodeType::Identifier)
                    not_a_number = table_locals.count(std::string_view(an.as.ident.name, an.as.ident.length)) > 0;
                if (!not_a_number)
                    continue;
                uint32_t p_idx = ctx.block_statements[fn.first_param + ai];
                if (p_idx >= ctx.nodes.size() || ctx.nodes[p_idx].type != NodeType::Identifier)
                    continue;
                std::string pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
                blocked_params.insert({ cit->second, pname });
                state.param_numbers[cit->second].erase(pname);
            }
        }
    }

    bool np_changed = true;
    for (int iter = 0; iter < 10 && np_changed; ++iter) {
        np_changed = false;
        for (uint32_t ni = 0; ni < ctx.nodes.size(); ++ni) {
            const auto &nd = ctx.nodes[ni];
            if (nd.type != NodeType::FunctionDef)
                continue;
            auto &fparams = func_def_params[ni];
            const bool can_seed = !metamethod_funcs.count(ni) && !escaping_funcs.count(ni);

            //------------------ a parameter read for truthiness can be nil, which a native double would turn into the truthy 0
            auto block_param = [&](uint32_t idx) {
                if (idx >= ctx.nodes.size() || ctx.nodes[idx].type != NodeType::Identifier)
                    return;
                std::string_view nm(ctx.nodes[idx].as.ident.name, ctx.nodes[idx].as.ident.length);
                for (auto &fp : fparams) {
                    if (fp == nm) {
                        blocked_params.insert({ ni, std::string(nm) });
                        state.param_numbers[ni].erase(std::string(nm));
                    }
                }
            };
            auto is_nil_node = [&](uint32_t idx) {
                return idx < ctx.nodes.size() && ctx.nodes[idx].type == NodeType::NilLiteral;
            };

            std::vector<uint32_t> stack = { nd.as.func_def.body_block };
            std::set<uint32_t> visited;
            while (!stack.empty()) {
                uint32_t nid = stack.back();
                stack.pop_back();
                if (nid == 0xFFFFFFFF || nid >= ctx.nodes.size())
                    continue;
                if (!visited.insert(nid).second)
                    continue;
                const auto &nn = ctx.nodes[nid];

                if (nn.type == NodeType::Block) {
                    for (uint32_t bi = 0; bi < nn.as.block.count; ++bi)
                        stack.push_back(ctx.block_statements[nn.as.block.first_statement + bi]);
                }
                if (nn.type == NodeType::LocalDecl) {
                    for (uint32_t vi = 0; vi < nn.as.local_decl.value_count; ++vi)
                        stack.push_back(ctx.block_statements[nn.as.local_decl.first_value + vi]);
                }
                if (nn.type == NodeType::Assignment) {
                    for (uint32_t vi = 0; vi < nn.as.assign.value_count; ++vi)
                        stack.push_back(ctx.block_statements[nn.as.assign.first_value + vi]);
                }
                if (nn.type == NodeType::ForStatement) {
                    stack.push_back(nn.as.for_stmt.start_expr);
                    stack.push_back(nn.as.for_stmt.limit_expr);
                    if (nn.as.for_stmt.step_expr != 0xFFFFFFFF)
                        stack.push_back(nn.as.for_stmt.step_expr);
                    stack.push_back(nn.as.for_stmt.body_block);
                }
                if (nn.type == NodeType::IfStatement) {
                    block_param(nn.as.if_stmt.condition);
                    stack.push_back(nn.as.if_stmt.condition);
                    stack.push_back(nn.as.if_stmt.then_block);
                    if (nn.as.if_stmt.else_block != 0xFFFFFFFF)
                        stack.push_back(nn.as.if_stmt.else_block);
                }
                if (nn.type == NodeType::WhileStatement || nn.type == NodeType::RepeatStatement) {
                    block_param(nn.as.while_stmt.condition);
                    stack.push_back(nn.as.while_stmt.condition);
                    stack.push_back(nn.as.while_stmt.body_block);
                }
                if (nn.type == NodeType::BinaryOp) {
                    stack.push_back(nn.as.bin_op.left);
                    stack.push_back(nn.as.bin_op.right);
                }
                if (nn.type == NodeType::UnaryOp) {
                    if (nn.as.unary_op.op == static_cast<int>(UnaryOp::Not)
                        || nn.as.unary_op.op == static_cast<int>(UnaryOp::BNot))
                        block_param(nn.as.unary_op.expr);
                    stack.push_back(nn.as.unary_op.expr);
                }
                if (nn.type == NodeType::ParenExpression) {
                    stack.push_back(nn.as.paren_expr.expr);
                }
                if (nn.type == NodeType::GenericForStatement) {
                    stack.push_back(nn.as.generic_for.body_block);
                }
                if (nn.type == NodeType::FunctionDef) {
                    stack.push_back(nn.as.func_def.body_block);
                }
                if (nn.type == NodeType::ReturnStatement) {
                    for (uint32_t ri = 0; ri < nn.as.return_stmt.value_count; ++ri)
                        stack.push_back(ctx.block_statements[nn.as.return_stmt.first_value + ri]);
                }

                if (nn.type == NodeType::BinaryOp) {
                    int op = nn.as.bin_op.op;
                    if (op == static_cast<int>(BinaryOp::Or) || op == static_cast<int>(BinaryOp::And)) {
                        block_param(nn.as.bin_op.left);
                        block_param(nn.as.bin_op.right);
                    }
                    if ((op == static_cast<int>(BinaryOp::Eq) || op == static_cast<int>(BinaryOp::Ne))
                        && (is_nil_node(nn.as.bin_op.left) || is_nil_node(nn.as.bin_op.right))) {
                        block_param(nn.as.bin_op.left);
                        block_param(nn.as.bin_op.right);
                    }
                    bool is_arith = (op >= static_cast<int>(BinaryOp::Add) && op <= static_cast<int>(BinaryOp::Div))
                        || (op >= static_cast<int>(BinaryOp::Mod) && op <= static_cast<int>(BinaryOp::Pow));
                    bool is_bitwise = op >= static_cast<int>(BinaryOp::BitAnd) && op <= static_cast<int>(BinaryOp::Shr);
                    if (is_arith || is_bitwise) {
                        auto check_arith = [&](uint32_t idx) {
                            if (idx < ctx.nodes.size() && ctx.nodes[idx].type == NodeType::Identifier) {
                                std::string_view nm(ctx.nodes[idx].as.ident.name, ctx.nodes[idx].as.ident.length);
                                for (auto &fp : fparams) {
                                    if (fp != nm)
                                        continue;
                                    //------------------ a bitwise operand may be a string coerced by its metatable, so it cannot become a native double
                                    if (is_bitwise) {
                                        block_param(idx);
                                        return;
                                    }
                                    if (can_seed && !blocked_params.count({ ni, std::string(nm) })
                                        && !state.param_numbers[ni].count(std::string(nm))) {
                                        state.param_numbers[ni].insert(std::string(nm));
                                        np_changed = true;
                                    }
                                }
                            }
                        };
                        check_arith(nn.as.bin_op.left);
                        check_arith(nn.as.bin_op.right);
                    }
                }
                if (nn.type == NodeType::CallExpression) {
                    for (uint32_t ai = 0; ai < nn.as.call_expr.arg_count; ++ai)
                        stack.push_back(ctx.block_statements[nn.as.call_expr.first_arg + ai]);
                    uint32_t tgt = nn.as.call_expr.target;
                    //------------------ type-observing builtins (type, tostring, print) cannot receive a parameter lowered to a native double
                    static const std::set<std::string_view> kTypeObservers = { "type", "tostring", "print", "rawlen",
                        "select", "assert", "error" };
                    bool observes_type = false;
                    if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier
                        && !func_name_node.count(std::string_view(
                               ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length))) {
                        observes_type = kTypeObservers.count(
                                            std::string_view(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length))
                            > 0;
                    } else if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::TableAccess) {
                        //------------------ math.type reports "integer"/"float", so a native double argument would answer for the caller
                        const auto &ta = ctx.nodes[tgt].as.table_access;
                        if (ta.table < ctx.nodes.size() && ctx.nodes[ta.table].type == NodeType::Identifier
                            && ta.key < ctx.nodes.size() && ctx.nodes[ta.key].type == NodeType::String) {
                            std::string_view tn(ctx.nodes[ta.table].as.ident.name, ctx.nodes[ta.table].as.ident.length);
                            std::string_view kn(ctx.nodes[ta.key].as.string.text, ctx.nodes[ta.key].as.string.length);
                            observes_type = (tn == "math" && kn == "type");
                        }
                    }
                    if (observes_type) {
                        for (uint32_t ai = 0; ai < nn.as.call_expr.arg_count; ++ai)
                            block_param(ctx.block_statements[nn.as.call_expr.first_arg + ai]);
                    }
                    if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier) {
                        std::string_view callee(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
                        auto cit = func_name_node.find(callee);
                        if (cit != func_name_node.end()) {
                            uint32_t ci = cit->second;
                            auto cpit = func_def_params.find(ci);
                            if (cpit != func_def_params.end()) {
                                const auto &cparams = cpit->second;
                                for (size_t ai = 0; ai < nn.as.call_expr.arg_count && ai < cparams.size(); ++ai) {
                                    uint32_t arg_nid = ctx.block_statements[nn.as.call_expr.first_arg + ai];
                                    if (arg_nid < ctx.nodes.size()) {
                                        const auto &arg_node = ctx.nodes[arg_nid];
                                        if (arg_node.type == NodeType::TableConstructor || arg_node.type == NodeType::String
                                            || arg_node.type == NodeType::TrueLiteral
                                            || arg_node.type == NodeType::FalseLiteral
                                            || arg_node.type == NodeType::NilLiteral
                                            || arg_node.type == NodeType::FunctionDef) {
                                            std::string cpn(cparams[ai]);
                                            if (!blocked_params.count({ ci, cpn })) {
                                                blocked_params.insert({ ci, cpn });
                                                if (state.param_numbers[ci].erase(cpn) > 0)
                                                    np_changed = true;
                                            }
                                        }
                                    }
                                    if (arg_nid < ctx.nodes.size() && ctx.nodes[arg_nid].type == NodeType::Identifier) {
                                        std::string_view arg_nm(
                                            ctx.nodes[arg_nid].as.ident.name, ctx.nodes[arg_nid].as.ident.length);
                                        std::string callee_pn(cparams[ai]);
                                        bool callee_numeric = state.param_numbers[ci].count(callee_pn) > 0;
                                        //------------------ only a callee param proven unable to take a number keeps the caller's boxed:
                                        //------------------ a callee merely not proven yet may be established on a later round
                                        bool callee_boxed = blocked_params.count({ ci, callee_pn }) > 0;
                                        for (auto &fp : fparams) {
                                            if (fp != arg_nm)
                                                continue;
                                            if (callee_numeric) {
                                                if (!blocked_params.count({ ni, std::string(arg_nm) })
                                                    && !state.param_numbers[ni].count(std::string(arg_nm))) {
                                                    state.param_numbers[ni].insert(std::string(arg_nm));
                                                    np_changed = true;
                                                }
                                            } else if (callee_boxed) {
                                                blocked_params.insert({ ni, std::string(arg_nm) });
                                                if (state.param_numbers[ni].erase(std::string(arg_nm)) > 0)
                                                    np_changed = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    {
        std::map<uint32_t, std::string_view> def_to_name;
        for (const auto &kv : func_name_node)
            def_to_name[kv.second] = kv.first;

        auto rebuild_return_proofs = [&]() {
            std::set<std::string_view> proven;
            for (const auto &kv : func_name_node) {
                const auto &fn = ctx.nodes[kv.second].as.func_def;
                std::vector<bool> flags(fn.param_count, false);
                auto pit = state.param_numbers.find(kv.second);
                if (pit != state.param_numbers.end()) {
                    for (uint32_t p = 0; p < fn.param_count; ++p) {
                        uint32_t pi = ctx.block_statements[fn.first_param + p];
                        if (pi >= ctx.nodes.size() || ctx.nodes[pi].type != NodeType::Identifier)
                            continue;
                        std::string_view pn(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length);
                        flags[p] = pit->second.count(std::string(pn)) > 0;
                    }
                }
                state.func_param_native[kv.first] = std::move(flags);
            }
            for (const auto &kv : func_name_node) {
                if (function_returns_native(ctx, state, kv.second, kv.first, &known_numbers))
                    proven.insert(kv.first);
            }
            state.native_return_funcs = std::move(proven);
        };

    {
        std::set<std::string_view> loop_vars;
        for (const auto &nd : ctx.nodes) {
            if (nd.type == NodeType::ForStatement) {
                uint32_t vi = nd.as.for_stmt.var_ident;
                if (vi < ctx.nodes.size() && ctx.nodes[vi].type == NodeType::Identifier) {
                    loop_vars.insert(std::string_view(ctx.nodes[vi].as.ident.name, ctx.nodes[vi].as.ident.length));
                }
            }
        }
        std::vector<const ASTNode *> func_defs;
        for (const auto &nd : ctx.nodes) {
            if (nd.type == NodeType::FunctionDef) {
                func_defs.push_back(&nd);
            } else if (nd.type == NodeType::LocalDecl) {
                for (uint32_t ii = 0; ii < nd.as.local_decl.value_count; ++ii) {
                    uint32_t vi = ctx.block_statements[nd.as.local_decl.first_value + ii];
                    if (vi < ctx.nodes.size() && ctx.nodes[vi].type == NodeType::FunctionDef) {
                        func_defs.push_back(&ctx.nodes[vi]);
                    }
                }
            }
        }
        std::unordered_set<std::string_view> assigned_vars;
        assigned_vars.reserve(1024);
        for (const auto &nd2 : ctx.nodes) {
            if (nd2.type == NodeType::Assignment) {
                for (uint32_t ii = 0; ii < nd2.as.assign.target_count; ++ii) {
                    uint32_t ti = ctx.block_statements[nd2.as.assign.first_target + ii];
                    if (ti < ctx.nodes.size() && ctx.nodes[ti].type == NodeType::Identifier) {
                        assigned_vars.insert(
                            std::string_view(ctx.nodes[ti].as.ident.name, ctx.nodes[ti].as.ident.length));
                    }
                }
            }
        }
        std::unordered_set<std::string_view> all_loop_vars;
        all_loop_vars.reserve(1024);
        for (const auto &nd2 : ctx.nodes) {
            if (nd2.type == NodeType::ForStatement) {
                uint32_t vi = nd2.as.for_stmt.var_ident;
                if (vi < ctx.nodes.size() && ctx.nodes[vi].type == NodeType::Identifier) {
                    all_loop_vars.insert(std::string_view(ctx.nodes[vi].as.ident.name, ctx.nodes[vi].as.ident.length));
                }
            }
        }
        std::unordered_map<std::string_view, std::vector<uint32_t>> pure_numeric_bin_by_sname2;
        pure_numeric_bin_by_sname2.reserve(1024);
        for (uint32_t idx = 0; idx < ctx.nodes.size(); ++idx) {
            const auto &bn2 = ctx.nodes[idx];
            if (bn2.type != NodeType::BinaryOp)
                continue;
            int bop2 = bn2.as.bin_op.op;
            if (bop2 < static_cast<int>(BinaryOp::Add) || bop2 > static_cast<int>(BinaryOp::Div))
                continue;
            std::function<void(uint32_t, std::vector<std::string_view> &)> collect_pure2
                = [&](uint32_t side, std::vector<std::string_view> &out) {
                      if (side >= ctx.nodes.size())
                          return;
                      const auto &sn2 = ctx.nodes[side];
                      if (sn2.type == NodeType::TableAccess) {
                          uint32_t stbl2 = sn2.as.table_access.table;
                          if (stbl2 < ctx.nodes.size() && ctx.nodes[stbl2].type == NodeType::Identifier) {
                              uint32_t key_idx2 = sn2.as.table_access.key;
                              if (key_idx2 < ctx.nodes.size()) {
                                  const auto &kn2 = ctx.nodes[key_idx2];
                                  bool key_is_num2 = (kn2.type == NodeType::Number || kn2.type == NodeType::Integer);
                                  if (!key_is_num2 && kn2.type == NodeType::Identifier) {
                                      std::string_view knm2(kn2.as.ident.name, kn2.as.ident.length);
                                      key_is_num2 = state.native_integers.count(knm2) > 0;
                                      if (!key_is_num2) {
                                          key_is_num2 = std::find(state.native_numbers.begin(),
                                                            state.native_numbers.end(), knm2)
                                              != state.native_numbers.end();
                                      }
                                      if (!key_is_num2) {
                                          key_is_num2 = all_loop_vars.count(knm2) > 0;
                                      }
                                  }
                                  if (key_is_num2) {
                                      std::string_view sname2(
                                          ctx.nodes[stbl2].as.ident.name, ctx.nodes[stbl2].as.ident.length);
                                      out.push_back(sname2);
                                  }
                              }
                          }
                      } else if (sn2.type == NodeType::ParenExpression) {
                          collect_pure2(sn2.as.paren_expr.expr, out);
                      } else if (sn2.type == NodeType::BinaryOp) {
                          collect_pure2(sn2.as.bin_op.left, out);
                          collect_pure2(sn2.as.bin_op.right, out);
                      }
                  };
            std::vector<std::string_view> tmp_snames2;
            collect_pure2(bn2.as.bin_op.left, tmp_snames2);
            collect_pure2(bn2.as.bin_op.right, tmp_snames2);
            for (auto &sname2 : tmp_snames2) {
                pure_numeric_bin_by_sname2[sname2].push_back(idx);
            }
        }
        for (const auto *fnd : func_defs) {
            const auto &nd = *fnd;
            std::set<std::string_view> func_params;
            for (size_t p = 0; p < nd.as.func_def.param_count; ++p) {
                uint32_t pi = ctx.block_statements[nd.as.func_def.first_param + p];
                if (pi < ctx.nodes.size() && ctx.nodes[pi].type == NodeType::Identifier)
                    func_params.insert(std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length));
            }
            if (func_params.empty())
                continue;

            for (auto it = func_params.begin(); it != func_params.end();) {
                if (assigned_vars.count(*it))
                    it = func_params.erase(it);
                else
                    ++it;
            }
            if (func_params.empty())
                continue;

            uint32_t fnd_idx = static_cast<uint32_t>(fnd - &ctx.nodes[0]);
            std::set<std::string_view> array_bases = func_params;
            for (uint32_t li = 0; li < ctx.nodes.size(); ++li) {
                const auto &ln = ctx.nodes[li];
                if (ln.type != NodeType::Identifier || ln.as.ident.is_global)
                    continue;
                if (owner_of_node(state, li) != fnd_idx)
                    continue;
                std::string_view lname(ln.as.ident.name, ln.as.ident.length);
                if (pure_numeric_bin_by_sname2.count(lname) && !assigned_vars.count(lname))
                    array_bases.insert(lname);
            }
            for (auto &sname : array_bases) {
                auto it2 = pure_numeric_bin_by_sname2.find(sname);
                if (it2 != pure_numeric_bin_by_sname2.end())
                    state.pure_numeric_func_params[sname].insert(fnd_idx);
            }
        }
    }

        std::set<std::string_view> arith_table_locals;
        {
            auto note_tl = [&](uint32_t t_idx, uint32_t v_idx) {
                if (t_idx >= ctx.nodes.size() || v_idx >= ctx.nodes.size())
                    return;
                const auto &tn = ctx.nodes[t_idx];
                const auto &vn = ctx.nodes[v_idx];
                if (tn.type != NodeType::Identifier || tn.as.ident.is_global)
                    return;
                bool is_table = vn.type == NodeType::TableConstructor;
                if (!is_table && vn.type == NodeType::CallExpression) {
                    uint32_t tg = vn.as.call_expr.target;
                    if (tg < ctx.nodes.size() && ctx.nodes[tg].type == NodeType::Identifier)
                        is_table = std::string_view(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length) == "setmetatable";
                }
                if (is_table)
                    arith_table_locals.insert(std::string_view(tn.as.ident.name, tn.as.ident.length));
            };
            for (const auto &nd : ctx.nodes) {
                if (nd.type == NodeType::LocalDecl) {
                    for (uint32_t i = 0; i < nd.as.local_decl.ident_count && i < nd.as.local_decl.value_count; ++i)
                        note_tl(ctx.block_statements[nd.as.local_decl.first_ident + i],
                            ctx.block_statements[nd.as.local_decl.first_value + i]);
                } else if (nd.type == NodeType::Assignment) {
                    for (uint32_t i = 0; i < nd.as.assign.target_count && i < nd.as.assign.value_count; ++i)
                        note_tl(ctx.block_statements[nd.as.assign.first_target + i],
                            ctx.block_statements[nd.as.assign.first_value + i]);
                }
            }
        }
        std::map<uint32_t, std::set<std::string_view>> arith_owner_params;
        for (uint32_t fi = 0; fi < ctx.nodes.size(); ++fi) {
            if (ctx.nodes[fi].type != NodeType::FunctionDef)
                continue;
            const auto &fd = ctx.nodes[fi].as.func_def;
            for (uint32_t pi = 0; pi < fd.param_count; ++pi) {
                uint32_t pn = ctx.block_statements[fd.first_param + pi];
                if (pn < ctx.nodes.size() && ctx.nodes[pn].type == NodeType::Identifier)
                    arith_owner_params[fi].insert(std::string_view(ctx.nodes[pn].as.ident.name, ctx.nodes[pn].as.ident.length));
            }
        }
        std::function<bool(uint32_t, uint32_t)> arith_arg_ok = [&](uint32_t x, uint32_t owner_fd) -> bool {
            if (x >= ctx.nodes.size())
                return false;
            const auto &nd = ctx.nodes[x];
            if (nd.type == NodeType::Number || nd.type == NodeType::Integer || nd.type == NodeType::String)
                return true;
            if (nd.type == NodeType::ParenExpression)
                return arith_arg_ok(nd.as.paren_expr.expr, owner_fd);
            if (nd.type == NodeType::TableAccess) {
                if (yields_number(ctx, state, x, &known_numbers, std::string_view(), nullptr))
                    return true;
                return arith_arg_ok(nd.as.table_access.table, owner_fd) && arith_arg_ok(nd.as.table_access.key, owner_fd);
            }
            if (nd.type == NodeType::BinaryOp) {
                int bop = nd.as.bin_op.op;
                if (!((bop >= static_cast<int>(BinaryOp::Add) && bop <= static_cast<int>(BinaryOp::Div))
                        || (bop >= static_cast<int>(BinaryOp::Mod) && bop <= static_cast<int>(BinaryOp::Shr))))
                    return false;
                return arith_arg_ok(nd.as.bin_op.left, owner_fd) && arith_arg_ok(nd.as.bin_op.right, owner_fd);
            }
            if (nd.type == NodeType::UnaryOp) {
                int uop = nd.as.unary_op.op;
                if (uop != static_cast<int>(UnaryOp::Minus) && uop != static_cast<int>(UnaryOp::Len))
                    return false;
                return arith_arg_ok(nd.as.unary_op.expr, owner_fd);
            }
            if (nd.type == NodeType::Identifier) {
                std::string_view nm(nd.as.ident.name, nd.as.ident.length);
                if (nd.as.ident.is_global || arith_table_locals.count(nm))
                    return false;
                auto pit = arith_owner_params.find(owner_fd);
                if (pit != arith_owner_params.end() && pit->second.count(nm))
                    return false;
                return true;
            }
            return false;
        };
        std::set<std::string_view> guard_table_locals;
        {
            auto note_tl = [&](uint32_t t_idx, uint32_t v_idx) {
                if (t_idx >= ctx.nodes.size() || v_idx >= ctx.nodes.size())
                    return;
                const auto &tn = ctx.nodes[t_idx];
                const auto &vn = ctx.nodes[v_idx];
                if (tn.type != NodeType::Identifier || tn.as.ident.is_global)
                    return;
                bool is_table = vn.type == NodeType::TableConstructor;
                if (!is_table && vn.type == NodeType::CallExpression) {
                    uint32_t tg = vn.as.call_expr.target;
                    if (tg < ctx.nodes.size() && ctx.nodes[tg].type == NodeType::Identifier)
                        is_table = std::string_view(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length) == "setmetatable";
                }
                if (is_table)
                    guard_table_locals.insert(std::string_view(tn.as.ident.name, tn.as.ident.length));
            };
            for (const auto &nd : ctx.nodes) {
                if (nd.type == NodeType::LocalDecl) {
                    for (uint32_t i = 0; i < nd.as.local_decl.ident_count && i < nd.as.local_decl.value_count; ++i)
                        note_tl(ctx.block_statements[nd.as.local_decl.first_ident + i],
                            ctx.block_statements[nd.as.local_decl.first_value + i]);
                } else if (nd.type == NodeType::Assignment) {
                    for (uint32_t i = 0; i < nd.as.assign.target_count && i < nd.as.assign.value_count; ++i)
                        note_tl(ctx.block_statements[nd.as.assign.first_target + i],
                            ctx.block_statements[nd.as.assign.first_value + i]);
                }
            }
        }
        std::set<uint32_t> numeric_loop_var_uses;
        collect_numeric_loop_var_uses(ctx, state, root_node, numeric_loop_var_uses);
        std::map<uint32_t, bool> guard_table_returns;
        std::function<bool(uint32_t)> guard_returns_table = [&](uint32_t fdef) -> bool {
            if (fdef >= ctx.nodes.size() || ctx.nodes[fdef].type != NodeType::FunctionDef)
                return true;
            auto cached = guard_table_returns.find(fdef);
            if (cached != guard_table_returns.end())
                return cached->second;
            guard_table_returns[fdef] = false;
            bool found = false;
            std::function<void(uint32_t)> scan_ret = [&](uint32_t block_idx) {
                if (block_idx == 0xFFFFFFFF || block_idx >= ctx.nodes.size() || ctx.nodes[block_idx].type != NodeType::Block)
                    return;
                const auto &blk = ctx.nodes[block_idx];
                for (uint32_t bi = 0; bi < blk.as.block.count && !found; ++bi) {
                    uint32_t si = ctx.block_statements[blk.as.block.first_statement + bi];
                    if (si >= ctx.nodes.size())
                        continue;
                    const auto &st = ctx.nodes[si];
                    if (st.type == NodeType::ReturnStatement) {
                        for (uint32_t ri = 0; ri < st.as.return_stmt.value_count && !found; ++ri) {
                            uint32_t vi = ctx.block_statements[st.as.return_stmt.first_value + ri];
                            if (vi >= ctx.nodes.size())
                                continue;
                            const auto &vn = ctx.nodes[vi];
                            if (vn.type == NodeType::TableConstructor) {
                                found = true;
                            } else if (vn.type == NodeType::CallExpression) {
                                uint32_t tg = vn.as.call_expr.target;
                                if (tg < ctx.nodes.size() && ctx.nodes[tg].type == NodeType::Identifier
                                    && std::string_view(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length) == "setmetatable")
                                    found = true;
                                else if (tg < ctx.nodes.size() && ctx.nodes[tg].type == NodeType::Identifier) {
                                    std::string_view cn(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length);
                                    auto fit = func_name_node.find(cn);
                                    if (fit != func_name_node.end() && guard_returns_table(fit->second))
                                        found = true;
                                }
                            } else if (vn.type == NodeType::Identifier) {
                                std::string_view rn(vn.as.ident.name, vn.as.ident.length);
                                if (guard_table_locals.count(rn))
                                    found = true;
                            }
                        }
                    } else if (st.type == NodeType::IfStatement) {
                        scan_ret(st.as.if_stmt.then_block);
                        uint32_t eb = st.as.if_stmt.else_block;
                        while (eb != 0xFFFFFFFF && eb < ctx.nodes.size() && ctx.nodes[eb].type == NodeType::IfStatement) {
                            scan_ret(ctx.nodes[eb].as.if_stmt.then_block);
                            eb = ctx.nodes[eb].as.if_stmt.else_block;
                        }
                        if (eb != 0xFFFFFFFF)
                            scan_ret(eb);
                    } else if (st.type == NodeType::DoStatement) {
                        scan_ret(st.as.do_stmt.body_block);
                    } else if (st.type == NodeType::WhileStatement) {
                        scan_ret(st.as.while_stmt.body_block);
                    } else if (st.type == NodeType::RepeatStatement) {
                        scan_ret(st.as.repeat_stmt.body_block);
                    } else if (st.type == NodeType::ForStatement) {
                        scan_ret(st.as.for_stmt.body_block);
                    } else if (st.type == NodeType::GenericForStatement) {
                        scan_ret(st.as.generic_for.body_block);
                    }
                }
            };
            scan_ret(ctx.nodes[fdef].as.func_def.body_block);
            guard_table_returns[fdef] = found;
            return found;
        };
        std::function<bool(uint32_t)> guard_call_risky = [&](uint32_t ci) -> bool {
            if (ci >= ctx.nodes.size() || ctx.nodes[ci].type != NodeType::CallExpression)
                return false;
            uint32_t tg = ctx.nodes[ci].as.call_expr.target;
            if (tg >= ctx.nodes.size() || ctx.nodes[tg].type != NodeType::Identifier)
                return true;
            std::string_view cn(ctx.nodes[tg].as.ident.name, ctx.nodes[tg].as.ident.length);
            auto fit = func_name_node.find(cn);
            if (fit != func_name_node.end() && guard_returns_table(fit->second))
                return true;
            for (uint32_t ai = 0; ai < ctx.nodes[ci].as.call_expr.arg_count; ++ai) {
                uint32_t av = ctx.block_statements[ctx.nodes[ci].as.call_expr.first_arg + ai];
                if (av < ctx.nodes.size() && ctx.nodes[av].type == NodeType::TableConstructor)
                    return true;
                if (guard_call_risky(av))
                    return true;
            }
            return false;
        };
        auto guard_local_risky = [&](std::string_view nm, uint32_t owner_fd, uint32_t arg_idx) -> bool {
            if (nm.empty())
                return true;
            if (guard_table_locals.count(nm))
                return true;
            auto pit = arith_owner_params.find(owner_fd);
            if (pit != arith_owner_params.end() && pit->second.count(nm))
                return true;
            if (numeric_loop_var_uses.count(arg_idx))
                return false;
            uint32_t init = 0xFFFFFFFF;
            for (const auto &nd : ctx.nodes) {
                if (nd.type != NodeType::LocalDecl)
                    continue;
                for (uint32_t i = 0; i < nd.as.local_decl.ident_count && i < nd.as.local_decl.value_count; ++i) {
                    uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident + i];
                    if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier)
                        continue;
                    if (std::string_view(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length) == nm) {
                        init = ctx.block_statements[nd.as.local_decl.first_value + i];
                        break;
                    }
                }
                if (init != 0xFFFFFFFF)
                    break;
            }
            if (init == 0xFFFFFFFF)
                return true;
            if (state.reassigned_vars.count(std::string_view(nm)))
                return true;
            if (ctx.nodes[init].type == NodeType::TableConstructor)
                return true;
            if (guard_call_risky(init))
                return true;
            if (!yields_number(ctx, state, init, &known_numbers))
                return true;
            return false;
        };
        bool guarded = true;
        for (int round = 0; round < 64 && guarded; ++round) {
            guarded = false;
            rebuild_return_proofs();

            for (auto &kv : state.param_numbers) {
                if (kv.second.empty() || def_to_name.count(kv.first))
                    continue;
                                for (const auto &nm : kv.second)
                    blocked_params.insert({ kv.first, nm });
                kv.second.clear();
                guarded = true;
            }

            for (uint32_t c_idx = 0; c_idx < ctx.nodes.size(); ++c_idx) {
                const auto &call_nd = ctx.nodes[c_idx];
                if (call_nd.type != NodeType::CallExpression)
                    continue;
                uint32_t tgt = call_nd.as.call_expr.target;
                if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier)
                    continue;
                std::string_view callee(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
                auto fit = func_name_node.find(callee);
                if (fit == func_name_node.end())
                    continue;
                auto pit = state.param_numbers.find(fit->second);
                if (pit == state.param_numbers.end() || pit->second.empty())
                    continue;
                const auto &fn = ctx.nodes[fit->second].as.func_def;

                std::set<std::string_view> owner_params;
                uint32_t owner = owner_of_node(state, c_idx);
                if (owner != 0xFFFFFFFF) {
                    auto opit = state.param_numbers.find(owner);
                    if (opit != state.param_numbers.end())
                        owner_params.insert(opit->second.begin(), opit->second.end());
                }

                for (uint32_t p = 0; p < fn.param_count; ++p) {
                    uint32_t p_idx = ctx.block_statements[fn.first_param + p];
                    if (p_idx >= ctx.nodes.size() || ctx.nodes[p_idx].type != NodeType::Identifier)
                        continue;
                    std::string pname(ctx.nodes[p_idx].as.ident.name, ctx.nodes[p_idx].as.ident.length);
                    if (!pit->second.count(pname))
                        continue;
                    bool proven = false;
                    if (p < call_nd.as.call_expr.arg_count) {
                        uint32_t a_idx = ctx.block_statements[call_nd.as.call_expr.first_arg + p];
                        proven = yields_number(ctx, state, a_idx, &known_numbers, std::string_view(), &owner_params);
                    }
                    if (!proven && p < call_nd.as.call_expr.arg_count) {
                        uint32_t ai = ctx.block_statements[call_nd.as.call_expr.first_arg + p];
                        if (ai < ctx.nodes.size()
                            && (ctx.nodes[ai].type == NodeType::BinaryOp || ctx.nodes[ai].type == NodeType::UnaryOp))
                            proven = arith_arg_ok(ai, owner);
                        if (!proven && ai < ctx.nodes.size() && ctx.nodes[ai].type == NodeType::Identifier)
                            proven = !guard_local_risky(
                                std::string_view(ctx.nodes[ai].as.ident.name, ctx.nodes[ai].as.ident.length), owner, ai);
                    }
                    if (!proven) {
                        pit->second.erase(pname);
                        blocked_params.insert({ fit->second, pname });
                        guarded = true;
                    }
                }
            }
        }
        if (guarded) {
            for (auto &kv : state.param_numbers)
                kv.second.clear();
            for (auto &kv : state.func_param_native)
                std::fill(kv.second.begin(), kv.second.end(), false);
            state.native_return_funcs.clear();
            state.func_param_body.clear();
        }
    }
    state.native_numbers.clear();
    for (auto name : known_numbers) {
        if (disqualified.find(name) == disqualified.end() && param_names.find(name) == param_names.end()) {
            state.native_numbers.push_back(name);
        }
    }


    {
        for (const auto &fdef : sk.func_defs) {
            if (ctx.nodes[fdef.second].as.func_def.is_vararg)
                continue;
            auto it = state.func_param_body.find(fdef.first);
            if (it == state.func_param_body.end() || state.native_return_funcs.count(fdef.first) == 0)
                continue;
            bool all = true;
            for (bool p : it->second) {
                if (!p) {
                    all = false;
                    break;
                }
            }
            if (all)
                state.fast_body_funcs.insert(fdef.first);
        }

        for (uint32_t n_idx = 0; n_idx < ctx.nodes.size(); ++n_idx) {
            const auto &node = ctx.nodes[n_idx];
            if (node.type != NodeType::CallExpression)
                continue;
            uint32_t tgt = node.as.call_expr.target;
            if (ctx.nodes[tgt].type != NodeType::Identifier || ctx.nodes[tgt].as.ident.is_global)
                continue;
            std::string_view fname(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            if (state.fast_body_funcs.count(fname) == 0)
                continue;

            uint32_t owner_idx = 0xFFFFFFFF;
            std::string_view owner = sk.call_to_func.count(n_idx) ? sk.call_to_func[n_idx] : std::string_view();
            if (!owner.empty()) {
                for (const auto &fd : sk.func_defs) {
                    if (fd.first == owner) {
                        owner_idx = fd.second;
                        break;
                    }
                }
            }
            std::set<std::string_view> owner_params;
            if (owner_idx != 0xFFFFFFFF) {
                auto pit = state.param_numbers.find(owner_idx);
                if (pit != state.param_numbers.end())
                    owner_params.insert(pit->second.begin(), pit->second.end());
            }
            const std::set<std::string_view> *params = owner_idx != 0xFFFFFFFF ? &owner_params : nullptr;

            bool ok = node.as.call_expr.arg_count >= state.func_param_counts[fname];
            if (ok && owner_idx != 0xFFFFFFFF) {
                const auto &ofn = ctx.nodes[owner_idx];
                if (ofn.type == NodeType::FunctionDef && ofn.as.func_def.is_vararg)
                    ok = false;
            }
            for (uint32_t a = 0; ok && a < node.as.call_expr.arg_count; ++a) {
                uint32_t arg_idx = ctx.block_statements[node.as.call_expr.first_arg + a];
                if (!yields_number(ctx, state, arg_idx, &known_numbers, owner, params))
                    ok = false;
            }
            if (ok)
                state.fast_call_sites.insert(n_idx);
            else
                state.slow_call_funcs.insert(fname);
        }
    }
}

//------------------ pass_int_returns_masks: integer-returning functions and int-preserving masks
void pass_int_returns_masks(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    auto &func_defs = sk.func_defs;

    {
        std::function<bool(uint32_t, std::set<std::string_view> &)> walk_for_int_returns
            = [&](uint32_t bi, std::set<std::string_view> &loop_vars) -> bool {
            if (bi == 0xFFFFFFFF || bi >= ctx.nodes.size())
                return true;
            const auto &b = ctx.nodes[bi];
            if (b.type != NodeType::Block)
                return true;
            for (uint32_t j = 0; j < b.as.block.count; ++j) {
                uint32_t si = ctx.block_statements[b.as.block.first_statement + j];
                if (si >= ctx.nodes.size())
                    continue;
                const auto &st = ctx.nodes[si];
                if (st.type == NodeType::ReturnStatement) {
                    if (st.as.return_stmt.value_count != 1)
                        return false;
                    uint32_t vi = ctx.block_statements[st.as.return_stmt.first_value];
                    if (vi == 0xFFFFFFFF || vi >= ctx.nodes.size())
                        return false;
                    const auto &v = ctx.nodes[vi];
                    if (v.type == NodeType::Integer)
                        continue;
                    if (v.type == NodeType::Identifier) {
                        std::string_view n(v.as.ident.name, v.as.ident.length);
                        if (state.native_integers.count(std::string(n))) {
                            uint32_t ret_owner = owner_of_node(state, si);
                            bool poisoned = false;
                            for (uint32_t k = 0; k < ctx.nodes.size() && !poisoned; ++k) {
                                const auto &dn = ctx.nodes[k];
                                if (dn.type != NodeType::LocalDecl)
                                    continue;
                                if (owner_of_node(state, k) != ret_owner)
                                    continue;
                                for (uint32_t ii = 0; ii < dn.as.local_decl.ident_count; ++ii) {
                                    uint32_t idi = ctx.block_statements[dn.as.local_decl.first_ident + ii];
                                    if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier)
                                        continue;
                                    std::string_view iname(
                                        ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
                                    if (iname != n)
                                        continue;
                                    uint32_t viu = (ii < dn.as.local_decl.value_count)
                                        ? ctx.block_statements[dn.as.local_decl.first_value + ii]
                                        : 0xFFFFFFFF;
                                    if (viu == 0xFFFFFFFF || !is_purely_integer_expr(ctx, state, viu))
                                        poisoned = true;
                                }
                            }
                            if (!poisoned)
                                continue;
                        }
                        if (loop_vars.count(n))
                            continue;
                    }
                    return false;
                }
                if (st.type == NodeType::Block) {
                    if (!walk_for_int_returns(si, loop_vars))
                        return false;
                } else if (st.type == NodeType::IfStatement) {
                    if (!walk_for_int_returns(st.as.if_stmt.then_block, loop_vars))
                        return false;
                    if (st.as.if_stmt.else_block != 0xFFFFFFFF
                        && !walk_for_int_returns(st.as.if_stmt.else_block, loop_vars))
                        return false;
                } else if (st.type == NodeType::WhileStatement) {
                    if (!walk_for_int_returns(st.as.while_stmt.body_block, loop_vars))
                        return false;
                } else if (st.type == NodeType::RepeatStatement) {
                    if (!walk_for_int_returns(st.as.repeat_stmt.body_block, loop_vars))
                        return false;
                } else if (st.type == NodeType::DoStatement) {
                    if (!walk_for_int_returns(st.as.do_stmt.body_block, loop_vars))
                        return false;
                } else if (st.type == NodeType::ForStatement) {
                    std::string_view tracked_name;
                    if (st.as.for_stmt.var_ident < ctx.nodes.size() && st.as.for_stmt.start_expr < ctx.nodes.size()
                        && ctx.nodes[st.as.for_stmt.start_expr].type == NodeType::Integer
                        && ctx.nodes[st.as.for_stmt.var_ident].type == NodeType::Identifier) {
                        tracked_name = std::string_view(ctx.nodes[st.as.for_stmt.var_ident].as.ident.name,
                            ctx.nodes[st.as.for_stmt.var_ident].as.ident.length);
                        if (!tracked_name.empty())
                            loop_vars.insert(tracked_name);
                    }
                    bool ok = walk_for_int_returns(st.as.for_stmt.body_block, loop_vars);
                    if (!tracked_name.empty())
                        loop_vars.erase(tracked_name);
                    if (!ok)
                        return false;
                } else if (st.type == NodeType::GenericForStatement) {
                    if (!walk_for_int_returns(st.as.generic_for.body_block, loop_vars))
                        return false;
                }
            }
            return true;
        };
        std::unordered_map<uint32_t, std::string_view> func_name_map;
        func_name_map.reserve(ctx.nodes.size());
        for (uint32_t j = 0; j < ctx.nodes.size(); ++j) {
            const auto &ln = ctx.nodes[j];
            uint32_t fv = 0xFFFFFFFF, fi = 0xFFFFFFFF;
            if (ln.type == NodeType::LocalDecl && ln.as.local_decl.value_count == 1) {
                fv = ctx.block_statements[ln.as.local_decl.first_value];
                fi = ctx.block_statements[ln.as.local_decl.first_ident];
            } else if (ln.type == NodeType::Assignment && ln.as.assign.value_count == 1) {
                fv = ctx.block_statements[ln.as.assign.first_value];
                fi = ctx.block_statements[ln.as.assign.first_target];
            } else
                continue;
            if (fv >= ctx.nodes.size() || fi >= ctx.nodes.size())
                continue;
            if (ctx.nodes[fv].type != NodeType::FunctionDef)
                continue;
            if (ctx.nodes[fi].type != NodeType::Identifier)
                continue;
            if (ctx.nodes[fi].as.ident.is_global)
                continue;
            std::string_view nm(ctx.nodes[fi].as.ident.name, ctx.nodes[fi].as.ident.length);
            func_name_map.emplace(fv, nm);
        }

        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            const auto &nd = ctx.nodes[i];
            if (nd.type != NodeType::FunctionDef)
                continue;
            if (nd.as.func_def.body_block == 0xFFFFFFFF)
                continue;
            std::set<std::string_view> loop_vars;
            if (!walk_for_int_returns(nd.as.func_def.body_block, loop_vars))
                continue;
            auto it = func_name_map.find(i);
            if (it != func_name_map.end())
                state.int_returning_funcs.insert(it->second);
        }

        //------------------ int_preserving_masks: per fast-eligible function, which params keep their int flag

        {
            auto param_ident = [&](uint32_t fdef_idx, size_t p) -> uint32_t {
                const auto &fn = ctx.nodes[fdef_idx].as.func_def;
                if (p >= fn.param_count)
                    return 0xFFFFFFFF;
                return ctx.block_statements[fn.first_param + p];
            };

            struct Req {
                uint32_t mask;
                bool possible;
            };

            auto arg_req_for = [&](auto &&self, uint32_t fdef_idx, const std::string_view fname,
                                   std::map<std::string_view, uint32_t> &masks, uint32_t arg_idx,
                                   std::set<uint32_t> &visited) -> Req {
                if (arg_idx == 0xFFFFFFFF || arg_idx >= ctx.nodes.size())
                    return { 0u, false };
                const auto &an = ctx.nodes[arg_idx];
                if (an.type == NodeType::ParenExpression)
                    return self(self, fdef_idx, fname, masks, an.as.paren_expr.expr, visited);
                if (an.type == NodeType::Integer)
                    return { 0u, true };
                if (an.type == NodeType::Number)
                    return { 0u, false };
                if (an.type == NodeType::Identifier && !an.as.ident.is_global) {
                    std::string_view nm(an.as.ident.name, an.as.ident.length);
                    const auto &fn = ctx.nodes[fdef_idx].as.func_def;
                    for (size_t p = 0; p < fn.param_count; ++p) {
                        uint32_t pi = param_ident(fdef_idx, p);
                        if (pi != 0xFFFFFFFF
                            && std::string_view(ctx.nodes[pi].as.ident.name, ctx.nodes[pi].as.ident.length) == nm)
                            return { (1u << p), true };
                    }
                    if (clx::is_purely_integer_expr(ctx, state, arg_idx))
                        return { 0u, true };
                    return { 0u, false };
                }
                if (an.type == NodeType::BinaryOp) {
                    int bop = an.as.bin_op.op;
                    bool int_op = (bop >= static_cast<int>(BinaryOp::Add) && bop <= static_cast<int>(BinaryOp::Mul))
                        || bop == static_cast<int>(BinaryOp::FloorDiv) || bop == static_cast<int>(BinaryOp::Mod);
                    if (!int_op)
                        return { 0u, false };
                    Req l = self(self, fdef_idx, fname, masks, an.as.bin_op.left, visited);
                    Req r = self(self, fdef_idx, fname, masks, an.as.bin_op.right, visited);
                    if (!l.possible || !r.possible)
                        return { 0u, false };
                    return { l.mask | r.mask, true };
                }
                if (an.type == NodeType::UnaryOp && an.as.unary_op.op == static_cast<int>(UnaryOp::Minus))
                    return self(self, fdef_idx, fname, masks, an.as.unary_op.expr, visited);
                if (an.type == NodeType::CallExpression) {
                    uint32_t tgt = an.as.call_expr.target;
                    if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier
                        || ctx.nodes[tgt].as.ident.is_global)
                        return { 0u, false };
                    std::string_view callee(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
                    std::string_view mask_owner;
                    uint32_t cm;
                    if (callee == fname) {
                        mask_owner = fname;
                        cm = masks.count(fname) ? masks.at(fname) : 0u;
                    } else if (masks.count(callee)) {
                        mask_owner = callee;
                        cm = masks.at(callee);
                    } else {
                        return { 0u, false };
                    }
                    if (!visited.insert(arg_idx).second)
                        return { 0u, false };
                    Req result = { 0u, true };
                    for (size_t p = 0; p < state.func_param_counts[mask_owner]; ++p) {
                        if (!(cm & (1u << p)))
                            continue;
                        uint32_t ai = (p < an.as.call_expr.arg_count)
                            ? ctx.block_statements[an.as.call_expr.first_arg + p]
                            : 0xFFFFFFFF;
                        Req ar = self(self, fdef_idx, fname, masks, ai, visited);
                        if (!ar.possible) {
                            result = { 0u, false };
                            break;
                        }
                        result.mask |= ar.mask;
                    }
                    visited.erase(arg_idx);
                    return result;
                }
                return { 0u, false };
            };
            for (const auto &fdef : func_defs) {
                const auto &fn = ctx.nodes[fdef.second].as.func_def;
                if (fn.param_count >= 32)
                    continue;
                if (!state.func_param_counts.count(fdef.first))
                    continue;
                const auto &pn = state.func_param_native;
                if (!pn.count(fdef.first))
                    continue;
                bool all_native = true;
                for (bool p : pn.at(fdef.first))
                    if (!p)
                        all_native = false;
                if (!all_native || pn.at(fdef.first).empty())
                    continue;
                uint32_t mask = (fn.param_count == 32) ? 0xFFFFFFFFu : ((1u << fn.param_count) - 1u);
                std::map<std::string_view, uint32_t> masks;
                masks[fdef.first] = mask;
                uint32_t cur = masks[fdef.first];
                bool impossible = false;
                int guard = 0;
                for (; guard < 64; ++guard) {
                    uint32_t acc = 0;
                    impossible = false;
                    std::function<bool(uint32_t, std::set<uint32_t> &)> walk
                        = [&](uint32_t bi, std::set<uint32_t> &visited) -> bool {
                        if (bi == 0xFFFFFFFF || bi >= ctx.nodes.size())
                            return true;
                        const auto &b = ctx.nodes[bi];
                        if (b.type != NodeType::Block)
                            return true;
                        for (uint32_t j = 0; j < b.as.block.count; ++j) {
                            uint32_t si = ctx.block_statements[b.as.block.first_statement + j];
                            if (si >= ctx.nodes.size())
                                continue;
                            const auto &st = ctx.nodes[si];
                            if (st.type == NodeType::ReturnStatement) {
                                if (st.as.return_stmt.value_count != 1)
                                    return false;
                                uint32_t vi = ctx.block_statements[st.as.return_stmt.first_value];
                                Req r = arg_req_for(arg_req_for, fdef.second, fdef.first, masks, vi, visited);
                                if (!r.possible) {
                                    impossible = true;
                                    return false;
                                }
                                acc |= r.mask;
                                continue;
                            }
                            if (st.type == NodeType::Block) {
                                if (!walk(si, visited))
                                    return false;
                            } else if (st.type == NodeType::IfStatement) {
                                if (!walk(st.as.if_stmt.then_block, visited))
                                    return false;
                                if (st.as.if_stmt.else_block != 0xFFFFFFFF && !walk(st.as.if_stmt.else_block, visited))
                                    return false;
                            } else if (st.type == NodeType::WhileStatement) {
                                if (!walk(st.as.while_stmt.body_block, visited))
                                    return false;
                            } else if (st.type == NodeType::RepeatStatement) {
                                if (!walk(st.as.repeat_stmt.body_block, visited))
                                    return false;
                            } else if (st.type == NodeType::DoStatement) {
                                if (!walk(st.as.do_stmt.body_block, visited))
                                    return false;
                            } else if (st.type == NodeType::ForStatement) {
                                if (!walk(st.as.for_stmt.body_block, visited))
                                    return false;
                            } else if (st.type == NodeType::GenericForStatement) {
                                if (!walk(st.as.generic_for.body_block, visited))
                                    return false;
                            }
                        }
                        return true;
                    };
                    std::set<uint32_t> visited;
                    walk(fn.body_block, visited);
                    if (impossible)
                        break;
                    if (acc == cur)
                        break;
                    cur = acc;
                    masks[fdef.first] = cur;
                }
                if (guard < 64 && !impossible && cur != 0)
                    state.int_preserving_masks[fdef.first] = cur;
            }
        }
        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            const auto &nd = ctx.nodes[i];
            if (nd.type != NodeType::LocalDecl)
                continue;
            if (nd.as.local_decl.ident_count != 1 || nd.as.local_decl.value_count != 1)
                continue;
            uint32_t fi = ctx.block_statements[nd.as.local_decl.first_ident];
            uint32_t fv = ctx.block_statements[nd.as.local_decl.first_value];
            if (fi >= ctx.nodes.size() || fv >= ctx.nodes.size())
                continue;
            if (ctx.nodes[fi].type != NodeType::Identifier)
                continue;
            if (ctx.nodes[fv].type != NodeType::CallExpression)
                continue;
            uint32_t tgt = ctx.nodes[fv].as.call_expr.target;
            if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier)
                continue;
            std::string_view fn(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            if (state.int_returning_funcs.count(fn)) {
                std::string ln(ctx.nodes[fi].as.ident.name, ctx.nodes[fi].as.ident.length);
                state.int_typed_locals.insert(ln);
            }
        }
    }
}

//------------------ nogc_is_expanding: true if a value expression can expand to multiple values
static bool nogc_is_expanding(const ASTContext &ctx, uint32_t node_idx) {
    uint32_t nidx = node_idx;
    while (nidx < ctx.nodes.size() && ctx.nodes[nidx].type == NodeType::ParenExpression)
        nidx = ctx.nodes[nidx].as.paren_expr.expr;
    if (nidx >= ctx.nodes.size())
        return false;
    return ctx.nodes[nidx].type == NodeType::CallExpression || ctx.nodes[nidx].type == NodeType::Vararg;
}

//------------------ nogc_rhs_ok: true if a value expression can only produce numbers, booleans or nil
static bool nogc_rhs_ok(const ASTContext &ctx, const AnalysisState &state, const std::set<std::string_view> &cands,
    uint32_t node_idx, int depth) {
    if (depth > 64 || node_idx == 0xFFFFFFFF || node_idx >= ctx.nodes.size())
        return false;
    const auto &n = ctx.nodes[node_idx];
    switch (n.type) {
    case NodeType::Number:
    case NodeType::Integer:
    case NodeType::TrueLiteral:
    case NodeType::FalseLiteral:
    case NodeType::NilLiteral:
        return true;
    case NodeType::ParenExpression:
        return nogc_rhs_ok(ctx, state, cands, n.as.paren_expr.expr, depth + 1);
    case NodeType::UnaryOp: {
        int op = n.as.unary_op.op;
        if (op == static_cast<int>(UnaryOp::Not))
            return true;
        return nogc_rhs_ok(ctx, state, cands, n.as.unary_op.expr, depth + 1);
    }
    case NodeType::BinaryOp: {
        int op = n.as.bin_op.op;
        if (op == static_cast<int>(BinaryOp::Concat))
            return false;
        if (op == static_cast<int>(BinaryOp::Eq) || op == static_cast<int>(BinaryOp::Ne)
            || op == static_cast<int>(BinaryOp::Lt) || op == static_cast<int>(BinaryOp::Gt)
            || op == static_cast<int>(BinaryOp::Le) || op == static_cast<int>(BinaryOp::Ge))
            return true;
        return nogc_rhs_ok(ctx, state, cands, n.as.bin_op.left, depth + 1)
            && nogc_rhs_ok(ctx, state, cands, n.as.bin_op.right, depth + 1);
    }
    case NodeType::TableAccess:
        return yields_number(ctx, state, node_idx, nullptr, "", nullptr);
    case NodeType::CallExpression: {
        uint32_t tgt = n.as.call_expr.target;
        if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier
            && !ctx.nodes[tgt].as.ident.is_global) {
            std::string_view fname(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
            if (state.native_return_funcs.count(fname) || state.int_returning_funcs.count(fname))
                return true;
            if (state.numeric_builtin_aliases.count(std::string(fname)))
                return true;
        }
        return false;
    }
    case NodeType::Identifier: {
        if (n.as.ident.is_global)
            return false;
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        if (cands.count(nm))
            return true;
        if (std::find(state.native_numbers.begin(), state.native_numbers.end(), nm) != state.native_numbers.end())
            return true;
        if (state.int_typed_locals.count(std::string(nm)))
            return true;
        if (state.native_integers.count(std::string(nm)))
            return true;
        return state.for_counter_names.count(nm) > 0;
    }
    default:
        return false;
    }
}

//------------------ pass_nogc_locals: block locals proven to never hold a GC-managed value, so their frame slot is skipped
void pass_nogc_locals(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node) {
    (void)root_node;
    (void)sk;
    std::map<uint32_t, std::set<std::string_view>> cands;
    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        const auto &nd = ctx.nodes[i];
        if (nd.type != NodeType::LocalDecl)
            continue;
        uint32_t owner = owner_of_node(state, i);
        for (uint32_t k = 0; k < nd.as.local_decl.ident_count; ++k) {
            uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident + k];
            if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier)
                continue;
            if (ctx.nodes[idi].as.ident.is_captured)
                continue;
            cands[owner].emplace(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
        }
    }
    if (cands.empty())
        return;
    auto paired_rhs = [&](const auto &stmt, uint32_t first_v, uint32_t v_count, uint32_t ti) -> uint32_t {
        (void)stmt;
        if (v_count == 0)
            return 0xFFFFFFFF;
        if (ti < v_count - 1)
            return ctx.block_statements[first_v + ti];
        if (ti == v_count - 1)
            return ctx.block_statements[first_v + ti];
        uint32_t last = ctx.block_statements[first_v + v_count - 1];
        if (nogc_is_expanding(ctx, last))
            return last;
        return 0xFFFFFFFF;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
            const auto &nd = ctx.nodes[i];
            uint32_t t_count = 0, first_t = 0, v_count = 0, first_v = 0;
            bool is_decl = nd.type == NodeType::LocalDecl;
            if (is_decl) {
                t_count = nd.as.local_decl.ident_count;
                first_t = nd.as.local_decl.first_ident;
                v_count = nd.as.local_decl.value_count;
                first_v = nd.as.local_decl.first_value;
            } else if (nd.type == NodeType::Assignment) {
                t_count = nd.as.assign.target_count;
                first_t = nd.as.assign.first_target;
                v_count = nd.as.assign.value_count;
                first_v = nd.as.assign.first_value;
            } else {
                continue;
            }
            uint32_t owner = owner_of_node(state, i);
            auto cit = cands.find(owner);
            if (cit == cands.end() || cit->second.empty())
                continue;
            std::set<std::string_view> exclude;
            if (is_decl) {
                for (uint32_t k = 0; k < t_count; ++k) {
                    uint32_t idi = ctx.block_statements[first_t + k];
                    if (idi < ctx.nodes.size() && ctx.nodes[idi].type == NodeType::Identifier
                        && !ctx.nodes[idi].as.ident.is_global)
                        exclude.emplace(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length);
                }
            }
            for (uint32_t ti = 0; ti < t_count; ++ti) {
                uint32_t tgt = ctx.block_statements[first_t + ti];
                if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier)
                    continue;
                if (ctx.nodes[tgt].as.ident.is_global)
                    continue;
                std::string_view tn(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length);
                if (cit->second.count(tn) == 0)
                    continue;
                uint32_t rhs = paired_rhs(nd, first_v, v_count, ti);
                bool ok;
                if (rhs == 0xFFFFFFFF) {
                    ok = true;
                } else if (is_decl) {
                    std::set<std::string_view> scoped = cit->second;
                    for (const auto &e : exclude)
                        scoped.erase(e);
                    ok = nogc_rhs_ok(ctx, state, scoped, rhs, 0);
                } else {
                    ok = nogc_rhs_ok(ctx, state, cit->second, rhs, 0);
                }
                if (!ok) {
                    cit->second.erase(tn);
                    changed = true;
                }
            }
        }
    }
    for (const auto &kv : cands) {
        for (const auto &nm : kv.second)
            state.nogc_locals.emplace(kv.first, nm);
    }
}

}
