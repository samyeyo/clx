// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  assignments.cpp · Declarations & assigns   │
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

//------------------ CodeEmitter::hoisted_table_ptr (see codegen.h)
std::string CodeEmitter::hoisted_table_ptr(uint32_t table_idx) {
    if (table_idx >= ctx.nodes.size() || ctx.nodes[table_idx].type != NodeType::Identifier
        || ctx.nodes[table_idx].as.ident.is_global)
        return "";
    std::string_view nm(ctx.nodes[table_idx].as.ident.name, ctx.nodes[table_idx].as.ident.length);
    auto it = state.hoisted_tables.find(nm);
    return it == state.hoisted_tables.end() ? std::string() : it->second;
}

//------------------ CodeEmitter::local_root_snapshot_ok: cached per-local verdict on snapshot-slot rooting (see scan_own).
bool CodeEmitter::local_root_snapshot_ok(std::string_view lua_name) {
    auto key = std::make_pair(state.current_func_body, lua_name);
    auto it = state.register_friendly_locals.find(key);
    if (it != state.register_friendly_locals.end())
        return it->second;
    bool ok = local_register_friendly(ctx, state, state.current_func_body, lua_name);
    state.register_friendly_locals[key] = ok;
    return ok;
}

//------------------ CodeEmitter::frame_root_exempt (see codegen.h)
bool CodeEmitter::frame_root_exempt(std::string_view name) {
    return state.nogc_locals.count({ owner_of_node(state, state.current_func_body), name }) > 0;
}

//------------------ CodeEmitter::emit_local_root (see codegen.h)
void CodeEmitter::emit_local_root(std::string_view name) {
    if (frame_root_exempt(name))
        return;
    if (state.reassigned_vars.count(name) == 0 && local_root_snapshot_ok(name)) {
        out << "clx::LValue _rs_" << name << " = l_" << name << ";\n";
        out << "_fr.push(_rs_" << name << ");\n";
        return;
    }
    out << "_fr.push(l_" << name << ");\n";
}

//------------------ CodeEmitter::emit_param_root (see codegen.h)
void CodeEmitter::emit_param_root(std::string_view lua_name, std::string_view cpp_name) {
    if (state.assigned_targets.count(lua_name) == 0 && local_root_snapshot_ok(lua_name)) {
        out << "clx::LValue _rs_" << cpp_name << " = l_" << cpp_name << ";\n";
        out << "_fr.push(_rs_" << cpp_name << ");\n";
        return;
    }
    out << "_fr.push(l_" << cpp_name << ");\n";
}

//------------------ type_tag_uses_ok: every use of a type() local is an equality test against a type name
static bool type_tag_uses_ok(const ASTContext &ctx, uint32_t idx, std::string_view name) {
    if (idx == 0xFFFFFFFF || idx >= ctx.nodes.size())
        return true;
    const auto &n = ctx.nodes[idx];
    auto ident_is = [&](uint32_t i) -> bool {
        if (i >= ctx.nodes.size() || ctx.nodes[i].type != NodeType::Identifier)
            return false;
        const auto &id = ctx.nodes[i].as.ident;
        return !id.is_global && !id.is_captured && std::string_view(id.name, id.length) == name;
    };
    auto literal_is_type = [&](uint32_t i) -> bool {
        if (i >= ctx.nodes.size() || ctx.nodes[i].type != NodeType::String)
            return false;
        return type_tag_mask(std::string_view(ctx.nodes[i].as.string.text, ctx.nodes[i].as.string.length)) != 0;
    };
    auto recurse = [&](uint32_t i) { return type_tag_uses_ok(ctx, i, name); };
    auto walk_list = [&](uint32_t first, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            if (!recurse(ctx.block_statements[first + i]))
                return false;
        }
        return true;
    };

    switch (n.type) {
    case NodeType::Identifier: {
        std::string_view nm(n.as.ident.name, n.as.ident.length);
        return nm != name || n.as.ident.is_global;
    }
    case NodeType::Number:
    case NodeType::Integer:
    case NodeType::String:
    case NodeType::TrueLiteral:
    case NodeType::FalseLiteral:
    case NodeType::NilLiteral:
    case NodeType::LabelStatement:
    case NodeType::GotoStatement:
    case NodeType::BreakStatement:
    case NodeType::Vararg:
        return true;
    case NodeType::FunctionDef:
        return false;
    case NodeType::Block:
        return walk_list(n.as.block.first_statement, n.as.block.count);
    case NodeType::CallExpression:
        return recurse(n.as.call_expr.target) && walk_list(n.as.call_expr.first_arg, n.as.call_expr.arg_count);
    case NodeType::IntrinsicCall:
        return walk_list(n.as.intrinsic_call.first_arg, n.as.intrinsic_call.arg_count);
    case NodeType::GenericForStatement: {
        for (uint32_t i = 0; i < n.as.generic_for.var_count; ++i) {
            if (ident_is(ctx.block_statements[n.as.generic_for.first_var + i]))
                return false;
        }
        return walk_list(n.as.generic_for.first_iter, n.as.generic_for.iter_count)
            && recurse(n.as.generic_for.body_block);
    }
    case NodeType::TableAccess:
        return recurse(n.as.table_access.table) && recurse(n.as.table_access.key);
    case NodeType::BinaryOp: {
        int op = n.as.bin_op.op;
        if (op == static_cast<int>(BinaryOp::Eq) || op == static_cast<int>(BinaryOp::Ne)) {
            uint32_t l = unwrap_parens(ctx, n.as.bin_op.left);
            uint32_t r = unwrap_parens(ctx, n.as.bin_op.right);
            if ((ident_is(l) && literal_is_type(r)) || (ident_is(r) && literal_is_type(l)))
                return true;
        }
        return recurse(n.as.bin_op.left) && recurse(n.as.bin_op.right);
    }
    case NodeType::UnaryOp:
        return recurse(n.as.unary_op.expr);
    case NodeType::ParenExpression:
        return recurse(n.as.paren_expr.expr);
    case NodeType::LocalDecl:
        return walk_list(n.as.local_decl.first_value, n.as.local_decl.value_count);
    case NodeType::GlobalDeclStatement:
        return walk_list(n.as.global_decl.first_value, n.as.global_decl.value_count);
    case NodeType::Assignment:
        for (uint32_t i = 0; i < n.as.assign.target_count; ++i) {
            if (!recurse(ctx.block_statements[n.as.assign.first_target + i]))
                return false;
        }
        return walk_list(n.as.assign.first_value, n.as.assign.value_count);
    case NodeType::IfStatement:
        return recurse(n.as.if_stmt.condition) && recurse(n.as.if_stmt.then_block)
            && recurse(n.as.if_stmt.else_block);
    case NodeType::WhileStatement:
        return recurse(n.as.while_stmt.condition) && recurse(n.as.while_stmt.body_block);
    case NodeType::RepeatStatement:
        return recurse(n.as.repeat_stmt.body_block) && recurse(n.as.repeat_stmt.condition);
    case NodeType::ForStatement:
        return !ident_is(n.as.for_stmt.var_ident) && recurse(n.as.for_stmt.start_expr)
            && recurse(n.as.for_stmt.limit_expr)
            && (n.as.for_stmt.step_expr == 0xFFFFFFFF || recurse(n.as.for_stmt.step_expr))
            && recurse(n.as.for_stmt.body_block);
    case NodeType::DoStatement:
        return recurse(n.as.do_stmt.body_block);
    case NodeType::TableConstructor:
        return walk_list(n.as.table_cons.first_item, n.as.table_cons.count * 2);
    case NodeType::ReturnStatement:
        return walk_list(n.as.return_stmt.first_value, n.as.return_stmt.value_count);
    default:
        return false;
    }
}

//------------------ type_tag_local_ok: a local type() result can stay a ValueType tag for its whole lifetime
static bool type_tag_local_ok(
    const ASTContext &ctx, const AnalysisState &state, uint32_t decl_node, std::string_view name, uint32_t body_idx) {
    if (state.reassigned_vars.count(name) || state.string_builders.count(name) || state.hoisted_locals.count(name))
        return false;
    if (std::find(state.native_numbers.begin(), state.native_numbers.end(), name) != state.native_numbers.end())
        return false;
    if (state.struct_locals.find({ owner_of_node(state, decl_node), std::string(name) }) != state.struct_locals.end())
        return false;
    return type_tag_uses_ok(ctx, body_idx, name);
}

//------------------ emitAssignmentLike: dispatches GlobalDeclStatement, LocalDecl, and Assignment.
void CodeEmitter::emitAssignmentLike(const ASTNode &node, uint32_t node_idx) {
    if (node.type == NodeType::GlobalDeclStatement && node.as.global_decl.is_wildcard)
        return;
    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";

    bool is_local = (node.type == NodeType::LocalDecl);
    bool is_global = (node.type == NodeType::GlobalDeclStatement);
    size_t csnap_base = state.const_snapshot_cells.size();
    uint32_t t_count = is_local ? node.as.local_decl.ident_count
                                : (is_global ? node.as.global_decl.ident_count : node.as.assign.target_count);
    uint32_t v_count = is_local ? node.as.local_decl.value_count
                                : (is_global ? node.as.global_decl.value_count : node.as.assign.value_count);
    uint32_t first_t = is_local ? node.as.local_decl.first_ident
                                : (is_global ? node.as.global_decl.first_ident : node.as.assign.first_target);
    uint32_t first_v = is_local ? node.as.local_decl.first_value
                                : (is_global ? node.as.global_decl.first_value : node.as.assign.first_value);

    bool last_is_call = false;
    if (v_count > 0) {
        uint32_t last_v_idx = ctx.block_statements[first_v + v_count - 1];
        if (ctx.nodes[last_v_idx].type == NodeType::CallExpression || ctx.nodes[last_v_idx].type == NodeType::Vararg)
            last_is_call = true;
    }

    uint32_t tuple_fill_n = 0;
    if (last_is_call && !state.in_fast_function) {
        uint32_t last_v_idx = ctx.block_statements[first_v + v_count - 1];
        if (last_v_idx < ctx.nodes.size() && ctx.nodes[last_v_idx].type == NodeType::CallExpression) {
            const auto &ce = ctx.nodes[last_v_idx].as.call_expr;
            uint32_t tn = 0;
            if (multi_call_eligible(ce.target, ce.first_arg, ce.arg_count, tn) && t_count + 1 >= v_count
                && t_count - (v_count - 1) == tn) {
                tuple_fill_n = tn;
            }
        }
    }

    //------------------ single_adopt: one target fed by one trailing call, adopted by the shared runtime helper
    bool single_adopt = t_count == 1 && v_count == 1 && last_is_call && tuple_fill_n == 0
        && ctx.nodes[ctx.block_statements[first_v]].type == NodeType::CallExpression;
    //------------------ one plain local gets one value: no temporary root slot is needed because the value is stored (or its slot pushed) before any further allocation can run
    bool _plain_local_single = false;
    if (t_count == 1 && v_count == 1 && !is_global && (!last_is_call || single_adopt)) {
        uint32_t _pti = ctx.block_statements[first_t];
        if (_pti < ctx.nodes.size()) {
            const auto &_pnode = ctx.nodes[_pti];
            if (_pnode.type == NodeType::Identifier && !_pnode.as.ident.is_global && !_pnode.as.ident.is_captured
                && _pnode.as.ident.attr != clx::Attribute::Close) {
                std::string_view _pn(_pnode.as.ident.name, _pnode.as.ident.length);
                bool _pbox = false;
                bool _ploc = is_local || this->is_local(_pn, _pbox);
                if (_ploc && !_pbox && _pn != "_ENV" && !state.hoisted_locals.count(std::string(_pn)))
                    _plain_local_single = true;
            }
        }
    }

    if (is_local && t_count == 1 && v_count == 1) {
        uint32_t _dt = ctx.block_statements[first_t];
        uint32_t _dv = ctx.block_statements[first_v];
        if (_dt < ctx.nodes.size() && _dv < ctx.nodes.size() && ctx.nodes[_dt].type == NodeType::Identifier
            && !ctx.nodes[_dt].as.ident.is_global && !ctx.nodes[_dt].as.ident.is_captured
            && ctx.nodes[_dt].as.ident.attr != clx::Attribute::Close
            && ctx.nodes[_dv].type == NodeType::IntrinsicCall
            && strcmp(ctx.nodes[_dv].as.intrinsic_call.cname, "__clx_type") == 0
            && ctx.nodes[_dv].as.intrinsic_call.arg_count == 1) {
            std::string_view _tn(ctx.nodes[_dt].as.ident.name, ctx.nodes[_dt].as.ident.length);
            uint32_t _body = state.current_func_body != 0xFFFFFFFF ? state.current_func_body : node_idx;
            if (!name_shadows(_tn) && type_tag_local_ok(ctx, state, node_idx, _tn, _body)) {
                out << "clx::ValueType l_" << _tn << " = (";
                emit_node(ctx.block_statements[ctx.nodes[_dv].as.intrinsic_call.first_arg]);
                out << ").type;\n";
                locals.push_back({ _tn, false });
                locals.back().is_type_tag = true;
                return;
            }
        }
        if (_dt < ctx.nodes.size() && _dv < ctx.nodes.size() && ctx.nodes[_dt].type == NodeType::Identifier
            && !ctx.nodes[_dt].as.ident.is_global && ctx.nodes[_dv].type == NodeType::TableAccess) {
            const auto &_eta = ctx.nodes[_dv].as.table_access;
            std::string_view _ebn;
            if (_eta.table < ctx.nodes.size() && ctx.nodes[_eta.table].type == NodeType::Identifier)
                _ebn = std::string_view(ctx.nodes[_eta.table].as.ident.name, ctx.nodes[_eta.table].as.ident.length);
            uint32_t _eowner = owner_of_node(state, node_idx);
            std::string_view _edn(ctx.nodes[_dt].as.ident.name, ctx.nodes[_dt].as.ident.length);
            auto _ebit = state.struct_array_bindings.find({ _eowner, std::string(_ebn) });
            auto _eeit = state.struct_array_elems.find({ _eowner, std::string(_edn) });
            if (!_ebn.empty() && _ebit != state.struct_array_bindings.end()
                && _eeit != state.struct_array_elems.end()) {
                auto _eait = state.struct_arrays.find(_ebit->second);
                if (_eait != state.struct_arrays.end()) {
                    const StructArray &_esa = _eait->second;
                    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
                    out << _esa.shape_name << "* l_" << _edn << " = ([&]() -> " << _esa.shape_name << "* { ";
                    if (clx::is_purely_integer_expr(ctx, state, _eta.key)) {
                        out << "int64_t _k = static_cast<int64_t>(";
                        emit_native(_eta.key);
                        out << "); if ((static_cast<uint64_t>(_k) - 1) >= static_cast<uint64_t>(" << _esa.length
                            << ")) clx::throw_index_error(L, clx::LValue()); return &" << _esa.cpp_name
                            << "[static_cast<size_t>(_k) - 1]; })();\n";
                    } else {
                        out << "double _d = static_cast<double>(";
                        emit_native(_eta.key);
                        out << "); if (!(_d >= 1.0) || !(_d <= " << _esa.length
                            << ".0) || _d != std::floor(_d)) clx::throw_index_error(L, clx::LValue()); return &"
                            << _esa.cpp_name << "[static_cast<size_t>(_d) - 1]; })();\n";
                    }
                    locals.push_back({ _edn, false });
                    return;
                }
            }
        }
        if (_dt < ctx.nodes.size() && ctx.nodes[_dt].type == NodeType::Identifier && !ctx.nodes[_dt].as.ident.is_global
            && _dv < ctx.nodes.size() && ctx.nodes[_dv].type == NodeType::TableConstructor) {
            std::string_view _dn(ctx.nodes[_dt].as.ident.name, ctx.nodes[_dt].as.ident.length);
            auto _abit = state.struct_array_bindings.find({ owner_of_node(state, node_idx), std::string(_dn) });
            if (_abit != state.struct_array_bindings.end()) {
                auto _aait = state.struct_arrays.find(_abit->second);
                if (_aait != state.struct_arrays.end() && _aait->second.decl_node == node_idx) {
                    const StructArray &_sa = _aait->second;
                    const auto &_tcx = ctx.nodes[_dv].as.table_cons;
                    out << "#line " << node.line << " \"" << ctx.filename << "\"\n";
                    for (uint32_t _ei = 0; _ei < _sa.length && _ei < _tcx.count; ++_ei) {
                        uint32_t _ecall = ctx.block_statements[_tcx.first_item + _ei * 2 + 1];
                        if (_ecall >= ctx.nodes.size() || ctx.nodes[_ecall].type != NodeType::CallExpression)
                            continue;
                        const auto &_ece = ctx.nodes[_ecall].as.call_expr;
                        out << _sa.cpp_name << "[" << _ei << "] = " << _sa.shape_name << "{";
                        for (size_t _fi = 0; _fi < _sa.fields.size(); ++_fi) {
                            if (_fi)
                                out << ", ";
                            uint32_t _earg = ctx.block_statements[_ece.first_arg + _sa.field_param[_fi]];
                            out << (_sa.kinds[_fi] == FieldKind::Int ? "static_cast<int64_t>(" : "static_cast<double>(");
                            emit_native(_earg);
                            out << ")";
                        }
                        out << "};\n";
                    }
                }
            }
            auto _dsit = state.struct_locals.find({ owner_of_node(state, node_idx), std::string(_dn) });
            if (_dsit != state.struct_locals.end()) {
                const StructLocal &_sl = _dsit->second;
                auto _ssit = state.struct_shapes.find(struct_shape_key(_sl));
                if (_ssit != state.struct_shapes.end()) {
                    const auto &_tcx = ctx.nodes[_dv].as.table_cons;
                    out << _ssit->second.name << " l_" << _dn << "{";
                    bool _firsti = true;
                    for (size_t _k = 0; _k < _sl.fields.size() && !_sl.late[_k]; ++_k) {
                        uint32_t _vv = ctx.block_statements[_tcx.first_item + _k * 2 + 1];
                        if (!_firsti)
                            out << ", ";
                        _firsti = false;
                        if (_sl.kinds[_k] == FieldKind::Str) {
                            out << "&cstr_["
                                << state.string_pool_index.at(
                                       std::string_view(ctx.nodes[_vv].as.string.text, ctx.nodes[_vv].as.string.length))
                                << "]";
                        } else if (_sl.kinds[_k] == FieldKind::Int) {
                            out << "static_cast<int64_t>(";
                            emit_native(_vv);
                            out << ")";
                        } else {
                            out << "static_cast<double>(";
                            emit_native(_vv);
                            out << ")";
                        }
                    }
                    out << "};\n";
                    locals.push_back({ _dn, false });
                    return;
                }
            }
        }
    }

    bool is_single_native = false;
    std::string_view single_name;
    if (t_count == 1 && !last_is_call) {
        uint32_t t_idx = ctx.block_statements[first_t];
        if (ctx.nodes[t_idx].type == NodeType::Identifier && !ctx.nodes[t_idx].as.ident.is_global) {
            single_name = std::string_view(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
            //------------------ _ENV stays a boxed LValue: global access goes through it and a native slot cannot be indexed
            bool in_native = single_name != "_ENV"
                && std::find(state.native_numbers.begin(), state.native_numbers.end(), single_name)
                    != state.native_numbers.end();
            bool rhs_yields_number = (v_count > 0)
                ? yields_number(ctx, state, ctx.block_statements[first_v], nullptr, state.current_fast_func)
                : false;
            bool rhs_self_compound = false;
            if (!is_local && in_native && !rhs_yields_number && v_count > 0) {
                uint32_t rv = ctx.block_statements[first_v];
                if (ctx.nodes[rv].type == NodeType::BinaryOp) {
                    int bop0 = ctx.nodes[rv].as.bin_op.op;
                    if (bop0 == static_cast<int>(BinaryOp::Add) || bop0 == static_cast<int>(BinaryOp::Sub)) {
                        auto is_tgt0 = [&](uint32_t e) {
                            return ctx.nodes[e].type == NodeType::Identifier
                                && std::string_view(ctx.nodes[e].as.ident.name, ctx.nodes[e].as.ident.length)
                                == single_name;
                        };
                        rhs_self_compound
                            = is_tgt0(ctx.nodes[rv].as.bin_op.left) || is_tgt0(ctx.nodes[rv].as.bin_op.right);
                    }
                }
            }
            if (!ctx.nodes[t_idx].as.ident.is_captured && single_name != "_ENV") {
                if (is_local) {
                    if (in_native
                        || (rhs_yields_number
                            && !var_reassigned_non_number(
                                single_name, state.current_func_body, ctx.block_statements[first_v])))
                        is_single_native = true;
                } else {
                    if (in_native && (rhs_yields_number || rhs_self_compound))
                        is_single_native = true;
                }
            }
        }
    }

    if (is_single_native) {

        if (std::find(state.native_numbers.begin(), state.native_numbers.end(), single_name)
            == state.native_numbers.end())
            state.native_numbers.push_back(single_name);
        if (is_local) {
            bool init_is_int_single = v_count == 0
                || clx::is_purely_integer_expr(ctx, state, ctx.block_statements[first_v]);
            if (!init_is_int_single)
                state.native_integers.erase(std::string(single_name));
            bool is_int_single = init_is_int_single && state.native_integers.count(single_name) > 0;
            if (!is_int_single && v_count > 0) {
                uint32_t v_idx_single = ctx.block_statements[first_v];
                bool redecl_of_native = false;
                for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                    if (it->name == single_name) {
                        redecl_of_native = true;
                        break;
                    }
                }
                if (clx::is_purely_integer_expr(ctx, state, v_idx_single)
                    && !var_reassigned_non_int(single_name, state.current_func_body, v_idx_single)
                    && !redecl_of_native) {
                    is_int_single = true;
                    state.native_integers.insert(std::string(single_name));
                }
            }
            bool is_shadow_decl = false;
            for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                if (it->name == single_name) {
                    is_shadow_decl = true;
                    break;
                }
            }
            bool use_rhs_tmp = is_shadow_decl && (v_count > 0)
                && yields_number(ctx, state, ctx.block_statements[first_v], nullptr, state.current_fast_func);
            std::string rhs_flag_text;
            if (v_count > 0)
                rhs_flag_text = int_flag_expr(ctx.block_statements[first_v], 1);
            if (use_rhs_tmp) {
                out << "double _rhs_" << node_idx << " = ";
                emit_native(ctx.block_statements[first_v]);
                out << ";\n";
                out << "bool _rhsf_" << node_idx << " = (" << rhs_flag_text << ");\n";
                out << "int64_t _rhsi_" << node_idx << " = "
                    << int_shadow_expr(ctx.block_statements[first_v], "_rhsf_" + std::to_string(node_idx)) << ";\n";
            }
            if (!state.hoisted_locals.count(single_name)) {
                if (is_int_single) {
                    out << "int64_t l_" << single_name << ";\n";
                } else {
                    out << "double l_" << single_name << ";\n";
                    out << "bool _intf_l_" << single_name << " = false;\n";
                    out << "int64_t _ii_l_" << single_name << " = 0;\n";
                }
            }
            out << "l_" << single_name << " = ";
            if (use_rhs_tmp) {
                out << "_rhs_" << node_idx;
            } else if (v_count > 0) {
                uint32_t v_idx = ctx.block_statements[first_v];
                //------------------ an integer local takes the exact int64 form: the double view rounds past 2^53
                bool exact_int = false;
                std::string exact_v = is_int_single ? int_value_expr(v_idx, 1, &exact_int) : std::string();
                if (exact_int)
                    out << exact_v;
                else
                    emit_native(v_idx);
            } else
                out << "0.0";
            out << ";\n";
                        locals.push_back({ single_name, false });
            locals.back().is_native_int = is_int_single;
            if (!is_int_single) {
                locals.back().has_intf = true;
                locals.back().has_ii = true;
                if (v_count > 0) {
                    if (use_rhs_tmp) {
                        out << "_intf_l_" << single_name << " = _rhsf_" << node_idx << ";\n";
                        out << "_ii_l_" << single_name << " = _rhsi_" << node_idx << ";\n";
                    } else {
                        out << "_intf_l_" << single_name << " = (" << rhs_flag_text << ");\n";
                        out << "_ii_l_" << single_name << " = "
                            << int_shadow_expr(ctx.block_statements[first_v], "_intf_l_" + std::string(single_name)) << ";\n";
                    }
                } else {
                    out << "_intf_l_" << single_name << " = false;\n";
                    out << "_ii_l_" << single_name << " = 0;\n";
                }
            } else {
                locals.back().has_intf = false;
            }
        } else {
            bool is_boxed = false;
            bool is_loc = this->is_local(single_name, is_boxed);
            if (is_boxed) {
                out << "clx::upval_store(l_" << single_name << ", clx::LValue(static_cast<double>(";
                if (v_count > 0) {
                    uint32_t v_idx = ctx.block_statements[first_v];
                    emit_native(v_idx);
                } else
                    out << "0.0";
                out << ")));";
            } else {
                bool handled_compound = false;
                if (is_loc && v_count > 0) {
                    uint32_t v_idx0 = ctx.block_statements[first_v];
                    if (ctx.nodes[v_idx0].type == NodeType::BinaryOp) {
                        int bop = ctx.nodes[v_idx0].as.bin_op.op;
                        if (bop == static_cast<int>(BinaryOp::Add) || bop == static_cast<int>(BinaryOp::Sub)) {
                            uint32_t lft = ctx.nodes[v_idx0].as.bin_op.left;
                            uint32_t rgt = ctx.nodes[v_idx0].as.bin_op.right;
                            auto is_self = [&](uint32_t e) {
                                return ctx.nodes[e].type == NodeType::Identifier
                                    && std::string_view(ctx.nodes[e].as.ident.name, ctx.nodes[e].as.ident.length)
                                    == single_name
                                    && yields_number(ctx, state, e, nullptr, state.current_fast_func);
                            };
                            bool l_self = is_self(lft);
                            bool r_self = is_self(rgt);
                            bool l_native = yields_number(ctx, state, lft, nullptr, state.current_fast_func);
                            bool r_native = yields_number(ctx, state, rgt, nullptr, state.current_fast_func);
                            if ((l_self && !r_native) || (r_self && !l_native)) {
                                for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                                    if (it->name == single_name && it->has_intf) {
                                        uint32_t other = l_self ? rgt : lft;
                                        bool use_ii = it->has_ii;
                                        out << "{ clx::LValue _rv" << node_idx << " = ";
                                        emit_node(other);
                                        out << "; l_" << single_name << " = (l_" << single_name
                                            << (bop == static_cast<int>(BinaryOp::Add) ? " + " : " - ") << "_rv"
                                            << node_idx << ".as_number()); _intf_l_" << single_name << " = _intf_l_"
                                            << single_name << " && _rv" << node_idx
                                            << ".type == clx::ValueType::Int64;";
                                        if (use_ii) {
                                            out << " _ii_l_" << single_name << " = _intf_l_" << single_name
                                                << " ? clx::int_"
                                                << (bop == static_cast<int>(BinaryOp::Add) ? "add" : "sub") << "(_ii_l_"
                                                << single_name << ", _rv" << node_idx << ".val.payload.i64) : 0;";
                                        }
                                        out << " }";
                                        handled_compound = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                if (!handled_compound) {
                    out << "l_" << single_name << " = ";
                    if (v_count > 0) {
                        uint32_t v_idx = ctx.block_statements[first_v];
                        emit_native(v_idx);
                    } else
                        out << "0.0";
                    if (is_loc && v_count > 0) {
                        for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                            if (it->name == single_name) {
                                if (it->has_intf) {
                                    out << ";\n_intf_l_" << single_name << " = ("
                                        << int_flag_expr(ctx.block_statements[first_v], 1) << ")";
                                    if (it->has_ii) {
                                        out << ";\n_ii_l_" << single_name << " = "
                                            << int_shadow_expr(ctx.block_statements[first_v], "_intf_l_" + std::string(single_name));
                                        out << ";\nl_" << single_name << " = clx::sync_int_view(l_" << single_name
                                            << ", _ii_l_" << single_name << ", _intf_l_" << single_name << ")";
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            }
            out << ";\n";
        }
        return;
    }

    bool is_single_dynamic = (t_count == 1 && v_count <= 1 && !last_is_call && !is_single_native);
    if (is_single_dynamic) {
        uint32_t t_idx = ctx.block_statements[first_t];
        const auto &t_node = ctx.nodes[t_idx];

        if (t_node.type == NodeType::Identifier) {
            std::string_view name(t_node.as.ident.name, t_node.as.ident.length);
            bool is_boxed = false;
            //------------------ a `global` declaration shadows a local of that name and always binds to _ENV
            bool is_loc = is_global ? false : this->is_local(name, is_boxed);

            if (is_local) {
                bool intercepted = false;
                if (v_count > 0) {
                    uint32_t v_idx = ctx.block_statements[first_v];
                    if (ctx.nodes[v_idx].type == NodeType::FunctionDef && !t_node.as.ident.is_global) {
                        if (state.reassigned_vars.count(name) == 0) {
                            bool fast_body = state.fast_body_funcs.count(name) > 0;
                            bool mixed = fast_body && state.slow_call_funcs.count(name) > 0;
                            bool is_fast = fast_body && !mixed;
                            if (!is_fast && state.native_direct_funcs.count(name)) {
                                emit_native_impl_def(name, v_idx);
                            }
                            auto _mmit_def = state.multi_native_return_counts.find(name);
                            if (_mmit_def != state.multi_native_return_counts.end()) {
                                emit_multi_impl_def(name, v_idx, _mmit_def->second);
                            }

                            if (is_fast) {
                                out << "auto _impl_" << name << " = std::make_shared<clx::CFunctionType>();\n";
                                emit_fast_variant(name, v_idx);

                                out << "*_impl_" << name
                                    << " = [=](clx::LState* L, const clx::LValue* args, size_t arg_count) -> "
                                       "clx::MultiValue {\n    clx::Frame<16> _fr(L);\n";
                                if (state.int_returning_funcs.count(name)) {
                                    out << "    return clx::MultiValue(clx::LValue(static_cast<int64_t>(_fast_" << name
                                        << "(_fr";
                                } else if (state.int_preserving_masks.count(name)) {
                                    out << "    bool _bflag = ";
                                    uint32_t _m = state.int_preserving_masks.at(name);
                                    bool _any_f = false;
                                    for (uint32_t p = 0; p < state.func_param_counts[name] && p < 32; ++p) {
                                        if (!(_m & (1u << p)))
                                            continue;
                                        out << (_any_f ? " && " : "") << "(" << p << " < arg_count) && args[" << p
                                            << "].type == clx::ValueType::Int64";
                                        _any_f = true;
                                    }
                                    if (!_any_f)
                                        out << "false";
                                    out << ";\n";
                                    out << "    return clx::MultiValue(clx::num_box(_fast_" << name << "(_fr";
                                } else {
                                    out << "    return clx::MultiValue(clx::LValue(static_cast<double>(_fast_" << name
                                        << "(_fr";
                                }
                                for (uint32_t a = 0; a < state.func_param_counts[name]; ++a) {
                                    out << ", (" << a << " < arg_count ? args[" << a << "].as_number() : 0.0)";
                                }
                                if (state.int_returning_funcs.count(name))
                                    out << "))));\n";
                                else if (state.int_preserving_masks.count(name))
                                    out << "), _bflag));\n";
                                else
                                    out << "))));\n";
                                out << "};\n";
                                std::string cells_b = gc_cells_arg(std::string(name), v_idx);
                                out << "#line " << ctx.nodes[v_idx].line << " \"" << ctx.filename << "\"\n";
                                out << "clx::LValue l_" << name << " = L->create_closure_lua(*_impl_" << name
                                    << ", static_cast<clx::LTable*>(" << env_cpp() << ".as_pointer())"
                                    << (cells_b.empty() ? "" : ", " + cells_b);
                                if (function_fast_unwind_safe(v_idx))
                                    out << ", true";
                                out << ");\n";
                                out << "_fr.push(l_" << name << ");\n";
                                locals.push_back({ name, false });
                                state.fast_callables.insert(name);
                            } else {
                                out << "auto _impl_" << name << " = std::make_shared<clx::CFunctionType>();\n";
                                if (mixed) {
                                    emit_fast_variant(name, v_idx);
                                    state.fast_callables.insert(name);
                                }
                                out << "clx::LValue l_" << name << ";\n";
                                out << "auto l_" << name << "_cell = clx::make_upvalue(clx::LValue());\n";
                                std::string saved_raw_cell = state.raw_lambda_cell;
                                state.raw_lambda_cell = std::string(name);
                                if (state.string_builders.count(name) && !state.module_string_builders.count(name)) {
                                    state.ref_capture = "sb_" + std::string(name);
                                }
                                state.holder_cell_callables.insert(name);
                                locals.push_back({ name, false });
                                state.direct_callables.insert(name);
                                out << "*_impl_" << name << " = ";
                                uint32_t _prev_gbf = state.generic_body_func;
                                if (mixed)
                                    state.generic_body_func = v_idx;
                                state.emit_raw_lambda = true;
                                emit_node(v_idx);
                                state.emit_raw_lambda = false;
                                state.generic_body_func = _prev_gbf;
                                state.raw_lambda_cell = saved_raw_cell;
                                state.ref_capture.clear();
                                out << ";\n";
                                std::string cells_c = gc_cells_arg(std::string(name), v_idx);
                                out << "#line " << ctx.nodes[v_idx].line << " \"" << ctx.filename << "\"\n";
                                out << "l_" << name << " = L->create_closure_lua(*_impl_" << name
                                    << ", static_cast<clx::LTable*>(" << env_cpp() << ".as_pointer())"
                                    << (cells_c.empty() ? "" : ", " + cells_c);
                                if (function_fast_unwind_safe(v_idx))
                                    out << ", true";
                                out << ");\n";
                                out << "clx::upval_store(l_" << name << "_cell, l_" << name << ");\n";
                                out << "_fr.push(l_" << name << ");\n";
                            }

                            intercepted = true;
                        }
                    }
                }

                if (!intercepted) {
                    if (v_count > 0 && ctx.nodes[ctx.block_statements[first_v]].type == NodeType::TableConstructor
                        && state.pure_numeric_arrays.count(name)) {
                        uint32_t v_idx = ctx.block_statements[first_v];
                        const auto &tc = ctx.nodes[v_idx].as.table_cons;
                        bool int_array = state.int_numeric_arrays.count(std::string(name)) > 0;
                        if (state.table_presize.count(v_idx)) {
                            //------------------ a descending loop's limit is not an element count: a negative hint presizes to an empty vector
                            out << (int_array ? "std::vector<int64_t> l_" : "std::vector<double> l_") << name
                                << "(clx::presize_hint(static_cast<double>(";
                            emit_native(state.table_presize[v_idx]);
                            out << (int_array ? ")), 0);\n" : ")), 0.0);\n");
                        } else {
                            out << (int_array ? "std::vector<int64_t> l_" : "std::vector<double> l_") << name << ";\n";
                            out << "l_" << name << ".reserve(" << tc.count << ");\n";
                        }
                        for (uint32_t ei = 0; ei < tc.count; ++ei) {
                            uint32_t ev = ctx.block_statements[tc.first_item + ei * 2 + 1];
                            out << "l_" << name << ".push_back(";
                            emit_native(ev);
                            out << ");\n";
                        }
                        locals.push_back({ name, false });
                    } else if (t_node.as.ident.is_captured) {
                        bool is_const = state.constant_upvalues.count(name) > 0;
                        if (is_const) {
                            if (state.hoisted_locals.count(name)) {
                                if (v_count > 0) {
                                    out << "l_" << name << " = ";
                                    emit_node(ctx.block_statements[first_v]);
                                    out << ";\n";
                                }
                            } else if (name_shadows(name)) {
                                out << "clx::LValue _decl_" << node_idx << "_i = ";
                                if (v_count > 0)
                                    emit_node(ctx.block_statements[first_v]);
                                else
                                    out << "clx::LValue()";
                                out << ";\n";
                                out << "clx::LValue l_" << name << " = _decl_" << node_idx << "_i;\n";
                                if (!frame_root_exempt(name))
                                    out << "_fr.push(l_" << name << ");\n";
                            } else {
                                out << "clx::LValue l_" << name << " = ";
                                if (v_count > 0)
                                    emit_node(ctx.block_statements[first_v]);
                                else
                                    out << "clx::LValue()";
                                out << ";\n";
                                if (!frame_root_exempt(name))
                                    out << "_fr.push(l_" << name << ");\n";
                            }
                            bool created_csnap = false;
                            if (!state.pure_numeric_arrays.count(name)) {
                                out << "auto l_" << name << "_csnap = clx::make_upvalue(l_" << name << ");\n";
                                state.const_snapshot_cells.push_back(std::string(name));
                                created_csnap = true;
                            }
                            if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                                && !state.module_string_builders.count(name)) {
                                out << "clx::StringBuilder sb_" << name << ";\n";
                                locals.back().has_sb = true;
                            }
                            locals.push_back({ name, false });
                            locals.back().has_csnap = created_csnap;
                            if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                                && !state.module_string_builders.count(name)) {
                                locals.back().has_sb = true;
                            }

                            if (t_node.as.ident.attr == clx::Attribute::Close) {
                                out << "clx::CloseGuard __cg_" << node_idx << "_0(L, l_" << name << ", \"" << name
                                    << "\");\n";
                            }
                        } else {
                            bool is_func
                                = v_count > 0 && ctx.nodes[ctx.block_statements[first_v]].type == NodeType::FunctionDef;
                            bool is_shadow = !state.hoisted_locals.count(name) && name_shadows(name);
                            if (is_shadow) {
                                out << "clx::LValue _decl_" << node_idx << "_s = ";
                                if (v_count > 0)
                                    emit_node(ctx.block_statements[first_v]);
                                else
                                    out << "clx::LValue()";
                                out << ";\n";
                            }
                            if (!state.hoisted_locals.count(name)) {
                                out << "clx::LUpValue l_" << name << ";\n";
                            }
                            if (is_func) {
                                out << "l_" << name << " = clx::make_upvalue(clx::LValue());\n";
                                if (state.string_builders.count(name) && !state.module_string_builders.count(name)) {
                                    state.ref_capture = "sb_" + std::string(name);
                                }
                            }
                            if (is_func) {
                                locals.push_back({ name, true });
                                out << "clx::upval_store(l_" << name << ", ";
                                emit_node(ctx.block_statements[first_v]);
                                out << ");\n";
                            } else if (is_shadow) {
                                locals.push_back({ name, true });
                                out << "l_" << name << " = clx::make_upvalue(_decl_" << node_idx << "_s);\n";
                            } else {
                                out << "l_" << name << " = clx::make_upvalue(";
                                if (v_count > 0)
                                    emit_node(ctx.block_statements[first_v]);
                                else
                                    out << "clx::LValue()";
                                out << ");\n";
                                locals.push_back({ name, true });
                            }
                            out << "_fr.push(*l_" << name << ");\n";
                            if (is_func) {
                                state.ref_capture.clear();
                                if (t_node.as.ident.is_global) {
                                    size_t _sfi = state.string_pool_index.at(name);
                                    out << "L->_G->settable(cstr_[" << _sfi << "], *l_" << name << ");\n";
                                }
                            }
                            if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                                && !state.module_string_builders.count(name)) {
                                out << "clx::StringBuilder sb_" << name << ";\n";
                                locals.back().has_sb = true;
                            }
                            if (t_node.as.ident.attr == clx::Attribute::Close) {
                                out << "clx::CloseGuard __cg_" << node_idx << "_0(L, *l_" << name << ", \"" << name
                                    << "\");\n";
                            }
                        }
                    } else {
                        if (state.hoisted_locals.count(name)) {
                            if (v_count > 0) {
                                out << "l_" << name << " = ";
                                emit_node(ctx.block_statements[first_v]);
                                out << ";\n";
                                bool hv_native
                                    = std::find(state.native_numbers.begin(), state.native_numbers.end(), name)
                                    != state.native_numbers.end();
                                if (hv_native) {
                                    out << "_intf_l_" << name << " = ("
                                        << int_flag_expr(ctx.block_statements[first_v], 1) << ");\n";
                                    out << "_ii_l_" << name << " = "
                                        << int_shadow_expr(ctx.block_statements[first_v], "_intf_l_" + std::string(name)) << ";\n";
                                    out << "l_" << name << " = clx::sync_int_view(l_" << name << ", _ii_l_" << name
                                        << ", _intf_l_" << name << ");\n";
                                }
                            }
                        } else if (name_shadows(name)) {
                            out << "clx::LValue _decl_" << node_idx << "_h = ";
                            if (v_count > 0)
                                emit_node(ctx.block_statements[first_v]);
                            else
                                out << "clx::LValue()";
                            out << ";\n";
                            out << "clx::LValue l_" << name << " = _decl_" << node_idx << "_h;\n";
                            emit_local_root(name);
                        } else {
                            out << "clx::LValue l_" << name << " = ";
                            if (v_count > 0)
                                emit_node(ctx.block_statements[first_v]);
                            else
                                out << "clx::LValue()";
                            out << ";\n";
                            emit_local_root(name);
                        }
                        if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                            && !state.module_string_builders.count(name)) {
                            out << "clx::StringBuilder sb_" << name << ";\n";
                        }
                        locals.push_back({ name, false });
                        if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                            && !state.module_string_builders.count(name)) {
                            locals.back().has_sb = true;
                        }

                        if (t_node.as.ident.attr == clx::Attribute::Close) {
                            out << "clx::CloseGuard __cg_" << node_idx << "_0(L, l_" << name << ", \"" << name
                                << "\");\n";
                        }
                    }
                }
            } else if (is_global && v_count == 0) {
            } else if (t_node.as.ident.is_global) {
                if (name == "_ENV") {
                    out << "clx::set_env_value(L, " << env_cpp() << ", ";
                    if (v_count > 0)
                        emit_node(ctx.block_statements[first_v]);
                    else
                        out << "clx::LValue()";
                    out << ");\n";
                } else {
                    state.global_constants.erase(name);
                    auto it = std::find(state.native_numbers.begin(), state.native_numbers.end(), name);
                    if (it != state.native_numbers.end())
                        state.native_numbers.erase(it);

                    bool is_sb_concat = false;
                    std::vector<uint32_t> ops;
                    if (v_count > 0 && state.string_builders.count(name)) {
                        uint32_t v_idx = ctx.block_statements[first_v];
                        const auto &v_node = ctx.nodes[v_idx];
                        if (v_node.type == NodeType::BinaryOp
                            && v_node.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {
                            std::vector<uint32_t> ws;
                            ws.push_back(v_idx);
                            while (!ws.empty()) {
                                uint32_t cur = ws.back();
                                ws.pop_back();
                                const auto &cn = ctx.nodes[cur];
                                if (cn.type == NodeType::BinaryOp
                                    && cn.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {
                                    ws.push_back(cn.as.bin_op.right);
                                    ws.push_back(cn.as.bin_op.left);
                                } else {
                                    ops.push_back(cur);
                                }
                            }
                            if (!ops.empty() && ctx.nodes[ops[0]].type == NodeType::Identifier) {
                                std::string_view fn(ctx.nodes[ops[0]].as.ident.name, ctx.nodes[ops[0]].as.ident.length);
                                if (fn == name)
                                    is_sb_concat = true;
                            }
                        }
                    }

                    if (is_sb_concat) {
                        note_global_ref(name);
                        out << "{ clx::LValue _gval = clx::get_env_var_key(L, " << env_cpp() << ", cstr_["
                            << state.string_pool_index.at(name) << "]);\n";
                        out << "  if (sb_" << name << ".empty()) sb_" << name << ".append(L, _gval);\n";
                        for (size_t i = 1; i < ops.size(); ++i) {
                            uint32_t op_idx = ops[i];
                            const auto &op_node = ctx.nodes[op_idx];
                            if (op_node.type == NodeType::String) {
                                size_t sfi = state.string_pool_index.at(
                                    std::string_view(op_node.as.string.text, op_node.as.string.length));
                                out << "  sb_" << name << ".append(cstr_[" << sfi << "].as_string(), cstr_[" << sfi
                                    << "].string_len());\n";
                            } else if (op_node.type == NodeType::Integer) {
                                out << "  sb_" << name << ".append(L, clx::integer(static_cast<int64_t>("
                                    << op_node.as.integer.val << ")));\n";
                            } else if (op_node.type == NodeType::Number) {
                                out << "  sb_" << name << ".append(L, clx::LValue(static_cast<double>("
                                    << op_node.as.number.val << ")));\n";
                            } else {
                                out << "  sb_" << name << ".append(L, ";
                                emit_node(op_idx);
                                out << ");\n";
                            }
                        }
                        out << "  clx::set_env_var_key(L, " << env_cpp() << ", cstr_[" << state.string_pool_index.at(name)
                            << "], clx::LValue(sb_" << name << ".to_string(L)));\n";
                        out << "}\n";
                    } else {
                        if (state.global_string_builders.count(name) || state.module_string_builders.count(name)) {
                            out << "    sb_" << name << ".clear();\n";
                        }
                        out << "clx::set_env_var_key(L, " << env_cpp() << ", cstr_[" << state.string_pool_index.at(name)
                            << "], ";
                        if (v_count > 0)
                            emit_node(ctx.block_statements[first_v]);
                        else
                            out << "clx::LValue()";
                        out << ");\n";
                    }
                }
            } else if (is_loc) {
                bool intercepted = false;
                if (v_count > 0) {
                    uint32_t v_idx = ctx.block_statements[first_v];
                    if (ctx.nodes[v_idx].type == NodeType::FunctionDef) {
                        if (state.reassigned_vars.count(name) == 0) {
                            bool fast_body = state.fast_body_funcs.count(name) > 0;
                            bool mixed = fast_body && state.slow_call_funcs.count(name) > 0;
                            bool is_fast = fast_body && !mixed;
                            if (!is_fast && state.native_direct_funcs.count(name)) {
                                emit_native_impl_def(name, v_idx);
                            }
                            auto _mmit_def = state.multi_native_return_counts.find(name);
                            if (_mmit_def != state.multi_native_return_counts.end()) {
                                emit_multi_impl_def(name, v_idx, _mmit_def->second);
                            }

                            if (is_fast) {
                                out << "auto _impl_" << name << " = std::make_shared<clx::CFunctionType>();\n";
                                emit_fast_variant(name, v_idx);

                                out << "*_impl_" << name
                                    << " = [=](clx::LState* L, const clx::LValue* args, size_t arg_count) -> "
                                       "clx::MultiValue {\n    clx::Frame<16> _fr(L);\n";
                                if (state.int_returning_funcs.count(name)) {
                                    out << "    return clx::MultiValue(clx::LValue(static_cast<int64_t>(_fast_" << name
                                        << "(_fr";
                                } else if (state.int_preserving_masks.count(name)) {
                                    out << "    bool _bflag = ";
                                    uint32_t _m = state.int_preserving_masks.at(name);
                                    bool _any_f = false;
                                    for (uint32_t p = 0; p < state.func_param_counts[name] && p < 32; ++p) {
                                        if (!(_m & (1u << p)))
                                            continue;
                                        out << (_any_f ? " && " : "") << "(" << p << " < arg_count) && args[" << p
                                            << "].type == clx::ValueType::Int64";
                                        _any_f = true;
                                    }
                                    if (!_any_f)
                                        out << "false";
                                    out << ";\n";
                                    out << "    return clx::MultiValue(clx::num_box(_fast_" << name << "(_fr";
                                } else {
                                    out << "    return clx::MultiValue(clx::LValue(static_cast<double>(_fast_" << name
                                        << "(_fr";
                                }
                                for (uint32_t a = 0; a < state.func_param_counts[name]; ++a) {
                                    out << ", (" << a << " < arg_count ? args[" << a << "].as_number() : 0.0)";
                                }
                                if (state.int_returning_funcs.count(name))
                                    out << "))));\n";
                                else if (state.int_preserving_masks.count(name))
                                    out << "), _bflag));\n";
                                else
                                    out << "))));\n";
                                out << "};\n";
                                state.fast_callables.insert(name);
                            } else {
                                out << "auto _impl_" << name << " = std::make_shared<clx::CFunctionType>();\n";
                                if (mixed) {
                                    emit_fast_variant(name, v_idx);
                                    state.fast_callables.insert(name);
                                }
                                out << "*_impl_" << name << " = ";
                                uint32_t _prev_gbf = state.generic_body_func;
                                if (mixed)
                                    state.generic_body_func = v_idx;
                                state.emit_raw_lambda = true;
                                emit_node(v_idx);
                                state.emit_raw_lambda = false;
                                state.generic_body_func = _prev_gbf;
                                out << ";\n";
                            }

                            state.direct_callables.insert(name);
                            std::string _gc_cells_d = gc_cells_arg(std::string(name), v_idx);
                            bool _d_fast_safe = function_fast_unwind_safe(v_idx);
                            if (is_boxed) {
                                out << "clx::upval_store(l_" << name << ", L->create_closure_lua(*_impl_" << name
                                    << ", static_cast<clx::LTable*>(" << env_cpp() << ".as_pointer())"
                                    << (_gc_cells_d.empty() ? "" : ", " + _gc_cells_d);
                                if (_d_fast_safe)
                                    out << ", true";
                                out << "));\n";
                            } else
                                out << "#line " << ctx.nodes[v_idx].line << " \"" << ctx.filename << "\"\n";
                            out << "l_" << name << " = L->create_closure_lua(*_impl_" << name
                                << ", static_cast<clx::LTable*>(" << env_cpp() << ".as_pointer())"
                                << (_gc_cells_d.empty() ? "" : ", " + _gc_cells_d);
                            if (_d_fast_safe)
                                out << ", true";
                            out << ");\n";
                            {
                                size_t _sfi2 = state.string_pool_index.at(name);
                                out << "L->_G->settable(cstr_[" << _sfi2 << "], "
                                    << (is_boxed ? "(*l_" + std::string(name) + ")" : "l_" + std::string(name))
                                    << ");\n";
                            }
                            intercepted = true;
                        }
                    }
                }
                if (!intercepted && v_count > 0) {
                    uint32_t v_idx = ctx.block_statements[first_v];
                    const auto &v_node = ctx.nodes[v_idx];

                    if (v_node.type == NodeType::BinaryOp
                        && v_node.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {

                        std::vector<uint32_t> concat_ops;
                        std::vector<uint32_t> walk_stack;
                        walk_stack.push_back(v_idx);
                        while (!walk_stack.empty()) {
                            uint32_t cur = walk_stack.back();
                            walk_stack.pop_back();
                            const auto &cn = ctx.nodes[cur];
                            if (cn.type == NodeType::BinaryOp
                                && cn.as.bin_op.op == static_cast<int>(BinaryOp::Concat)) {
                                walk_stack.push_back(cn.as.bin_op.right);
                                walk_stack.push_back(cn.as.bin_op.left);
                            } else {
                                concat_ops.push_back(cur);
                            }
                        }

                        if (!concat_ops.empty() && ctx.nodes[concat_ops[0]].type == NodeType::Identifier) {
                            std::string_view first_name(
                                ctx.nodes[concat_ops[0]].as.ident.name, ctx.nodes[concat_ops[0]].as.ident.length);
                            if (first_name == name && !ctx.nodes[concat_ops[0]].as.ident.is_global
                                && state.string_builders.count(name)) {

                                if (is_boxed) {
                                    out << "if (sb_" << name << ".empty()) sb_" << name << ".append(L, (*l_" << name
                                        << "));\n";
                                } else {
                                    out << "if (sb_" << name << ".empty()) sb_" << name << ".append(L, l_" << name
                                        << ");\n";
                                }

                                for (size_t i = 1; i < concat_ops.size(); ++i) {
                                    uint32_t op_idx = concat_ops[i];
                                    const auto &op_node = ctx.nodes[op_idx];
                                    if (op_node.type == NodeType::String) {
                                        size_t sfi = state.string_pool_index.at(
                                            std::string_view(op_node.as.string.text, op_node.as.string.length));
                                        out << "  sb_" << name << ".append(cstr_[" << sfi << "].as_string(), cstr_["
                                            << sfi << "].string_len());\n";
                                    } else if (op_node.type == NodeType::Integer) {
                                        out << "sb_" << name << ".append(L, clx::integer(static_cast<int64_t>("
                                            << op_node.as.integer.val << ")));\n";
                                    } else if (op_node.type == NodeType::Number) {
                                        out << "sb_" << name << ".append(L, clx::LValue(static_cast<double>("
                                            << op_node.as.number.val << ")));\n";
                                    } else if (op_node.type == NodeType::CallExpression
                                        || op_node.type == NodeType::Vararg) {
                                        out << "sb_" << name << ".append(L, ";
                                        emit_node(op_idx);
                                        out << ");\n";
                                    } else {
                                        out << "sb_" << name << ".append(L, ";
                                        emit_node(op_idx);
                                        out << ");\n";
                                    }
                                }
                                intercepted = true;
                            }
                        }
                    }
                }
                if (!intercepted) {
                    if (is_boxed)
                        out << "clx::upval_store(l_" << name << ", ";
                    else
                        out << "l_" << name << " = ";

                    bool lhs_is_native = false;
                    if (v_count > 0) {
                        lhs_is_native = !is_boxed
                            && std::find(state.native_numbers.begin(), state.native_numbers.end(), name)
                                != state.native_numbers.end();
                        if (lhs_is_native)
                            emit_native(ctx.block_statements[first_v]);
                        else
                            emit_node(ctx.block_statements[first_v]);
                    } else
                        out << "clx::LValue()";
                    out << (is_boxed ? ");\n" : ";\n");
                    if (lhs_is_native) {
                        for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                            if (it->name == name) {
                                if (it->has_intf) {
                                    if (v_count > 0) {
                                        out << "_intf_l_" << name << " = ("
                                            << int_flag_expr(ctx.block_statements[first_v], 1) << ");\n";
                                        if (it->has_ii) {
                                            out << "_ii_l_" << name << " = "
                                                << int_shadow_expr(ctx.block_statements[first_v], "_intf_l_" + std::string(name)) << ";\n";
                                            out << "l_" << name << " = clx::sync_int_view(l_" << name << ", _ii_l_"
                                                << name << ", _intf_l_" << name << ");\n";
                                        }
                                    } else {
                                        out << "_intf_l_" << name << " = false;\n";
                                        if (it->has_ii)
                                            out << "_ii_l_" << name << " = 0;\n";
                                    }
                                }
                                break;
                            }
                        }
                    }
                    if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                        && !state.module_string_builders.count(name)) {
                        out << "    sb_" << name << ".clear();\n";
                    }
                }
            } else {
                size_t idx = state.string_pool_index.at(name);
                out << "L->_G->settable(cstr_[" << idx << "], ";
                if (v_count > 0)
                    emit_node(ctx.block_statements[first_v]);
                else
                    out << "clx::LValue()";
                out << ");\n";
            }
        } else if (t_node.type == NodeType::TableAccess) {
            std::string_view t_name;
            if (ctx.nodes[t_node.as.table_access.table].type == NodeType::Identifier) {
                t_name = std::string_view(ctx.nodes[t_node.as.table_access.table].as.ident.name,
                    ctx.nodes[t_node.as.table_access.table].as.ident.length);
            }

            if (!t_name.empty() && v_count > 0 && t_node.as.table_access.key < ctx.nodes.size()
                && ctx.nodes[t_node.as.table_access.key].type == NodeType::String) {
                auto _wsit = state.struct_locals.find({ owner_of_node(state, node_idx), std::string(t_name) });
                if (_wsit != state.struct_locals.end()) {
                    const StructLocal &_sl = _wsit->second;
                    std::string_view _fk(ctx.nodes[t_node.as.table_access.key].as.string.text,
                        ctx.nodes[t_node.as.table_access.key].as.string.length);
                    for (size_t _fi = 0; _fi < _sl.fields.size(); ++_fi) {
                        if (_sl.fields[_fi] != _fk)
                            continue;
                        uint32_t _wv = ctx.block_statements[first_v];
                        out << "l_" << t_name << "." << _sl.fields[_fi] << " = ";
                        if (_sl.kinds[_fi] == FieldKind::Str) {
                            out << "&cstr_["
                                << state.string_pool_index.at(
                                       std::string_view(ctx.nodes[_wv].as.string.text, ctx.nodes[_wv].as.string.length))
                                << "]";
                        } else if (_sl.kinds[_fi] == FieldKind::Int) {
                            out << "static_cast<int64_t>(";
                            emit_native(_wv);
                            out << ")";
                        } else {
                            out << "static_cast<double>(";
                            emit_native(_wv);
                            out << ")";
                        }
                        out << ";\n";
                        if (_sl.late[_fi])
                            out << "l_" << t_name << ".has_" << _sl.fields[_fi] << " = true;\n";
                        return;
                    }
                }
            }

            if (!t_name.empty() && v_count > 0 && t_node.as.table_access.key < ctx.nodes.size()
                && ctx.nodes[t_node.as.table_access.key].type == NodeType::String) {
                uint32_t _efi = 0;
                const StructArrayElem *_ee = struct_array_elem_field(
                    ctx, state, owner_of_node(state, node_idx), t_name, t_node.as.table_access.key, _efi);
                if (_ee) {
                    uint32_t _wv = ctx.block_statements[first_v];
                    bool _int_field = _efi < _ee->kinds.size() && _ee->kinds[_efi] == FieldKind::Int;
                    out << "l_" << t_name << "->" << _ee->fields[_efi] << " = ";
                    if (!yields_number(ctx, state, _wv, nullptr, state.current_fast_func)) {
                        out << "(";
                        emit_node(_wv);
                        out << ")" << (_int_field ? ".as_integer()" : ".as_number()");
                    } else {
                        out << (_int_field ? "static_cast<int64_t>(" : "static_cast<double>(");
                        emit_native(_wv);
                        out << ")";
                    }
                    out << ";\n";
                    return;
                }
            }

            if (v_count == 1) {
                uint32_t v_idx = ctx.block_statements[first_v];
                if (v_idx < ctx.nodes.size() && ctx.nodes[v_idx].type == NodeType::BinaryOp) {
                    auto &bin = ctx.nodes[v_idx].as.bin_op;
                    int bin_op = bin.op;
                    if (bin_op == static_cast<int>(BinaryOp::Add) || bin_op == static_cast<int>(BinaryOp::Mul)
                        || bin_op == static_cast<int>(BinaryOp::Sub) || bin_op == static_cast<int>(BinaryOp::Div)) {
                        uint32_t lhs_tbl = t_node.as.table_access.table;
                        uint32_t lhs_key = t_node.as.table_access.key;
                        int swap_limit
                            = (bin_op == static_cast<int>(BinaryOp::Sub) || bin_op == static_cast<int>(BinaryOp::Div))
                            ? 1
                            : 2;
                        for (int swap = 0; swap < swap_limit; ++swap) {
                            uint32_t ta_idx = swap ? bin.right : bin.left;
                            uint32_t const_idx = swap ? bin.left : bin.right;
                            if (ta_idx < ctx.nodes.size() && ctx.nodes[ta_idx].type == NodeType::TableAccess
                                && const_idx < ctx.nodes.size()
                                && (ctx.nodes[const_idx].type == NodeType::Integer
                                    || ctx.nodes[const_idx].type == NodeType::Number)) {
                                auto &ta = ctx.nodes[ta_idx].as.table_access;
                                bool tables_match = false;
                                if (lhs_tbl < ctx.nodes.size() && ta.table < ctx.nodes.size()
                                    && ctx.nodes[lhs_tbl].type == NodeType::Identifier
                                    && ctx.nodes[ta.table].type == NodeType::Identifier) {
                                    std::string_view lhs_tn(
                                        ctx.nodes[lhs_tbl].as.ident.name, ctx.nodes[lhs_tbl].as.ident.length);
                                    std::string_view rhs_tn(
                                        ctx.nodes[ta.table].as.ident.name, ctx.nodes[ta.table].as.ident.length);
                                    tables_match = (lhs_tn == rhs_tn);
                                }
                                bool keys_match = (lhs_key == ta.key)
                                    || (lhs_key < ctx.nodes.size() && ta.key < ctx.nodes.size()
                                        && ctx.nodes[lhs_key].type == NodeType::Identifier
                                        && ctx.nodes[ta.key].type == NodeType::Identifier
                                        && std::string_view(
                                               ctx.nodes[lhs_key].as.ident.name, ctx.nodes[lhs_key].as.ident.length)
                                            == std::string_view(
                                                ctx.nodes[ta.key].as.ident.name, ctx.nodes[ta.key].as.ident.length));
                                if (tables_match && keys_match) {
                                    bool zi_ok = lhs_tbl < ctx.nodes.size()
                                        && ctx.nodes[lhs_tbl].type == NodeType::Identifier
                                        && state.zero_index_tables.count({ owner_of_node(state, node_idx),
                                            std::string_view(ctx.nodes[lhs_tbl].as.ident.name,
                                                ctx.nodes[lhs_tbl].as.ident.length) });
                                    emitTableOp(bin_op, lhs_tbl, lhs_key, const_idx, zi_ok);
                                    return;
                                }
                            }
                        }
                    }
                }
            }

            std::string _hpt = hoisted_table_ptr(t_node.as.table_access.table);
            if (!t_name.empty() && state.pure_numeric_arrays.count(t_name)) {
                out << "{ size_t _n = ";
                emit_pure_array_write_index(t_node.as.table_access.key);
                out << "; if (_n >= l_" << t_name << ".size()) l_" << t_name << ".resize(_n + 1); l_" << t_name
                    << "[_n] = ";
                if (v_count > 0) {
                    uint32_t v_idx = ctx.block_statements[first_v];
                    if (ctx.nodes[v_idx].type == NodeType::TrueLiteral)
                        out << "1.0";
                    else if (ctx.nodes[v_idx].type == NodeType::FalseLiteral)
                        out << "0.0";
                    else
                        emit_native(v_idx);
                } else
                    out << "0.0";
                out << "; }\n";
            } else if (state.bce_safe_nodes.count(t_idx)) {
                out << "{ ";
                if (!_hpt.empty()) {
                    out << "clx::LTable* _t" << t_idx << " = " << _hpt << ";";
                } else {
                    out << "clx::LValue _tb" << t_idx << " = ";
                    emit_node(t_node.as.table_access.table);
                    out << "; if (_tb" << t_idx << ".type != clx::ValueType::Table) clx::throw_index_error(L, _tb"
                        << t_idx << "); clx::LTable* _t" << t_idx << " = static_cast<clx::LTable*>(_tb" << t_idx
                        << ".as_pointer());";
                }
                bool _did_store = false;
                if (!_hpt.empty() && v_count > 0) {
                    uint32_t _vo = ctx.block_statements[first_v];
                    if (_vo < ctx.nodes.size() && ctx.nodes[_vo].type == NodeType::TableAccess) {
                        const auto &_va = ctx.nodes[_vo].as.table_access;
                        if (_va.table < ctx.nodes.size() && ctx.nodes[_va.table].type == NodeType::Identifier
                            && is_purely_integer_expr(ctx, state, _va.key)
                            && is_purely_integer_expr(ctx, state, t_node.as.table_access.key)) {
                            std::string _sp = hoisted_table_ptr(_va.table);
                            if (!_sp.empty()) {
                                out << "{ clx::LTable* _td" << t_idx << " = " << _hpt << "; clx::LTable* _ts" << t_idx
                                    << " = " << _sp << "; int64_t _kd" << t_idx << " = static_cast<int64_t>(";
                                emit_native(t_node.as.table_access.key);
                                out << "); int64_t _ks" << t_idx << " = static_cast<int64_t>(";
                                emit_native(_va.key);
                                out << "); if (_kd" << t_idx << " >= 1 && _ks" << t_idx
                                    << " >= 1 && static_cast<size_t>(_kd" << t_idx << ") - 1 < _td" << t_idx
                                    << "->array_cap && static_cast<size_t>(_ks" << t_idx << ") <= _ts" << t_idx
                                    << "->array_size) [[likely]] { clx::TValue _tv" << t_idx << " = _ts" << t_idx
                                    << "->array[_ks" << t_idx << " - 1]; clx::ValueType _tt" << t_idx << " = _ts"
                                    << t_idx << "->array_types[_ks" << t_idx << " - 1]; clx::gc_barrier_table(L, _td"
                                    << t_idx << ", _tv" << t_idx << ", _tt" << t_idx << "); if (static_cast<size_t>(_kd"
                                    << t_idx << ") - 1 > _td" << t_idx << "->array_size) clx::table_fill_gap(_td"
                                    << t_idx << ", _td" << t_idx << "->array_size, static_cast<size_t>(_kd" << t_idx
                                    << ") - 1); _td" << t_idx << "->array[_kd" << t_idx << " - 1] = _tv" << t_idx
                                    << "; _td" << t_idx << "->array_types[_kd" << t_idx << " - 1] = _tt" << t_idx
                                    << "; clx::table_hint_on_array_write(_td" << t_idx << ", static_cast<size_t>(_kd"
                                    << t_idx << ") - 1, _tt" << t_idx
                                    << "); if (static_cast<size_t>(_kd" << t_idx << ") > _td" << t_idx
                                    << "->array_size) _td" << t_idx << "->array_size = static_cast<size_t>(_kd" << t_idx
                                    << "); } else { clx::LValue _sv" << t_idx << " = ";
                                emit_node(_vo);
                                out << "; clx::table_set(L, clx::LValue(clx::ValueType::Table, _td" << t_idx
                                    << "), "
                                    << numeric_key_expr(
                                           t_node.as.table_access.key, "_kd" + std::to_string(t_idx))
                                    << ", _sv" << t_idx << "); } } }\n";
                                _did_store = true;
                            }
                        }
                    }
                }
                if (!_did_store) {
                    out << " clx::LValue _sv" << t_idx << " = ";
                    if (v_count > 0)
                        emit_node(ctx.block_statements[first_v]);
                    else
                        out << "clx::LValue()";
                    //------------------ the key is only known to be a number: a non-integral, non-positive or huge value takes the generic store
                    std::string _kiv = int_key_expr(t_node.as.table_access.key);
                    std::string _fk;
                    out << ";";
                    if (!_kiv.empty()) {
                        out << " int64_t _ki" << t_idx << " = " << _kiv << "; size_t _k" << t_idx
                            << " = static_cast<size_t>(_ki" << t_idx << "); if ((static_cast<uint64_t>(_ki" << t_idx
                            << ") - 1) < _t" << t_idx << "->array_cap) [[likely]] { ";
                        _fk = "clx::LValue(_ki" + std::to_string(t_idx) + ")";
                    } else {
                        out << " double _kd" << t_idx << " = static_cast<double>(";
                        emit_native(t_node.as.table_access.key);
                        out << "); size_t _k" << t_idx << " = clx::array_key(_kd" << t_idx << "); if (_k" << t_idx
                            << " != 0 && _k" << t_idx << " - 1 < _t" << t_idx << "->array_cap) [[likely]] { ";
                        _fk = numeric_key_expr(t_node.as.table_access.key, "_kd" + std::to_string(t_idx));
                    }
                    if (!(v_count > 0
                            && yields_number(
                                ctx, state, ctx.block_statements[first_v], nullptr, state.current_fast_func)))
                        out << "clx::gc_barrier_table(L, _t" << t_idx << ", _sv" << t_idx << "); ";
                    out << "if (_k" << t_idx << " - 1 > _t" << t_idx << "->array_size) clx::table_fill_gap(_t" << t_idx
                        << ", _t" << t_idx << "->array_size, _k" << t_idx << " - 1); _t" << t_idx << "->array[_k"
                        << t_idx << " - 1] = _sv" << t_idx << ".val; _t" << t_idx << "->array_types[_k" << t_idx
                        << " - 1] = _sv" << t_idx << ".type; clx::table_hint_on_array_write(_t" << t_idx << ", _k"
                        << t_idx << " - 1, _sv" << t_idx << ".type); if (_k" << t_idx << " > _t" << t_idx
                        << "->array_size) _t" << t_idx << "->array_size = _k" << t_idx
                        << "; } else [[unlikely]] { clx::table_set(L, clx::LValue(clx::ValueType::Table, _t"
                        << t_idx << "), " << _fk << ", _sv" << t_idx << "); } }\n";
                }
            } else {
                bool key_is_native = false;
                uint32_t k_idx = t_node.as.table_access.key;
                if (yields_number(ctx, state, k_idx, nullptr, state.current_fast_func))
                    key_is_native = true;

                if (key_is_native) {
                    out << "{ ";
                    if (!_hpt.empty()) {
                        out << "clx::LTable* _t = " << _hpt << ";";
                    } else {
                        out << "clx::LValue _b = ";
                        emit_node(t_node.as.table_access.table);
                        out << "; if (_b.type != clx::ValueType::Table) clx::throw_index_error(L, _b);";
                        out << " clx::LTable* _t = static_cast<clx::LTable*>(_b.as_pointer());";
                    }
                    //------------------ an integer key takes the slot guard directly: uint64_t(k - 1) rejects zero, negatives and huge keys
                    std::string _iv = int_key_expr(k_idx);
                    std::string _fk = _iv.empty() ? numeric_key_expr(k_idx, "_kd") : std::string("clx::LValue(_ki)");
                    if (!_iv.empty()) {
                        out << " int64_t _ki = " << _iv
                            << "; size_t _k = static_cast<size_t>(_ki); if ((static_cast<uint64_t>(_ki) - 1) < _t->array_size && "
                               "(_t->array_types[_k - 1] != clx::ValueType::Nil || !clx::table_has_newindex(L, _t))) { clx::LValue _sv = ";
                    } else {
                        out << " double _kd = static_cast<double>(";
                        emit_native(k_idx);
                        out << "); size_t _k = clx::array_key(_kd); if (_k != 0 && _k - 1 < _t->array_size && (_t->array_types[_k - 1] != clx::ValueType::Nil || !clx::table_has_newindex(L, _t))) { clx::LValue _sv = ";
                    }
                    if (v_count > 0)
                        emit_node(ctx.block_statements[first_v]);
                    else
                        out << "clx::LValue()";
                    bool lhs_val_numeric = v_count > 0 && ctx.block_statements[first_v] < ctx.nodes.size()
                        && yields_number(ctx, state, ctx.block_statements[first_v], nullptr, state.current_fast_func);
                    if (!lhs_val_numeric)
                        out << "; clx::gc_barrier_table(L, _t, _sv)";
                    out << "; _t->array[_k - 1] = _sv.val; _t->array_types[_k - 1] = _sv.type; "
                           "clx::table_hint_on_array_write(_t, _k - 1, _sv.type); } else [[unlikely]] { "
                           "clx::table_set(L, clx::LValue(clx::ValueType::Table, _t), "
                        << _fk << ", ";
                    if (v_count > 0)
                        emit_node(ctx.block_statements[first_v]);
                    else
                        out << "clx::LValue()";
                    out << "); } }\n";
                } else {
                    uint32_t kt = t_node.as.table_access.key;
                    if (kt < ctx.nodes.size() && ctx.nodes[kt].type == NodeType::String) {
                        uint32_t tbl_idx = t_node.as.table_access.table;
                        bool tbl_is_stable
                            = tbl_idx < ctx.nodes.size() && ctx.nodes[tbl_idx].type == NodeType::Identifier;
                        bool is_known_field = false;
                        if (tbl_is_stable) {
                            std::string_view _tn(ctx.nodes[tbl_idx].as.ident.name, ctx.nodes[tbl_idx].as.ident.length);
                            std::string_view _kn(ctx.nodes[kt].as.string.text, ctx.nodes[kt].as.string.length);
                            auto _it = state.numeric_table_fields.find(
                                { owner_of_node(state, state.current_func_body), _tn });
                            if (_it != state.numeric_table_fields.end() && _it->second.count(_kn))
                                is_known_field = true;
                        }
                        size_t _cstr_idx = state.string_pool_index.at(
                            std::string_view(ctx.nodes[kt].as.string.text, ctx.nodes[kt].as.string.length));
                        if (is_known_field) {
                            out << "clx::table_set_direct(L, ";
                            emit_node(t_node.as.table_access.table);
                            out << ", cstr_[" << _cstr_idx << "], ";
                            if (v_count > 0)
                                emit_node(ctx.block_statements[first_v]);
                            else
                                out << "clx::LValue()";
                            out << ");\n";
                        } else {
                            uint32_t _fsid = field_site_seq++;
                            out << "{ static thread_local clx::LTableFieldSite _fs" << _fsid << "{}; clx::table_set(L, ";
                            emit_node(t_node.as.table_access.table);
                            out << ", cstr_[" << _cstr_idx << "], ";
                            if (v_count > 0)
                                emit_node(ctx.block_statements[first_v]);
                            else
                                out << "clx::LValue()";
                            out << ", &_fs" << _fsid << "); }\n";
                        }
                    } else {
                        if (v_count == 1) {
                            uint32_t v_idx = ctx.block_statements[first_v];
                            if (v_idx < ctx.nodes.size() && ctx.nodes[v_idx].type == NodeType::BinaryOp) {
                                auto &bin = ctx.nodes[v_idx].as.bin_op;
                                int bin_op = bin.op;
                                if (bin_op == static_cast<int>(BinaryOp::Add)
                                    || bin_op == static_cast<int>(BinaryOp::Mul)
                                    || bin_op == static_cast<int>(BinaryOp::Sub)
                                    || bin_op == static_cast<int>(BinaryOp::Div)) {
                                    uint32_t lhs_tbl = t_node.as.table_access.table;
                                    uint32_t lhs_key = t_node.as.table_access.key;
                                    int swap_limit = (bin_op == static_cast<int>(BinaryOp::Sub)
                                                         || bin_op == static_cast<int>(BinaryOp::Div))
                                        ? 1
                                        : 2;
                                    for (int swap = 0; swap < swap_limit; ++swap) {
                                        uint32_t ta_idx = swap ? bin.right : bin.left;
                                        uint32_t const_idx = swap ? bin.left : bin.right;
                                        if (ta_idx < ctx.nodes.size() && ctx.nodes[ta_idx].type == NodeType::TableAccess
                                            && const_idx < ctx.nodes.size()
                                            && (ctx.nodes[const_idx].type == NodeType::Integer
                                                || ctx.nodes[const_idx].type == NodeType::Number)) {
                                            auto &ta = ctx.nodes[ta_idx].as.table_access;
                                            bool tables_match = false;
                                            if (lhs_tbl < ctx.nodes.size() && ta.table < ctx.nodes.size()
                                                && ctx.nodes[lhs_tbl].type == NodeType::Identifier
                                                && ctx.nodes[ta.table].type == NodeType::Identifier) {
                                                std::string_view lhs_tn(ctx.nodes[lhs_tbl].as.ident.name,
                                                    ctx.nodes[lhs_tbl].as.ident.length);
                                                std::string_view rhs_tn(ctx.nodes[ta.table].as.ident.name,
                                                    ctx.nodes[ta.table].as.ident.length);
                                                tables_match = (lhs_tn == rhs_tn);
                                            }
                                            bool keys_match = (lhs_key == ta.key)
                                                || (lhs_key < ctx.nodes.size() && ta.key < ctx.nodes.size()
                                                    && ctx.nodes[lhs_key].type == ctx.nodes[ta.key].type
                                                    && ((ctx.nodes[lhs_key].type == NodeType::Identifier
                                                            && std::string_view(ctx.nodes[lhs_key].as.ident.name,
                                                                   ctx.nodes[lhs_key].as.ident.length)
                                                                == std::string_view(ctx.nodes[ta.key].as.ident.name,
                                                                    ctx.nodes[ta.key].as.ident.length))
                                                        || (ctx.nodes[lhs_key].type == NodeType::String
                                                            && std::string_view(ctx.nodes[lhs_key].as.string.text,
                                                                   ctx.nodes[lhs_key].as.string.length)
                                                                == std::string_view(ctx.nodes[ta.key].as.string.text,
                                                                    ctx.nodes[ta.key].as.string.length))));
                                            if (tables_match && keys_match) {
                                                bool zi_ok = lhs_tbl < ctx.nodes.size()
                                                    && ctx.nodes[lhs_tbl].type == NodeType::Identifier
                                                    && state.zero_index_tables.count({ owner_of_node(state, node_idx),
                                                        std::string_view(ctx.nodes[lhs_tbl].as.ident.name,
                                                            ctx.nodes[lhs_tbl].as.ident.length) });
                                                emitTableOp(bin_op, lhs_tbl, lhs_key, const_idx, zi_ok);
                                                return;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        uint32_t key_idx = t_node.as.table_access.key;
                        uint32_t value_idx = v_count == 1 ? ctx.block_statements[first_v] : 0xFFFFFFFF;
                        if (!_hpt.empty() && key_idx < ctx.nodes.size() && value_idx < ctx.nodes.size()
                            && ctx.nodes[key_idx].type == NodeType::Identifier
                            && !ctx.nodes[key_idx].as.ident.is_global && !ctx.nodes[key_idx].as.ident.is_captured
                            && ctx.nodes[value_idx].type == NodeType::Identifier
                            && !ctx.nodes[value_idx].as.ident.is_global && !ctx.nodes[value_idx].as.ident.is_captured) {
                            out << "{ clx::LTable* _t = " << _hpt << "; clx::LValue _key = ";
                            emit_node(key_idx);
                            out << "; clx::LValue _val = ";
                            emit_node(value_idx);
                            out << "; uint64_t _slot = _key.type == clx::ValueType::Int64 ? "
                                   "static_cast<uint64_t>(_key.val.payload.i64) - 1 : UINT64_MAX; "
                                   "if (_slot < _t->array_size "
                                   "&& (_t->array_types[_slot] != clx::ValueType::Nil || !clx::table_has_newindex(L, _t))) [[likely]] { "
                                   "clx::gc_barrier_table(L, _t, _val); _t->array[_slot] = _val.val; "
                                   "_t->array_types[_slot] = _val.type; clx::table_hint_on_array_write(_t, _slot, _val.type); "
                                   "} else [[unlikely]] { clx::table_set(L, clx::LValue(clx::ValueType::Table, _t), _key, _val); } }\n";
                        } else {
                            out << "clx::table_set(L, ";
                            emit_node(t_node.as.table_access.table);
                            out << ", ";
                            emit_node(key_idx);
                            out << ", ";
                            if (v_count > 0)
                                emit_node(ctx.block_statements[first_v]);
                            else
                                out << "clx::LValue()";
                            out << ");\n";
                        }
                    }
                }
            }
        }
        return;
    }

    bool _single_emit = false;
    if (last_is_call && tuple_fill_n == 0) {
        bool _mret_hoisted = false;
        for (uint32_t _j = 0; _j < t_count; ++_j) {
            uint32_t _t_idx = ctx.block_statements[first_t + _j];
            if (_t_idx >= ctx.nodes.size() || ctx.nodes[_t_idx].type != NodeType::Identifier)
                continue;
            std::string_view _nm(ctx.nodes[_t_idx].as.ident.name, ctx.nodes[_t_idx].as.ident.length);
            if (state.hoisted_locals.count(_nm)) {
                _mret_hoisted = true;
                break;
            }
        }
        _single_emit = single_adopt && !_mret_hoisted;
        if (!_mret_hoisted && !_single_emit)
            out << "clx::MultiValue _mret_" << node_idx << ";\n";
    }

    std::vector<bool> tmp_is_native(v_count, false);
    std::vector<bool> tmp_is_integer(v_count, false);
    if (v_count > 0) {
        if (!_plain_local_single)
            out << "size_t _rg_base_" << node_idx << " = _fr.mark();\n";
        for (size_t i = 0; i < v_count; ++i) {
            uint32_t v_idx = ctx.block_statements[first_v + i];

            bool intercepted = false;
            if (ctx.nodes[v_idx].type == NodeType::FunctionDef && i < t_count) {
                uint32_t t_idx = ctx.block_statements[first_t + i];
                if (ctx.nodes[t_idx].type == NodeType::Identifier && !ctx.nodes[t_idx].as.ident.is_global) {
                    std::string_view fname(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);

                    if (state.reassigned_vars.count(fname) == 0) {
                        bool fast_body = state.fast_body_funcs.count(fname) > 0;
                        bool mixed = fast_body && state.slow_call_funcs.count(fname) > 0;
                        bool is_fast = fast_body && !mixed;
                        if (!is_fast && state.native_direct_funcs.count(fname)) {
                            emit_native_impl_def(fname, v_idx);
                        }
                        auto _mmit = state.multi_native_return_counts.find(fname);
                        if (_mmit != state.multi_native_return_counts.end()) {
                            emit_multi_impl_def(fname, v_idx, _mmit->second);
                        }

                        if (is_fast) {
                            emit_fast_variant(fname, v_idx);

                            out << "auto _impl_" << fname
                                << " = [=](clx::LState* L, const clx::LValue* args, size_t arg_count) -> "
                                   "clx::MultiValue {\n    clx::Frame<16> _fr(L);\n";
                            bool _site3_masked = false;
                            if (state.int_returning_funcs.count(fname)) {
                                out << "    return clx::MultiValue(clx::LValue(static_cast<int64_t>(_fast_" << fname
                                    << "(_fr";
                            } else if (state.int_preserving_masks.count(fname)) {
                                out << "    bool _bflag = ";
                                uint32_t _m = state.int_preserving_masks.at(fname);
                                bool _any_f = false;
                                for (uint32_t p = 0; p < state.func_param_counts[fname] && p < 32; ++p) {
                                    if (!(_m & (1u << p)))
                                        continue;
                                    out << (_any_f ? " && " : "") << "(" << p << " < arg_count) && args[" << p
                                        << "].type == clx::ValueType::Int64";
                                    _any_f = true;
                                }
                                if (!_any_f)
                                    out << "false";
                                out << ";\n";
                                out << "    return clx::MultiValue(clx::num_box(_fast_" << fname << "(_fr";
                                _site3_masked = true;
                            } else {
                                out << "    return clx::MultiValue(clx::LValue(static_cast<double>(_fast_" << fname
                                    << "(_fr";
                            }
                            for (uint32_t a = 0; a < state.func_param_counts[fname]; ++a) {
                                out << ", (" << a << " < arg_count ? args[" << a << "].as_number() : 0.0)";
                            }
                            if (state.int_returning_funcs.count(fname))
                                out << "))));\n";
                            else if (_site3_masked)
                                out << "), _bflag));\n";
                            else
                                out << "))));\n";
                            out << "};\n";
                            state.fast_callables.insert(fname);
                        } else {
                            if (mixed) {
                                emit_fast_variant(fname, v_idx);
                                state.fast_callables.insert(fname);
                            }
                            out << "auto _impl_" << fname << " = ";
                            uint32_t _prev_gbf = state.generic_body_func;
                            if (mixed)
                                state.generic_body_func = v_idx;
                            state.emit_raw_lambda = true;
                            emit_node(v_idx);
                            state.emit_raw_lambda = false;
                            state.generic_body_func = _prev_gbf;
                            out << ";\n";
                        }

                        std::string cells_e = gc_cells_arg(std::string(fname), v_idx);
                        out << "clx::LValue _tmp_" << node_idx << "_" << i << " = L->create_closure_lua(_impl_" << fname
                            << ", static_cast<clx::LTable*>(" << env_cpp() << ".as_pointer())"
                            << (cells_e.empty() ? "" : ", " + cells_e);
                        if (function_fast_unwind_safe(v_idx))
                            out << ", true";
                        out << ");\n";
                        out << "_fr.push(_tmp_" << node_idx << "_" << i << ");\n";
                        state.direct_callables.insert(fname);
                        intercepted = true;
                    }
                }
            }

            if (intercepted)
                continue;

            if (i == v_count - 1 && last_is_call) {
                if (_single_emit) {
                    out << "clx::CallAdopt _ad_" << node_idx << ";\n";
                    out << "_ad_" << node_idx << ".value = ";
                    bool _saved_mv = state.expect_multivalue;
                    state.expect_multivalue = false;
                    emit_node(v_idx);
                    state.expect_multivalue = _saved_mv;
                    out << ";\n";
                    out << "_ad_" << node_idx << ".is_int = (_ad_" << node_idx << ".value.type == clx::ValueType::Int64);\n";
                    out << "_ad_" << node_idx << ".i64 = _ad_" << node_idx << ".is_int ? _ad_" << node_idx
                        << ".value.val.payload.i64 : 0;\n";
                    if (!_plain_local_single)
                        out << "_fr.push(_ad_" << node_idx << ".value);\n";
                } else {
                if (tuple_fill_n > 0) {
                    const auto &ce = ctx.nodes[v_idx].as.call_expr;
                    std::string_view _tfn(ctx.nodes[ce.target].as.ident.name, ctx.nodes[ce.target].as.ident.length);
                    out << "ClxTup" << tuple_fill_n << " _tup_" << node_idx << " = ";
                    emit_multi_call(_tfn, ce.first_arg, ce.arg_count);
                    out << ";\n";
                    continue;
                }

                const auto &lcnode = ctx.nodes[v_idx];
                bool lc_native = false;
                //------------------ unboxed trailing call: a triple overload with double-ready args bypasses boxing
                if (lcnode.type == NodeType::CallExpression && !dbl_self_ref(lcnode.as.call_expr.target)
                    && dbl_call_eligible(
                        lcnode.as.call_expr.target, lcnode.as.call_expr.first_arg, lcnode.as.call_expr.arg_count)) {
                    out << "_mret_" << node_idx << " = clx::MultiValue(";
                    try_emit_dbl_call(
                        lcnode.as.call_expr.target, lcnode.as.call_expr.first_arg, lcnode.as.call_expr.arg_count);
                    out << ");\n";
                    lc_native = true;
                }
                if (!lc_native && lcnode.type == NodeType::CallExpression
                    && native_call_eligible(
                        lcnode.as.call_expr.target, lcnode.as.call_expr.first_arg, lcnode.as.call_expr.arg_count)) {
                    out << "_mret_" << node_idx << " = ";
                    lc_native = try_emit_native_call(
                        lcnode.as.call_expr.target, lcnode.as.call_expr.first_arg, lcnode.as.call_expr.arg_count, true);
                    out << ";\n";
                }
                if (!lc_native) {
                    state.expect_multivalue = true;
                    out << "_mret_" << node_idx << " = ";
                    emit_node(v_idx);
                    out << ";\n";
                    state.expect_multivalue = false;
                }
                if (single_adopt) {
                    out << "auto _ad_" << node_idx << " = clx::adopt_call_result(_fr, _mret_" << node_idx << ");\n";
                } else {
                out << "for (size_t _rg_mri = 0; _rg_mri < _mret_" << node_idx << ".count; ++_rg_mri) {\n";
                out << "_fr.push(_mret_" << node_idx << "[_rg_mri]);\n";
                out << "}\n";
                }
                }
            } else {
                bool t_is_n = false;
                bool v_is_n = yields_number(ctx, state, v_idx, nullptr, state.current_fast_func);
                std::string_view decl_target;
                if (i < t_count) {
                    uint32_t t_idx = ctx.block_statements[first_t + i];
                    if (ctx.nodes[t_idx].type == NodeType::Identifier) {
                        decl_target
                            = std::string_view(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
                        t_is_n = std::find(state.native_numbers.begin(), state.native_numbers.end(), decl_target)
                            != state.native_numbers.end();
                    }
                }

                //------------------ a local later reassigned to a non-number must stay boxed
                if (v_is_n && !decl_target.empty()
                    && var_reassigned_non_number(decl_target, state.current_func_body, v_idx))
                    v_is_n = false;

                if (v_is_n)
                    t_is_n = true;

                if (t_is_n && v_is_n) {
                    tmp_is_native[i] = true;
                    std::string_view tname;
                    if (i < t_count) {
                        uint32_t t_idx2 = ctx.block_statements[first_t + i];
                        if (ctx.nodes[t_idx2].type == NodeType::Identifier)
                            tname
                                = std::string_view(ctx.nodes[t_idx2].as.ident.name, ctx.nodes[t_idx2].as.ident.length);
                    }
                    bool is_int_tmp = !tname.empty() && state.native_integers.count(tname) > 0;
                    if (!is_int_tmp) {
                        is_int_tmp = clx::is_purely_integer_expr(ctx, state, v_idx)
                            && !var_reassigned_non_int(tname, state.current_func_body, v_idx);
                    }
                    if (is_int_tmp) {
                        tmp_is_integer[i] = true;
                        out << "int64_t _tmp_" << node_idx << "_" << i << " = ";
                        //------------------ a value the int flag proves integer takes its exact int64 form: 2^63 wraps through the double slot
                        bool exact = false;
                        std::string exact_v = int_flag_expr(v_idx, 1) == "true" ? int_value_expr(v_idx, 1, &exact) : "";
                        if (exact)
                            out << exact_v;
                        else
                            emit_native(v_idx);
                    } else {
                        out << "double _tmp_" << node_idx << "_" << i << " = ";
                        emit_native(v_idx);
                    }
                    out << ";\n";
                } else {
                    out << "clx::LValue _tmp_" << node_idx << "_" << i << " = ";
                    emit_node(v_idx);
                    out << ";\n";
                    if (!_plain_local_single)
                        out << "_fr.push(_tmp_" << node_idx << "_" << i << ");\n";
                }
            }
        }
        if (!_plain_local_single)
            out << "size_t _rg_mid_" << node_idx << " = _fr.mark();\n";
    }

    //------------------ conflicting multiple assignment: a target reading a name this statement assigns is snapshotted first
    std::map<size_t, std::pair<std::string, std::string>> conflict_temps;
    if (!is_local && !is_global && t_count > 1) {
        std::set<std::string_view> earlier_names;
        std::function<bool(uint32_t, int)> refs_earlier = [&](uint32_t n_idx, int depth) -> bool {
            if (depth > 4 || n_idx >= ctx.nodes.size())
                return false;
            const auto &nn = ctx.nodes[n_idx];
            if (nn.type == NodeType::Identifier)
                return earlier_names.count(std::string_view(nn.as.ident.name, nn.as.ident.length)) > 0;
            if (nn.type == NodeType::TableAccess)
                return refs_earlier(nn.as.table_access.table, depth + 1)
                    || refs_earlier(nn.as.table_access.key, depth + 1);
            if (nn.type == NodeType::BinaryOp)
                return refs_earlier(nn.as.bin_op.left, depth + 1) || refs_earlier(nn.as.bin_op.right, depth + 1);
            if (nn.type == NodeType::UnaryOp)
                return refs_earlier(nn.as.unary_op.expr, depth + 1);
            if (nn.type == NodeType::ParenExpression)
                return refs_earlier(nn.as.paren_expr.expr, depth + 1);
            return false;
        };
        for (size_t i = 0; i < t_count; ++i) {
            uint32_t t_idx = ctx.block_statements[first_t + i];
            const auto &tn = ctx.nodes[t_idx];
            if (tn.type == NodeType::Identifier)
                earlier_names.insert(std::string_view(tn.as.ident.name, tn.as.ident.length));
            if (tn.type != NodeType::TableAccess || earlier_names.empty())
                continue;
            if (!refs_earlier(tn.as.table_access.table, 0) && !refs_earlier(tn.as.table_access.key, 0))
                continue;
            std::string tbl_tmp = "_ct_" + std::to_string(node_idx) + "_" + std::to_string(i);
            std::string key_tmp = "_ck_" + std::to_string(node_idx) + "_" + std::to_string(i);
            out << "clx::LValue " << tbl_tmp << " = ";
            emit_node(tn.as.table_access.table);
            out << ";\n_fr.push(" << tbl_tmp << ");\n";
            out << "clx::LValue " << key_tmp << " = ";
            emit_node(tn.as.table_access.key);
            out << ";\n_fr.push(" << key_tmp << ");\n";
            conflict_temps[i] = { tbl_tmp, key_tmp };
        }
    }

    if (is_local) {
        std::set<std::string_view> seen_in_decl;
        for (size_t i = 0; i < t_count; ++i) {
            uint32_t t_idx = ctx.block_statements[first_t + i];
            std::string_view name(ctx.nodes[t_idx].as.ident.name, ctx.nodes[t_idx].as.ident.length);
            if (!seen_in_decl.insert(name).second)
                continue;
            bool in_native = std::find(state.native_numbers.begin(), state.native_numbers.end(), name)
                != state.native_numbers.end();
            bool val_is_native = (i < v_count && tmp_is_native[i]);
            //------------------ _ENV stays a boxed LValue: global access goes through it and a native slot cannot be indexed
            bool is_n = name != "_ENV"
                && (in_native || val_is_native
                    || (tuple_fill_n > 0 && i + 1 >= v_count && i + 1 < v_count + tuple_fill_n));
            bool is_cap = ctx.nodes[t_idx].as.ident.is_captured;
            bool site_b_created_csnap = false;

            if (is_cap) {
                if (state.constant_upvalues.count(name)) {
                    if (!state.hoisted_locals.count(name)) {
                        out << "clx::LValue l_" << name << ";\n";
                        out << "_fr.push(l_" << name << ");\n";
                        if (!state.pure_numeric_arrays.count(name)) {
                            out << "auto l_" << name << "_csnap = clx::make_upvalue(clx::LValue());\n";
                            state.const_snapshot_cells.push_back(std::string(name));
                            site_b_created_csnap = true;
                        }
                    }
                    locals.push_back({ name, false });
                    locals.back().has_csnap = site_b_created_csnap;
                } else {
                    if (!state.hoisted_locals.count(name)) {
                        out << "clx::LUpValue l_" << name << ";\n";
                        out << "l_" << name << " = clx::make_upvalue(clx::LValue());\n";
                        out << "_fr.push(*l_" << name << ");\n";
                    }
                    locals.push_back({ name, true });
                }
            } else if (is_n) {
                if (!in_native)
                    state.native_numbers.push_back(name);
                bool is_shadow_decl = false;
                for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
                    if (it->name == name) {
                        is_shadow_decl = true;
                        break;
                    }
                }
                uint32_t v_init = (v_count > 0 && i < v_count && first_v + i < ctx.block_statements.size())
                    ? ctx.block_statements[first_v + i]
                    : 0xFFFFFFFF;
                bool init_is_int = (v_init == 0xFFFFFFFF) || clx::is_purely_integer_expr(ctx, state, v_init);
                if (!init_is_int)
                    state.native_integers.erase(std::string(name));
                bool is_int_var = init_is_int && state.native_integers.count(name) > 0;
                if (!is_int_var && !is_shadow_decl && v_count > 0) {
                    uint32_t v_idx_check = v_init;
                    if (clx::is_purely_integer_expr(ctx, state, v_idx_check)
                        && !var_reassigned_non_int(name, state.current_func_body, v_idx_check)) {
                        is_int_var = true;
                        state.native_integers.insert(std::string(name));
                    }
                }
                if (!state.hoisted_locals.count(name)) {
                    if (is_int_var) {
                        out << "int64_t l_" << name << ";\n";
                        out << "l_" << name << " = INT64_C(0);\n";
                    } else {
                        out << "double l_" << name << ";\n";
                        out << "bool _intf_l_" << name << " = false;\n";
                        out << "int64_t _ii_l_" << name << " = 0;\n";
                        out << "l_" << name << " = 0.0;\n";
                    }
                }
                locals.push_back({ name, false });
                locals.back().is_native_int = is_int_var;
                locals.back().has_intf = !is_int_var;
                locals.back().has_ii = !is_int_var;
            } else {
                if (!state.hoisted_locals.count(name)) {
                    out << "clx::LValue l_" << name << ";\n";
                    out << "_fr.push(l_" << name << ");\n";
                }
                if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                    && !state.module_string_builders.count(name)) {
                    out << "clx::StringBuilder sb_" << name << ";\n";
                }
                locals.push_back({ name, false });
                if (state.string_builders.count(name) && !state.global_string_builders.count(name)
                    && !state.module_string_builders.count(name)) {
                    locals.back().has_sb = true;
                }
            }
        }
    }

    for (size_t i = 0; i < t_count; ++i) {
        std::string val_str;
        std::string num_str;
        bool val_is_number = false;
        bool tuple_here = (tuple_fill_n > 0 && i + 1 >= v_count && i + 1 < v_count + tuple_fill_n);
        if (tuple_here) {
            uint32_t _tk = static_cast<uint32_t>(i) - (v_count - 1);
            num_str = "_tup_" + std::to_string(node_idx) + ".v" + std::to_string(_tk);
            val_str = "clx::LValue(static_cast<double>(" + num_str + "))";
            val_is_number = true;
        }
        if (!tuple_here && i < v_count) {
            uint32_t vv = ctx.block_statements[first_v + i];
            if (vv < ctx.nodes.size() && yields_number(ctx, state, vv, nullptr, state.current_fast_func))
                val_is_number = true;
        }

        if (tuple_here) {
        } else if (i < v_count) {
            if (i == v_count - 1 && last_is_call) {
                //------------------ a trailing call may return 0 values, so the first-slot read is guarded to give nil, not a stale slot
                if (single_adopt) {
                    val_str = "_ad_" + std::to_string(node_idx) + ".value";
                    num_str = val_str + ".as_number()";
                } else {
                    val_str = "((0 < _mret_" + std::to_string(node_idx) + ".count) ? _mret_" + std::to_string(node_idx)
                        + "[0] : clx::LValue())";
                num_str = val_str + ".as_number()";
                }
            } else {
                if (tmp_is_native[i]) {
                    num_str = "_tmp_" + std::to_string(node_idx) + "_" + std::to_string(i);
                    if (tmp_is_integer[i]) {
                        val_str = "clx::LValue(static_cast<int64_t>(" + num_str + "))";
                    } else {
                        val_str = "clx::LValue(static_cast<double>(" + num_str + "))";
                    }
                } else {
                    val_str = "_tmp_" + std::to_string(node_idx) + "_" + std::to_string(i);
                    num_str = val_str + ".as_number()";
                }
            }
        } else if (last_is_call) {
            val_str = "(((" + std::to_string(i) + " - " + std::to_string(v_count - 1) + ") < _mret_"
                + std::to_string(node_idx) + ".count) ? _mret_" + std::to_string(node_idx) + "[" + std::to_string(i)
                + " - " + std::to_string(v_count - 1) + "] : clx::LValue())";
            num_str = val_str + ".as_number()";
        } else {
            val_str = "clx::LValue()";
            num_str = "0.0";
        }

        uint32_t t_idx = ctx.block_statements[first_t + i];
        const auto &t_node = ctx.nodes[t_idx];

        //------------------ integer locals take the Int64 payload: .as_number() rounds magnitudes above 2^53
        auto int_form = [](const std::string &num) {
            static const std::string k_num = ".as_number()";
            static const std::string k_int = ".as_integer()";
            if (num.size() >= k_num.size() && num.compare(num.size() - k_num.size(), k_num.size(), k_num) == 0) {
                std::string replaced = num;
                replaced.replace(num.size() - k_num.size(), k_num.size(), k_int);
                return replaced;
            }
            return num;
        };

        if (t_node.type == NodeType::Identifier) {
            std::string_view name(t_node.as.ident.name, t_node.as.ident.length);
            bool is_n = std::find(state.native_numbers.begin(), state.native_numbers.end(), name)
                != state.native_numbers.end();
            bool is_boxed = false;
            //------------------ see emitAssignmentLike: a `global` target never uses a local slot
            bool is_loc = is_global ? false : this->is_local(name, is_boxed);

            if (is_local || is_loc) {
                if (is_local && is_boxed)
                    out << "clx::upval_store(l_" << name << ", " << val_str << ");\n";
                else if (!is_local && is_boxed)
                    out << "clx::upval_store(l_" << name << ", " << val_str << ");\n";
                else if (is_n && !is_boxed && state.native_integers.count(name) > 0)
                    out << "l_" << name << " = " << int_form(num_str) << ";\n";
                else if (is_n)
                    out << "l_" << name << " = " << num_str << ";\n";
                else
                    out << "l_" << name << " = " << val_str << ";\n";
                if (is_n && !is_boxed && state.native_integers.count(name) == 0) {
                    for (auto sit = locals.rbegin(); sit != locals.rend(); ++sit) {
                        if (sit->name != name)
                            continue;
                        if (sit->has_intf) {
                            if (tuple_fill_n > 0 && i + 1 >= v_count && i + 1 < v_count + tuple_fill_n) {
                                out << "_intf_l_" << name << " = false;\n";
                                if (sit->has_ii)
                                    out << "_ii_l_" << name << " = 0;\n";
                            } else if (i < v_count && tmp_is_native[i]) {
                                if (tmp_is_integer[i]) {
                                    out << "_intf_l_" << name << " = true;\n";
                                    if (sit->has_ii)
                                        out << "_ii_l_" << name << " = " << int_form(num_str) << ";\n";
                                } else {
                                    out << "_intf_l_" << name << " = false;\n";
                                    if (sit->has_ii)
                                        out << "_ii_l_" << name << " = 0;\n";
                                }
                            } else if (last_is_call && i + 1 >= v_count) {
                                if (single_adopt) {
                                    out << "_intf_l_" << name << " = _ad_" << node_idx << ".is_int;\n";
                                    if (sit->has_ii)
                                        out << "_ii_l_" << name << " = _ad_" << node_idx << ".i64;\n";
                                } else {
                                std::string mi = std::to_string(i) + " - " + std::to_string(v_count - 1);
                                out << "_intf_l_" << name << " = ((" << mi << ") < _mret_" << node_idx
                                    << ".count && _mret_" << node_idx << "[" << mi
                                    << "].type == clx::ValueType::Int64);\n";
                                if (sit->has_ii)
                                        out << "_ii_l_" << name << " = _intf_l_" << name << " ? _mret_" << node_idx
                                            << "[" << mi << "].val.payload.i64 : 0;\n";
                                }
                            } else if (i >= v_count) {
                                out << "_intf_l_" << name << " = false;\n";
                                if (sit->has_ii)
                                    out << "_ii_l_" << name << " = 0;\n";
                            } else {
                                uint32_t fv = ctx.block_statements[first_v + i];
                                out << "_intf_l_" << name << " = (" << int_flag_expr(fv, 1) << ");\n";
                                if (sit->has_ii)
                                    out << "_ii_l_" << name << " = "
                                        << int_shadow_expr(fv, "_intf_l_" + std::string(name)) << ";\n";
                            }
                        }
                        break;
                    }
                }
                if (!is_n
                    && std::find_if(state.const_snapshot_cells.begin() + csnap_base, state.const_snapshot_cells.end(),
                           [&](const std::string &n) { return n == name; })
                        != state.const_snapshot_cells.end())
                    out << "*l_" << name << "_csnap = l_" << name << ";\n";
            } else if (is_global && v_count == 0) {
            } else if (t_node.as.ident.is_global) {
                if (name == "_ENV")
                    out << "clx::set_env_value(L, " << env_cpp() << ", " << val_str << ");\n";
                else
                    out << "clx::set_env_var_key(L, " << env_cpp() << ", cstr_[" << state.string_pool_index.at(name)
                        << "], "
                        << val_str << ");\n";
            } else {
                size_t idx = state.string_pool_index.at(name);
                out << "L->_G->settable(cstr_[" << idx << "], " << val_str << ");\n";
            }
        } else if (t_node.type == NodeType::TableAccess) {
            auto _cf = conflict_temps.find(i);
            if (_cf != conflict_temps.end()) {
                out << "clx::table_set(L, " << _cf->second.first << ", " << _cf->second.second << ", " << val_str
                    << ");\n";
                continue;
            }
            std::string_view t_name;
            if (ctx.nodes[t_node.as.table_access.table].type == NodeType::Identifier) {
                t_name = std::string_view(ctx.nodes[t_node.as.table_access.table].as.ident.name,
                    ctx.nodes[t_node.as.table_access.table].as.ident.length);
            }

            bool _struct_done = false;
            bool _elem_done = false;
            if (!t_name.empty() && i < v_count && t_node.as.table_access.key < ctx.nodes.size()
                && ctx.nodes[t_node.as.table_access.key].type == NodeType::String) {
                auto _wsit = state.struct_locals.find({ owner_of_node(state, t_idx), std::string(t_name) });
                if (_wsit != state.struct_locals.end()) {
                    const StructLocal &_sl = _wsit->second;
                    std::string_view _fk(ctx.nodes[t_node.as.table_access.key].as.string.text,
                        ctx.nodes[t_node.as.table_access.key].as.string.length);
                    for (size_t _fi = 0; _fi < _sl.fields.size(); ++_fi) {
                        if (_sl.fields[_fi] != _fk)
                            continue;
                        uint32_t _wv = ctx.block_statements[first_v + i];
                        bool _str_lit = _sl.kinds[_fi] == FieldKind::Str && _wv < ctx.nodes.size()
                            && ctx.nodes[_wv].type == NodeType::String;
                        if (_sl.kinds[_fi] == FieldKind::Str && !_str_lit)
                            break;
                        out << "l_" << t_name << "." << _sl.fields[_fi] << " = ";
                        if (_str_lit) {
                            out << "&cstr_["
                                << state.string_pool_index.at(
                                       std::string_view(ctx.nodes[_wv].as.string.text, ctx.nodes[_wv].as.string.length))
                                << "]";
                        } else if (_sl.kinds[_fi] == FieldKind::Int) {
                            out << "(" << val_str << ").as_integer()";
                        } else {
                            out << "(" << val_str << ").as_number()";
                        }
                        out << ";\n";
                        if (_sl.late[_fi])
                            out << "l_" << t_name << ".has_" << _sl.fields[_fi] << " = true;\n";
                        _struct_done = true;
                        break;
                    }
                }
            }
            if (!t_name.empty() && i < v_count && t_node.as.table_access.key < ctx.nodes.size()
                && ctx.nodes[t_node.as.table_access.key].type == NodeType::String) {
                uint32_t _efi = 0;
                const StructArrayElem *_ee = struct_array_elem_field(
                    ctx, state, owner_of_node(state, t_idx), t_name, t_node.as.table_access.key, _efi);
                if (_ee) {
                    bool _int_field = _efi < _ee->kinds.size() && _ee->kinds[_efi] == FieldKind::Int;
                    out << "l_" << t_name << "->" << _ee->fields[_efi] << " = (" << val_str << ")"
                        << (_int_field ? ".as_integer();\n" : ".as_number();\n");
                    _elem_done = true;
                }
            }

            std::string _hpt = hoisted_table_ptr(t_node.as.table_access.table);
            if (_struct_done || _elem_done) {
            } else if (!t_name.empty() && state.pure_numeric_arrays.count(t_name)) {
                out << "l_" << t_name << "[";
                emit_pure_array_write_index(t_node.as.table_access.key);
                out << "] = " << num_str << ";\n";
            } else if (state.bce_safe_nodes.count(t_idx)) {
                out << "{ ";
                if (!_hpt.empty()) {
                    out << "clx::LTable* _t" << t_idx << " = " << _hpt << ";";
                } else {
                    out << "clx::LValue _tb" << t_idx << " = ";
                    emit_node(t_node.as.table_access.table);
                    out << "; if (_tb" << t_idx << ".type != clx::ValueType::Table) clx::throw_index_error(L, _tb"
                        << t_idx << "); clx::LTable* _t" << t_idx << " = static_cast<clx::LTable*>(_tb" << t_idx
                        << ".as_pointer());";
                }
                std::string _kiv = int_key_expr(t_node.as.table_access.key);
                std::string _fk;
                if (!_kiv.empty()) {
                    out << " int64_t _ki" << t_idx << " = " << _kiv << "; size_t _k" << t_idx
                        << " = static_cast<size_t>(_ki" << t_idx << "); if ((static_cast<uint64_t>(_ki" << t_idx
                        << ") - 1) < _t" << t_idx << "->array_cap && ((_k" << t_idx << " - 1 < _t" << t_idx
                        << "->array_size && _t" << t_idx << "->array_types[_k" << t_idx
                        << " - 1] != clx::ValueType::Nil) || !clx::table_has_newindex(L, _t" << t_idx
                        << "))) [[likely]] { clx::LValue _sv" << t_idx << " = " << val_str << "; ";
                    _fk = "clx::LValue(_ki" + std::to_string(t_idx) + ")";
                } else {
                    out << " int64_t _ki" << t_idx << " = static_cast<int64_t>(";
                    emit_native(t_node.as.table_access.key);
                    out << "); size_t _k" << t_idx << " = (_ki" << t_idx << " >= 1) ? static_cast<size_t>(_ki" << t_idx
                        << ") : 0; if (_k" << t_idx << " != 0 && _k" << t_idx << " - 1 < _t" << t_idx
                        << "->array_cap && ((_k" << t_idx << " - 1 < _t" << t_idx << "->array_size && _t" << t_idx
                        << "->array_types[_k" << t_idx << " - 1] != clx::ValueType::Nil) || !clx::table_has_newindex(L, _t" << t_idx
                        << "))) [[likely]] { clx::LValue _sv" << t_idx
                        << " = " << val_str << "; ";
                    _fk = "clx::LValue(_ki" + std::to_string(t_idx) + ")";
                }
                if (!val_is_number)
                    out << "clx::gc_barrier_table(L, _t" << t_idx << ", _sv" << t_idx << "); ";
                out << "if (_k" << t_idx << " - 1 > _t" << t_idx << "->array_size) clx::table_fill_gap(_t" << t_idx
                    << ", _t" << t_idx << "->array_size, _k" << t_idx << " - 1); _t" << t_idx << "->array[_k" << t_idx
                    << " - 1] = _sv" << t_idx << ".val; _t" << t_idx << "->array_types[_k" << t_idx << " - 1] = _sv"
                    << t_idx << ".type; clx::table_hint_on_array_write(_t" << t_idx << ", _k" << t_idx
                    << " - 1, _sv" << t_idx << ".type); if (_k" << t_idx << " > _t" << t_idx << "->array_size) _t"
                    << t_idx << "->array_size = _k" << t_idx
                    << "; } else [[unlikely]] { clx::table_set(L, clx::LValue(clx::ValueType::Table, _t" << t_idx
                    << "), " << _fk << ", " << val_str << "); } }\n";
            } else {
                bool key_is_native = false;
                uint32_t k_idx = t_node.as.table_access.key;
                if (yields_number(ctx, state, k_idx, nullptr, state.current_fast_func))
                    key_is_native = true;

                if (key_is_native) {
                    out << "{ ";
                    if (!_hpt.empty()) {
                        out << "clx::LTable* _t = " << _hpt << ";";
                    } else {
                        out << "clx::LValue _b = ";
                        emit_node(t_node.as.table_access.table);
                        out << "; if (_b.type != clx::ValueType::Table) clx::throw_index_error(L, _b);";
                        out << " clx::LTable* _t = static_cast<clx::LTable*>(_b.as_pointer());";
                    }
                    //------------------ an integer key takes the slot guard directly: uint64_t(k - 1) rejects zero, negatives and huge keys
                    std::string _iv = int_key_expr(k_idx);
                    std::string _fk = _iv.empty() ? numeric_key_expr(k_idx, "_kdw") : std::string("clx::LValue(_ki)");
                    if (!_iv.empty()) {
                        out << " int64_t _ki = " << _iv
                            << "; size_t _k = static_cast<size_t>(_ki); if ((static_cast<uint64_t>(_ki) - 1) < _t->array_size && "
                               "(_t->array_types[_k - 1] != clx::ValueType::Nil || !clx::table_has_newindex(L, _t))) [[likely]] { clx::LValue _svw = "
                            << val_str << "; ";
                    } else {
                        out << " double _kdw = static_cast<double>(";
                        emit_native(k_idx);
                        out << "); size_t _k = clx::array_key(_kdw); if (_k != 0 && _k - 1 < _t->array_size && (_t->array_types[_k - 1] != clx::ValueType::Nil || !clx::table_has_newindex(L, _t))) [[likely]] { clx::LValue _svw = "
                            << val_str << "; ";
                    }
                    if (!val_is_number)
                        out << "clx::gc_barrier_table(L, _t, _svw); ";
                    out << "_t->array[_k - 1] = _svw.val; _t->array_types[_k - 1] = _svw.type; "
                           "clx::table_hint_on_array_write(_t, _k - 1, _svw.type); "
                           "} else [[unlikely]] { clx::table_set(L, clx::LValue(clx::ValueType::Table, _t), "
                        << _fk << ", " << val_str << "); } }\n";
                } else {
                    uint32_t kt2 = t_node.as.table_access.key;
                    if (kt2 < ctx.nodes.size() && ctx.nodes[kt2].type == NodeType::String) {
                        uint32_t tbl_idx = t_node.as.table_access.table;
                        bool tbl_is_stable
                            = tbl_idx < ctx.nodes.size() && ctx.nodes[tbl_idx].type == NodeType::Identifier;
                        bool is_known_field = false;
                        if (tbl_is_stable) {
                            std::string_view _tn(ctx.nodes[tbl_idx].as.ident.name, ctx.nodes[tbl_idx].as.ident.length);
                            std::string_view _kn(ctx.nodes[kt2].as.string.text, ctx.nodes[kt2].as.string.length);
                            auto _it = state.numeric_table_fields.find(
                                { owner_of_node(state, state.current_func_body), _tn });
                            if (_it != state.numeric_table_fields.end() && _it->second.count(_kn))
                                is_known_field = true;
                        }
                        size_t _cstr_idx = state.string_pool_index.at(
                            std::string_view(ctx.nodes[kt2].as.string.text, ctx.nodes[kt2].as.string.length));
                        if (is_known_field) {
                            out << "clx::table_set_direct(L, ";
                            emit_node(t_node.as.table_access.table);
                            out << ", cstr_[" << _cstr_idx << "], " << val_str << ");\n";
                        } else {
                            uint32_t _fsid = field_site_seq++;
                            out << "{ static thread_local clx::LTableFieldSite _fs" << _fsid << "{}; clx::table_set(L, ";
                            emit_node(t_node.as.table_access.table);
                            out << ", cstr_[" << _cstr_idx << "], " << val_str << ", &_fs" << _fsid << "); }\n";
                        }
                    } else {
                        out << "clx::table_set(L, ";
                        emit_node(t_node.as.table_access.table);
                        out << ", ";
                        emit_node(t_node.as.table_access.key);
                        out << ", " << val_str << ");\n";
                    }
                }
            }
        }
    }

    if (is_local) {
        for (size_t i = 0; i < t_count; ++i) {
            uint32_t t_idx = ctx.block_statements[first_t + i];
            const auto &t_node = ctx.nodes[t_idx];
            if (t_node.type == NodeType::Identifier && t_node.as.ident.attr == clx::Attribute::Close) {
                std::string_view name(t_node.as.ident.name, t_node.as.ident.length);
                bool is_n = std::find(state.native_numbers.begin(), state.native_numbers.end(), name)
                    != state.native_numbers.end();
                if (is_n) {
                    out << "clx::CloseGuard __cg_" << node_idx << "_" << i << "(L, clx::LValue(l_" << name << "), \""
                        << name << "\");\n";
                } else if (t_node.as.ident.is_captured) {
                    out << "clx::CloseGuard __cg_" << node_idx << "_" << i << "(L, *l_" << name << ", \"" << name
                        << "\");\n";
                } else {
                    out << "clx::CloseGuard __cg_" << node_idx << "_" << i << "(L, l_" << name << ", \"" << name
                        << "\");\n";
                }
            }
        }
    }

    if (v_count > 0 && !_plain_local_single) {
        out << "_fr.compact(_rg_base_" << node_idx << ", _rg_mid_" << node_idx << ");\n";
    }
}

//------------------ emitTableConstructor: handles NodeType::TableConstructor
void CodeEmitter::emitTableConstructor(const ASTNode &node, uint32_t node_idx) {
    bool _is_arena = state.current_arena_func != 0xFFFFFFFF && state.arena_safe_table_nodes.count(node_idx) > 0;
    uint32_t implicit_count = 0;
    uint32_t explicit_count = 0;
    bool any_direct_item = false;
    for (uint32_t i = 0; i < node.as.table_cons.count; ++i) {
        uint32_t k = ctx.block_statements[node.as.table_cons.first_item + i * 2];
        uint32_t v = ctx.block_statements[node.as.table_cons.first_item + i * 2 + 1];
        if (k != 0xFFFFFFFF) {
            ++explicit_count;
            continue;
        }
        ++implicit_count;
        bool final_multi = i == node.as.table_cons.count - 1
            && (ctx.nodes[v].type == NodeType::Vararg || ctx.nodes[v].type == NodeType::CallExpression);
        if (!final_multi)
            any_direct_item = true;
    }
    bool presize_ok = false;
    if (state.table_presize.count(node_idx)) {
        uint32_t nidx = state.table_presize[node_idx];
        auto check_declared = [&](auto &self, uint32_t ni) -> bool {
            if (ni >= ctx.nodes.size())
                return true;
            const auto &n = ctx.nodes[ni];
            if (n.type == NodeType::Identifier) {
                std::string_view nm(n.as.ident.name, n.as.ident.length);
                bool dummy = false;
                return this->is_local(nm, dummy);
            }
            if (n.type == NodeType::BinaryOp)
                return self(self, n.as.bin_op.left) && self(self, n.as.bin_op.right);
            if (n.type == NodeType::UnaryOp)
                return self(self, n.as.unary_op.expr);
            if (n.type == NodeType::Number || n.type == NodeType::Integer)
                return true;
            return false;
        };
        presize_ok = check_declared(check_declared, nidx);
    }
    bool can_direct = any_direct_item && !presize_ok && !_is_arena;
    out << "([&]() {\nclx::LValue _t = ";
    if (_is_arena) {
        out << "clx::arena_create_table(L, &_arena, ";
    } else {
        out << "L->create_table(";
    }
    if (presize_ok) {
        //------------------ a descending loop's limit is not an element count: a negative hint presizes to zero
        out << "clx::presize_hint(static_cast<double>(";
        emit_native(state.table_presize[node_idx]);
        out << "))";
    } else {
        out << implicit_count;
    }
    const bool table_needs_root = !_is_arena && node.as.table_cons.count != 0;
    if (_is_arena) {
        size_t hsize_pow2 = 8;
        while (hsize_pow2 < explicit_count)
            hsize_pow2 <<= 1;
        out << ", " << hsize_pow2 << ");\n";
    } else {
        out << ", " << explicit_count << ");\n";
        if (table_needs_root)
            out << "_fr.push(_t);\n";
    }
    if (can_direct)
        out << "clx::LTable* _ta = static_cast<clx::LTable*>(_t.as_pointer());\n";
    uint32_t implicit_seq = 0;
    for (uint32_t i = 0; i < node.as.table_cons.count; ++i) {
        uint32_t k = ctx.block_statements[node.as.table_cons.first_item + i * 2];
        uint32_t v = ctx.block_statements[node.as.table_cons.first_item + i * 2 + 1];
        bool final_multi = false;
        if (k == 0xFFFFFFFF) {
            ++implicit_seq;
            final_multi = i == node.as.table_cons.count - 1
                && (ctx.nodes[v].type == NodeType::Vararg || ctx.nodes[v].type == NodeType::CallExpression);
        }
        if (final_multi) {
            state.expect_multivalue = true;
            out << "clx::MultiValue _mret_" << node_idx << " = ";
            emit_node(v);
            out << ";\n";
            state.expect_multivalue = false;
            out << "for (size_t _vi = 0; _vi < _mret_" << node_idx << ".count; ++_vi) {\n";
            out << "  _fr.push(_mret_" << node_idx << "[_vi]);\n";
            out << "  static_cast<clx::LTable*>(_t.as_pointer())->settable(";
            out << "clx::LValue(static_cast<double>(" << implicit_seq << " + _vi)), _mret_" << node_idx << "[_vi]);\n";
            out << "  _fr.pop();\n";
            out << "}\n";
        } else if (k == 0xFFFFFFFF && can_direct) {
            out << "{ clx::LValue _tv = ";
            emit_node(v);
            out << "; _ta->array[" << (implicit_seq - 1) << "] = _tv.val; _ta->array_types["
                << (implicit_seq - 1) << "] = _tv.type; clx::table_hint_on_array_write(_ta, "
                << (implicit_seq - 1) << ", _tv.type); }\n";
        } else {
            out << "{\n";
            out << "clx::LValue _tv = ";
            emit_node(v);
            out << ";\n";
            out << "_fr.push(_tv);\n";
            if (k == 0xFFFFFFFF) {
                out << "static_cast<clx::LTable*>(_t.as_pointer())->settable(clx::LValue(static_cast<double>("
                    << implicit_seq << ")), _tv);\n";
            } else {
                out << "clx::LValue _tk = ";
                emit_node(k);
                out << ";\n";
                out << "static_cast<clx::LTable*>(_t.as_pointer())->settable(_tk, _tv);\n";
            }
            out << "_fr.pop();\n";
            out << "}\n";
        }
    }
    if (table_needs_root)
        out << "_fr.pop();\n";
    out << "return _t;\n}())";
}

}
