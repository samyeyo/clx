// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  structs.cpp · Struct Local Promotion       │
// └─────────────────────────────────────────────┘

#include "passes.h"
#include "analysis_state.h"
#include "optimizer.h"
#include "../syntax/nodes.h"
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace clx {

//------------------ kStructCppKeywords: field names that cannot be used as C++ struct members
static const std::set<std::string_view> kStructCppKeywords = {
    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case",
    "catch", "char", "char8_t", "char16_t", "char32_t", "class", "compl", "concept", "const", "consteval",
    "constexpr", "constinit", "const_cast", "continue", "co_await", "co_return", "co_yield", "decltype",
    "default", "delete", "do", "double", "dynamic_cast", "else", "enum", "explicit", "export", "extern",
    "false", "float", "for", "friend", "goto", "if", "inline", "int", "long", "mutable", "namespace",
    "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq", "private", "protected",
    "public", "register", "reinterpret_cast", "requires", "return", "short", "signed", "sizeof",
    "static", "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local",
    "throw", "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using", "virtual",
    "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
};

//------------------ valid_member_name: Lua field name usable directly as a C++ struct member
static bool valid_member_name(std::string_view nm)
{
    if (nm.empty())
        return false;
    char c0 = nm[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_'))
        return false;
    for (char c : nm) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return kStructCppKeywords.count(nm) == 0;
}

//------------------ StructCandidate: a local that passed qualification A-D, awaiting the kind fixpoint
struct StructCandidate {
    uint32_t owner = 0xFFFFFFFF;
    std::string name;
    uint32_t decl_stmt = 0xFFFFFFFF;
    uint32_t decl_ident = 0xFFFFFFFF;
    std::vector<std::string> fields;
    std::vector<bool> late;
    std::vector<uint32_t> ctor_values;
    std::vector<uint32_t> read_nodes;
    std::vector<std::string> read_fields;
    struct Write {
        uint32_t access;
        uint32_t value;
        std::string field;
    };
    std::vector<Write> writes;
};

//------------------ pass_struct_locals: promote record locals to native C++ struct types
void pass_struct_locals(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node)
{
    state.struct_locals.clear();
    state.struct_proven_reads.clear();
    state.struct_shapes.clear();
    if (ctx.nodes.empty() || root_node >= ctx.nodes.size())
        return;

    //------------------ parent map: mirrors traverse_node's edge list, recording each node's parent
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
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.value_count : n.as.assign.value_count);
            uint32_t f_value = (n.type == NodeType::LocalDecl)
                ? n.as.local_decl.first_value
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_value : n.as.assign.first_value);
            uint32_t id_count = (n.type == NodeType::LocalDecl)
                ? n.as.local_decl.ident_count
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.ident_count : n.as.assign.target_count);
            uint32_t f_ident = (n.type == NodeType::LocalDecl)
                ? n.as.local_decl.first_ident
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_ident : n.as.assign.first_target);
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
            if (n.as.if_stmt.else_block != 0xFFFFFFFF)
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

    //------------------ assignment-target set, per-owner decl counts, per-owner reassigned names
    std::vector<uint8_t> is_assign_target(ctx.nodes.size(), 0);
    std::vector<uint8_t> is_decl_ident(ctx.nodes.size(), 0);
    std::map<std::pair<uint32_t, std::string_view>, uint32_t> decl_counts;
    std::map<uint32_t, std::set<std::string_view>> reassigned;
    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        const auto &n = ctx.nodes[i];
        if (n.type == NodeType::Assignment) {
            for (uint32_t ti = 0; ti < n.as.assign.target_count; ++ti) {
                uint32_t tgt = ctx.block_statements[n.as.assign.first_target + ti];
                if (tgt >= ctx.nodes.size())
                    continue;
                is_assign_target[tgt] = 1;
                if (ctx.nodes[tgt].type == NodeType::Identifier)
                    reassigned[owner_of_node(state, tgt)].insert(
                        std::string_view(ctx.nodes[tgt].as.ident.name, ctx.nodes[tgt].as.ident.length));
            }
        } else if (n.type == NodeType::LocalDecl) {
            for (uint32_t ii = 0; ii < n.as.local_decl.ident_count; ++ii) {
                uint32_t idi = ctx.block_statements[n.as.local_decl.first_ident + ii];
                if (idi < ctx.nodes.size() && ctx.nodes[idi].type == NodeType::Identifier) {
                    is_decl_ident[idi] = 1;
                    decl_counts[{ owner_of_node(state, i),
                        std::string_view(ctx.nodes[idi].as.ident.name, ctx.nodes[idi].as.ident.length) }]++;
                }
            }
        } else if (n.type == NodeType::FunctionDef) {
            for (uint32_t pi = 0; pi < n.as.func_def.param_count; ++pi) {
                uint32_t pid = ctx.block_statements[n.as.func_def.first_param + pi];
                if (pid < ctx.nodes.size() && ctx.nodes[pid].type == NodeType::Identifier)
                    is_decl_ident[pid] = 1;
            }
            if (n.as.func_def.named_vararg_ident != 0xFFFFFFFF)
                is_decl_ident[n.as.func_def.named_vararg_ident] = 1;
        } else if (n.type == NodeType::ForStatement) {
            if (n.as.for_stmt.var_ident != 0xFFFFFFFF)
                is_decl_ident[n.as.for_stmt.var_ident] = 1;
        } else if (n.type == NodeType::GenericForStatement) {
            for (uint32_t vi = 0; vi < n.as.generic_for.var_count; ++vi) {
                uint32_t vid = ctx.block_statements[n.as.generic_for.first_var + vi];
                if (vid < ctx.nodes.size())
                    is_decl_ident[vid] = 1;
            }
        }
    }

    //------------------ identifier nodes indexed by name for the usage scan
    std::unordered_map<std::string_view, std::vector<uint32_t>> idents_by_name;
    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        if (ctx.nodes[i].type == NodeType::Identifier)
            idents_by_name[std::string_view(ctx.nodes[i].as.ident.name, ctx.nodes[i].as.ident.length)].push_back(i);
    }

    //------------------ qualification A-D over every `local p = {..}` declaration
    std::vector<StructCandidate> cands;
    for (uint32_t di = 0; di < ctx.nodes.size(); ++di) {
        const auto &nd = ctx.nodes[di];
        if (nd.type != NodeType::LocalDecl)
            continue;
        if (nd.as.local_decl.ident_count != 1 || nd.as.local_decl.value_count != 1)
            continue;
        uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident];
        uint32_t vi = ctx.block_statements[nd.as.local_decl.first_value];
        if (idi >= ctx.nodes.size() || ctx.nodes[idi].type != NodeType::Identifier)
            continue;
        const auto &idn = ctx.nodes[idi];
        if (idn.as.ident.is_global || idn.as.ident.is_captured)
            continue;
        if (vi >= ctx.nodes.size() || ctx.nodes[vi].type != NodeType::TableConstructor)
            continue;
        uint32_t owner = owner_of_node(state, di);
        std::string_view nm(idn.as.ident.name, idn.as.ident.length);
        if (state.goto_crossed_locals.count(nm))
            continue;
        auto dcit = decl_counts.find({ owner, nm });
        if (dcit == decl_counts.end() || dcit->second != 1)
            continue;
        auto rit = reassigned.find(owner);
        if (rit != reassigned.end() && rit->second.count(nm))
            continue;

        //------------------ A: only distinct string-literal keys, no positional items
        const auto &tc = ctx.nodes[vi].as.table_cons;
        StructCandidate c;
        c.owner = owner;
        c.name = std::string(nm);
        c.decl_stmt = di;
        c.decl_ident = idi;
        bool ok = true;
        std::set<std::string_view> ctor_seen;
        std::vector<std::string_view> ctor_names;
        for (uint32_t k = 0; k < tc.count && ok; ++k) {
            uint32_t ki = ctx.block_statements[tc.first_item + k * 2];
            uint32_t val = ctx.block_statements[tc.first_item + k * 2 + 1];
            if (ki == 0xFFFFFFFF || ki >= ctx.nodes.size() || ctx.nodes[ki].type != NodeType::String) {
                ok = false;
                break;
            }
            std::string_view fn(ctx.nodes[ki].as.string.text, ctx.nodes[ki].as.string.length);
            if (!ctor_seen.insert(fn).second) {
                ok = false;
                break;
            }
            ctor_names.push_back(fn);
            c.ctor_values.push_back(val);
        }
        if (!ok)
            continue;

        //------------------ C: every use is a literal-key `p.f` read or `p.f = ...` write target
        std::vector<StructCandidate::Write> writes;
        std::vector<uint32_t> reads;
        std::vector<std::string> read_fields;
        auto uit = idents_by_name.find(nm);
        if (uit != idents_by_name.end()) {
            for (uint32_t u : uit->second) {
                if (u == idi || is_decl_ident[u] || owner_of_node(state, u) != owner)
                    continue;
                //------------------ a use inside the ctor initializer reads an outer variable of the same name
                for (uint32_t cur = u; cur != 0xFFFFFFFF && cur != di; cur = parent[cur]) {
                    if (cur == vi) {
                        ok = false;
                        break;
                    }
                }
                if (!ok)
                    break;
                if (parent[u] >= ctx.nodes.size()) {
                    ok = false;
                    break;
                }
                uint32_t par = parent[u];
                const auto &pn = ctx.nodes[par];
                if (pn.type != NodeType::TableAccess || pn.as.table_access.table != u) {
                    ok = false;
                    break;
                }
                uint32_t key = pn.as.table_access.key;
                if (key >= ctx.nodes.size() || ctx.nodes[key].type != NodeType::String) {
                    ok = false;
                    break;
                }
                std::string_view fn(ctx.nodes[key].as.string.text, ctx.nodes[key].as.string.length);
                if (is_assign_target[par]) {
                    uint32_t an = parent[par];
                    if (an >= ctx.nodes.size() || ctx.nodes[an].type != NodeType::Assignment) {
                        ok = false;
                        break;
                    }
                    const auto &asg = ctx.nodes[an].as.assign;
                    uint32_t val = 0xFFFFFFFF;
                    for (uint32_t ti = 0; ti < asg.target_count; ++ti) {
                        if (ctx.block_statements[asg.first_target + ti] == par) {
                            val = (ti < asg.value_count) ? ctx.block_statements[asg.first_value + ti] : 0xFFFFFFFF;
                            break;
                        }
                    }
                    writes.push_back({ par, val, std::string(fn) });
                } else {
                    reads.push_back(par);
                    read_fields.push_back(std::string(fn));
                }
            }
        }
        if (!ok)
            continue;
        if (reads.empty() && writes.empty())
            continue;

        //------------------ source order for writes (node index) and the full ordered field set
        for (size_t i = 1; i < writes.size(); ++i) {
            auto w = writes[i];
            size_t j = i;
            while (j > 0 && writes[j - 1].access > w.access) {
                writes[j] = writes[j - 1];
                --j;
            }
            writes[j] = w;
        }
        c.writes = std::move(writes);
        c.read_nodes = std::move(reads);
        c.read_fields = std::move(read_fields);

        std::vector<std::string_view> all(ctor_names);
        std::vector<bool> late_all(ctor_names.size(), false);
        std::set<std::string_view> late_seen;
        for (auto &w : c.writes) {
            if (ctor_seen.count(w.field))
                continue;
            if (!late_seen.insert(w.field).second)
                continue;
            all.push_back(w.field);
            late_all.push_back(true);
        }
        std::set<std::string_view> all_seen;
        for (auto f : all) {
            if (!all_seen.insert(f).second) {
                ok = false;
                break;
            }
        }
        if (!ok)
            continue;

        //------------------ phantom reads: a read of a field never constructed or written would hit the generic table path; reject
        for (auto &rf : c.read_fields) {
            if (!all_seen.count(rf)) {
                ok = false;
                break;
            }
        }
        if (!ok)
            continue;

        //------------------ member-name validity and has_f prefix collisions
        bool members_ok = true;
        std::set<std::string> members;
        for (size_t i = 0; i < all.size(); ++i) {
            if (!valid_member_name(all[i])) {
                members_ok = false;
                break;
            }
            if (!members.insert(std::string(all[i])).second) {
                members_ok = false;
                break;
            }
            if (late_all[i] && !members.insert("has_" + std::string(all[i])).second) {
                members_ok = false;
                break;
            }
        }
        if (!members_ok)
            continue;

        c.fields.reserve(all.size());
        for (auto f : all)
            c.fields.emplace_back(f);
        c.late = std::move(late_all);
        cands.push_back(std::move(c));
    }
    if (cands.empty())
        return;

    //------------------ late-field read presence: a write earlier in the same or an enclosing block proves it
    auto find_stmt_index = [&](uint32_t block, uint32_t stmt) -> uint32_t {
        const auto &b = ctx.nodes[block].as.block;
        for (uint32_t i = 0; i < b.count; ++i) {
            if (ctx.block_statements[b.first_statement + i] == stmt)
                return i;
        }
        return 0xFFFFFFFFu;
    };
    auto block_writes_field = [&](uint32_t block, uint32_t before, uint32_t owner, std::string_view nm,
        std::string_view fld) -> bool {
        const auto &b = ctx.nodes[block].as.block;
        for (uint32_t i = 0; i < before && i < b.count; ++i) {
            uint32_t st = ctx.block_statements[b.first_statement + i];
            if (st >= ctx.nodes.size() || ctx.nodes[st].type != NodeType::Assignment)
                continue;
            if (owner_of_node(state, st) != owner)
                continue;
            const auto &asg = ctx.nodes[st].as.assign;
            for (uint32_t ti = 0; ti < asg.target_count; ++ti) {
                uint32_t tg = ctx.block_statements[asg.first_target + ti];
                if (tg >= ctx.nodes.size() || ctx.nodes[tg].type != NodeType::TableAccess)
                    continue;
                const auto &ta = ctx.nodes[tg].as.table_access;
                if (ta.table >= ctx.nodes.size() || ctx.nodes[ta.table].type != NodeType::Identifier)
                    continue;
                if (ta.key >= ctx.nodes.size() || ctx.nodes[ta.key].type != NodeType::String)
                    continue;
                if (std::string_view(ctx.nodes[ta.table].as.ident.name, ctx.nodes[ta.table].as.ident.length) != nm)
                    continue;
                if (std::string_view(ctx.nodes[ta.key].as.string.text, ctx.nodes[ta.key].as.string.length) != fld)
                    continue;
                return true;
            }
        }
        return false;
    };
    auto block_has_jump = [&](uint32_t block) -> bool {
        const auto &b = ctx.nodes[block].as.block;
        for (uint32_t i = 0; i < b.count; ++i) {
            uint32_t st = ctx.block_statements[b.first_statement + i];
            if (st < ctx.nodes.size()
                && (ctx.nodes[st].type == NodeType::GotoStatement || ctx.nodes[st].type == NodeType::LabelStatement))
                return true;
        }
        return false;
    };
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        StructCandidate &c = cands[ci];
        for (size_t ri = 0; ri < c.read_nodes.size(); ++ri) {
            std::string_view fld(c.read_fields[ri]);
            size_t fi = 0xFFFFFFFFu;
            for (size_t i = 0; i < c.fields.size(); ++i) {
                if (c.fields[i] == fld) {
                    fi = i;
                    break;
                }
            }
            if (fi == 0xFFFFFFFFu || !c.late[fi])
                continue;
            bool proven = false;
            uint32_t cur = c.read_nodes[ri];
            while (!proven && cur != 0xFFFFFFFF && cur < ctx.nodes.size()) {
                uint32_t p = parent[cur];
                if (p != 0xFFFFFFFF && p < ctx.nodes.size() && ctx.nodes[p].type == NodeType::Block) {
                    //------------------ a goto/label in a block on the path can jump over the write
                    if (block_has_jump(p))
                        break;
                    uint32_t si = find_stmt_index(p, cur);
                    if (si != 0xFFFFFFFFu && block_writes_field(p, si, c.owner, c.name, fld))
                        proven = true;
                }
                cur = p;
            }
            if (proven)
                state.struct_proven_reads.insert(c.read_nodes[ri]);
        }
    }

    //------------------ optimistic insert of every candidate; kinds commit monotonically (Unknown -> known only)
    for (auto &c : cands) {
        StructLocal sl;
        sl.fields = c.fields;
        sl.kinds.assign(c.fields.size(), FieldKind::Unknown);
        sl.late = c.late;
        sl.decl_node = c.decl_stmt;
        state.struct_locals[{ c.owner, c.name }] = std::move(sl);
    }

    auto field_kind = [&](uint32_t expr) -> FieldKind {
        if (expr == 0xFFFFFFFF || expr >= ctx.nodes.size())
            return FieldKind::Unknown;
        const auto &en = ctx.nodes[expr];
        if (en.type == NodeType::String)
            return FieldKind::Str;
        if (is_integer_typed_expr(ctx, state, expr))
            return FieldKind::Int;
        if (yields_number(ctx, state, expr, &sk.known_numbers))
            return FieldKind::Double;
        return FieldKind::Unknown;
    };
    auto reject = [&](StructCandidate &c) {
        state.struct_locals.erase({ c.owner, c.name });
    };
    auto find_field = [](const StructCandidate &c, std::string_view f) -> size_t {
        for (size_t i = 0; i < c.fields.size(); ++i) {
            if (c.fields[i] == f)
                return i;
        }
        return 0xFFFFFFFFu;
    };

    std::vector<uint8_t> alive(cands.size(), 1);
    size_t cap = cands.size() * 4 + 8;

    //------------------ Phase A: commit ctor seed kinds (iterate: ctor values may read other candidates' fields)
    size_t iter = 0;
    bool changed = true;
    while (changed && iter++ < cap) {
        changed = false;
        for (size_t ci = 0; ci < cands.size(); ++ci) {
            if (!alive[ci])
                continue;
            StructCandidate &c = cands[ci];
            auto sit = state.struct_locals.find({ c.owner, c.name });
            if (sit == state.struct_locals.end()) {
                alive[ci] = 0;
                continue;
            }
            std::vector<FieldKind> &kinds = sit->second.kinds;
            for (size_t i = 0; i < c.ctor_values.size(); ++i) {
                FieldKind k = field_kind(c.ctor_values[i]);
                if (k == FieldKind::Unknown)
                    continue;
                if (kinds[i] != k) {
                    kinds[i] = k;
                    changed = true;
                }
            }
        }
    }
    //------------------ ctor seeds that never resolved are permanently unknown -> reject
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        if (!alive[ci])
            continue;
        StructCandidate &c = cands[ci];
        auto sit = state.struct_locals.find({ c.owner, c.name });
        if (sit == state.struct_locals.end()) {
            alive[ci] = 0;
            continue;
        }
        bool unresolved = false;
        for (size_t i = 0; i < c.ctor_values.size(); ++i) {
            if (sit->second.kinds[i] == FieldKind::Unknown) {
                unresolved = true;
                break;
            }
        }
        if (unresolved) {
            reject(c);
            alive[ci] = 0;
        }
    }

    //------------------ Phase B: validate writes; a still-Unknown value is deferred, only stable mismatches reject
    std::vector<uint8_t> pending(cands.size(), 0);
    iter = 0;
    changed = true;
    while (changed && iter++ < cap) {
        changed = false;
        for (size_t ci = 0; ci < cands.size(); ++ci) {
            if (!alive[ci])
                continue;
            StructCandidate &c = cands[ci];
            auto sit = state.struct_locals.find({ c.owner, c.name });
            if (sit == state.struct_locals.end()) {
                alive[ci] = 0;
                pending[ci] = 0;
                continue;
            }
            std::vector<FieldKind> &kinds = sit->second.kinds;
            bool bad = false;
            bool deferred = false;
            for (auto &w : c.writes) {
                size_t fi = find_field(c, w.field);
                if (fi == 0xFFFFFFFFu) {
                    bad = true;
                    break;
                }
                FieldKind wk = field_kind(w.value);
                if (wk == FieldKind::Unknown) {
                    deferred = true;
                    continue;
                }
                if (kinds[fi] == FieldKind::Unknown) {
                    kinds[fi] = wk;
                    changed = true;
                } else if (kinds[fi] != wk) {
                    bad = true;
                    break;
                }
            }
            if (bad) {
                reject(c);
                alive[ci] = 0;
                pending[ci] = 0;
                changed = true;
                continue;
            }
            if (pending[ci] && !deferred)
                changed = true;
            pending[ci] = deferred ? 1 : 0;
        }
    }
    //------------------ write values that never resolved (or iteration cap) -> reject everything still pending
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        if (alive[ci] && pending[ci]) {
            reject(cands[ci]);
            alive[ci] = 0;
        }
    }

    //------------------ re-validate against the final state: a kind may come from a candidate rejected afterwards
    iter = 0;
    changed = true;
    while (changed && iter++ < cap) {
        changed = false;
        for (size_t ci = 0; ci < cands.size(); ++ci) {
            if (!alive[ci])
                continue;
            StructCandidate &c = cands[ci];
            auto sit = state.struct_locals.find({ c.owner, c.name });
            if (sit == state.struct_locals.end()) {
                alive[ci] = 0;
                continue;
            }
            std::vector<FieldKind> &kinds = sit->second.kinds;
            bool bad = false;
            for (size_t i = 0; i < c.ctor_values.size() && !bad; ++i) {
                if (field_kind(c.ctor_values[i]) != kinds[i])
                    bad = true;
            }
            for (auto &w : c.writes) {
                if (bad)
                    break;
                size_t fi = find_field(c, w.field);
                if (fi == 0xFFFFFFFFu || field_kind(w.value) == FieldKind::Unknown
                    || field_kind(w.value) != kinds[fi]) {
                    bad = true;
                    break;
                }
            }
            if (bad) {
                reject(c);
                alive[ci] = 0;
                changed = true;
            }
        }
    }

    //------------------ shape registration: one C++ struct type per distinct field/kind/late layout
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        if (!alive[ci])
            continue;
        StructCandidate &c = cands[ci];
        StructLocal &sl = state.struct_locals[{ c.owner, c.name }];
        std::string key = struct_shape_key(sl);
        if (state.struct_shapes.count(key))
            continue;
        StructShape ss;
        ss.fields = sl.fields;
        ss.kinds = sl.kinds;
        ss.late = sl.late;
        std::string tn = "S_";
        for (size_t i = 0; i < sl.fields.size(); ++i) {
            if (i)
                tn += "_";
            tn += sl.fields[i];
            tn += "_";
            tn += (sl.kinds[i] == FieldKind::Int ? 'i' : (sl.kinds[i] == FieldKind::Double ? 'd' : 's'));
            if (sl.late[i])
                tn += "_h";
        }
        bool dup = true;
        while (dup) {
            dup = false;
            for (auto &kv : state.struct_shapes) {
                if (kv.second.name == tn) {
                    tn += "_r";
                    dup = true;
                    break;
                }
            }
        }
        ss.name = tn;
        state.struct_shapes[key] = std::move(ss);
    }

    //------------------ promoted locals must not be hoisted or type-skipped as plain tables by codegen
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        if (alive[ci]) {
            state.table_typed_locals.erase(cands[ci].name);
        }
    }
}

//------------------ build_parent_map: node -> parent index, mirroring traverse_node's edge list
static std::vector<uint32_t> build_parent_map(const ASTContext &ctx, uint32_t root_node)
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
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.value_count : n.as.assign.value_count);
            uint32_t f_value = (n.type == NodeType::LocalDecl)
                ? n.as.local_decl.first_value
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_value : n.as.assign.first_value);
            uint32_t id_count = (n.type == NodeType::LocalDecl)
                ? n.as.local_decl.ident_count
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.ident_count : n.as.assign.target_count);
            uint32_t f_ident = (n.type == NodeType::LocalDecl)
                ? n.as.local_decl.first_ident
                : ((n.type == NodeType::GlobalDeclStatement) ? n.as.global_decl.first_ident : n.as.assign.first_target);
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
            if (n.as.if_stmt.else_block != 0xFFFFFFFF)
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
    return parent;
}

//------------------ simple_numeric_init: side-effect-free numeric expression, safe to evaluate twice
static bool simple_numeric_init(const ASTContext &ctx, uint32_t n)
{
    if (n == 0xFFFFFFFF || n >= ctx.nodes.size())
        return false;
    const auto &nd = ctx.nodes[n];
    if (nd.type == NodeType::Integer || nd.type == NodeType::Number)
        return true;
    if (nd.type == NodeType::Identifier)
        return !nd.as.ident.is_global;
    if (nd.type == NodeType::ParenExpression)
        return simple_numeric_init(ctx, nd.as.paren_expr.expr);
    if (nd.type == NodeType::UnaryOp)
        return nd.as.unary_op.op == static_cast<int>(UnaryOp::Minus)
            && simple_numeric_init(ctx, nd.as.unary_op.expr);
    if (nd.type == NodeType::BinaryOp) {
        int op = nd.as.bin_op.op;
        if (op != static_cast<int>(BinaryOp::Add) && op != static_cast<int>(BinaryOp::Sub)
            && op != static_cast<int>(BinaryOp::Mul) && op != static_cast<int>(BinaryOp::Div)
            && op != static_cast<int>(BinaryOp::Mod) && op != static_cast<int>(BinaryOp::Pow))
            return false;
        return simple_numeric_init(ctx, nd.as.bin_op.left) && simple_numeric_init(ctx, nd.as.bin_op.right);
    }
    return false;
}

//------------------ pass_struct_arrays: a file-scope array of records built from one constructor and read through element locals becomes a native C++ array of structs. Any use that does not fit the pattern keeps the whole table path.
void pass_struct_arrays(const ASTContext &ctx, AnalysisState &state, PassScratch &sk, uint32_t root_node)
{
    state.struct_arrays.clear();
    state.struct_array_bindings.clear();
    state.struct_array_elems.clear();
    if (ctx.nodes.empty() || root_node >= ctx.nodes.size())
        return;

    auto parent = build_parent_map(ctx, root_node);
    auto name_of = [&](uint32_t n) -> std::string_view {
        if (n >= ctx.nodes.size() || ctx.nodes[n].type != NodeType::Identifier)
            return {};
        return std::string_view(ctx.nodes[n].as.ident.name, ctx.nodes[n].as.ident.length);
    };

    std::set<uint32_t> decl_ident;
    std::map<std::string_view, std::vector<uint32_t>> decl_by_name;
    std::map<std::pair<uint32_t, std::string_view>, uint32_t> owner_decls;
    std::map<std::pair<uint32_t, std::string_view>, std::vector<uint32_t>> owner_locals;
    std::map<uint32_t, std::set<std::string_view>> reassigned;
    std::map<std::string_view, std::vector<uint32_t>> ident_uses;
    for (uint32_t i = 0; i < ctx.nodes.size(); ++i) {
        const auto &n = ctx.nodes[i];
        if (n.type == NodeType::Identifier) {
            ident_uses[name_of(i)].push_back(i);
        } else if (n.type == NodeType::LocalDecl) {
            for (uint32_t k = 0; k < n.as.local_decl.ident_count; ++k) {
                uint32_t id = ctx.block_statements[n.as.local_decl.first_ident + k];
                if (id >= ctx.nodes.size() || ctx.nodes[id].type != NodeType::Identifier)
                    continue;
                decl_ident.insert(id);
                std::string_view nm = name_of(id);
                decl_by_name[nm].push_back(id);
                owner_decls[{ owner_of_node(state, i), nm }]++;
                owner_locals[{ owner_of_node(state, i), nm }].push_back(i);
            }
        } else if (n.type == NodeType::FunctionDef) {
            for (uint32_t k = 0; k < n.as.func_def.param_count; ++k) {
                uint32_t id = ctx.block_statements[n.as.func_def.first_param + k];
                if (id >= ctx.nodes.size() || ctx.nodes[id].type != NodeType::Identifier)
                    continue;
                decl_ident.insert(id);
                std::string_view nm = name_of(id);
                decl_by_name[nm].push_back(id);
                owner_decls[{ i, nm }]++;
            }
            if (n.as.func_def.named_vararg_ident != 0xFFFFFFFF) {
                uint32_t id = n.as.func_def.named_vararg_ident;
                if (id < ctx.nodes.size() && ctx.nodes[id].type == NodeType::Identifier) {
                    decl_ident.insert(id);
                    decl_by_name[name_of(id)].push_back(id);
                }
            }
        } else if (n.type == NodeType::ForStatement) {
            uint32_t id = n.as.for_stmt.var_ident;
            if (id < ctx.nodes.size() && ctx.nodes[id].type == NodeType::Identifier) {
                decl_ident.insert(id);
                decl_by_name[name_of(id)].push_back(id);
                owner_decls[{ owner_of_node(state, i), name_of(id) }]++;
            }
        } else if (n.type == NodeType::GenericForStatement) {
            for (uint32_t k = 0; k < n.as.generic_for.var_count; ++k) {
                uint32_t id = ctx.block_statements[n.as.generic_for.first_var + k];
                if (id >= ctx.nodes.size() || ctx.nodes[id].type != NodeType::Identifier)
                    continue;
                decl_ident.insert(id);
                decl_by_name[name_of(id)].push_back(id);
                owner_decls[{ owner_of_node(state, i), name_of(id) }]++;
            }
        } else if (n.type == NodeType::Assignment) {
            for (uint32_t k = 0; k < n.as.assign.target_count; ++k) {
                uint32_t tgt = ctx.block_statements[n.as.assign.first_target + k];
                if (tgt < ctx.nodes.size() && ctx.nodes[tgt].type == NodeType::Identifier)
                    reassigned[owner_of_node(state, tgt)].insert(name_of(tgt));
            }
        }
    }

    auto find_func_decl = [&](std::string_view nm, uint32_t &fn_out, uint32_t &decl_out) -> bool {
        auto dit = decl_by_name.find(nm);
        if (dit == decl_by_name.end() || dit->second.size() != 1)
            return false;
        uint32_t id = dit->second.front();
        for (uint32_t li = 0; li < ctx.nodes.size(); ++li) {
            const auto &ln = ctx.nodes[li];
            if (ln.type != NodeType::LocalDecl || ln.as.local_decl.ident_count != 1
                || ln.as.local_decl.value_count != 1)
                continue;
            if (ctx.block_statements[ln.as.local_decl.first_ident] != id)
                continue;
            uint32_t v = ctx.block_statements[ln.as.local_decl.first_value];
            if (v >= ctx.nodes.size() || ctx.nodes[v].type != NodeType::FunctionDef)
                return false;
            fn_out = v;
            decl_out = li;
            return true;
        }
        return false;
    };

    auto function_only_called = [&](std::string_view nm) -> bool {
        auto uit = ident_uses.find(nm);
        if (uit == ident_uses.end())
            return true;
        for (uint32_t u : uit->second) {
            if (decl_ident.count(u))
                continue;
            uint32_t par = parent[u];
            if (par >= ctx.nodes.size() || ctx.nodes[par].type != NodeType::CallExpression
                || ctx.nodes[par].as.call_expr.target != u)
                return false;
        }
        return true;
    };

    auto arg_pos = [&](uint32_t call, uint32_t use) -> uint32_t {
        const auto &ce = ctx.nodes[call].as.call_expr;
        for (uint32_t i = 0; i < ce.arg_count; ++i) {
            if (ctx.block_statements[ce.first_arg + i] == use)
                return i;
        }
        return 0xFFFFFFFFu;
    };

    auto access_target_value = [&](uint32_t acc, uint32_t &val_out) -> bool {
        uint32_t tp = parent[acc];
        if (tp >= ctx.nodes.size() || ctx.nodes[tp].type != NodeType::Assignment)
            return false;
        const auto &asg = ctx.nodes[tp].as.assign;
        for (uint32_t ti = 0; ti < asg.target_count; ++ti) {
            if (ctx.block_statements[asg.first_target + ti] == acc) {
                val_out = (ti < asg.value_count) ? ctx.block_statements[asg.first_value + ti] : 0xFFFFFFFF;
                return true;
            }
        }
        return false;
    };

    for (uint32_t di = 0; di < ctx.nodes.size(); ++di) {
        const auto &nd = ctx.nodes[di];
        if (nd.type != NodeType::LocalDecl)
            continue;
        if (nd.as.local_decl.ident_count != 1 || nd.as.local_decl.value_count != 1)
            continue;
        if (owner_of_node(state, di) != 0xFFFFFFFF)
            continue;
        uint32_t idi = ctx.block_statements[nd.as.local_decl.first_ident];
        uint32_t vi = ctx.block_statements[nd.as.local_decl.first_value];
        if (idi >= ctx.nodes.size() || vi >= ctx.nodes.size())
            continue;
        if (ctx.nodes[idi].type != NodeType::Identifier || ctx.nodes[idi].as.ident.is_global
            || ctx.nodes[idi].as.ident.is_captured)
            continue;
        if (ctx.nodes[vi].type != NodeType::TableConstructor)
            continue;
        std::string_view arr_name = name_of(idi);
        if (arr_name.empty() || reassigned[0xFFFFFFFF].count(arr_name))
            continue;

        const auto &tc = ctx.nodes[vi].as.table_cons;
        if (tc.count == 0)
            continue;

        uint32_t first_call = ctx.block_statements[tc.first_item + 1];
        if (first_call >= ctx.nodes.size() || ctx.nodes[first_call].type != NodeType::CallExpression)
            continue;
        uint32_t tgt0 = ctx.nodes[first_call].as.call_expr.target;
        std::string_view ctor_name = name_of(tgt0);
        if (ctor_name.empty() || ctx.nodes[tgt0].as.ident.is_global)
            continue;
        uint32_t ctor_fn = 0xFFFFFFFF;
        uint32_t ctor_decl = 0xFFFFFFFF;
        if (!find_func_decl(ctor_name, ctor_fn, ctor_decl))
            continue;
        if (reassigned[owner_of_node(state, ctor_decl)].count(ctor_name))
            continue;

        const auto &fd = ctx.nodes[ctor_fn].as.func_def;
        if (fd.is_vararg || fd.param_count == 0)
            continue;
        uint32_t body = fd.body_block;
        if (body >= ctx.nodes.size() || ctx.nodes[body].type != NodeType::Block || ctx.nodes[body].as.block.count != 1)
            continue;
        uint32_t ret = ctx.block_statements[ctx.nodes[body].as.block.first_statement];
        if (ret >= ctx.nodes.size() || ctx.nodes[ret].type != NodeType::ReturnStatement
            || ctx.nodes[ret].as.return_stmt.value_count != 1)
            continue;
        uint32_t rec = ctx.block_statements[ctx.nodes[ret].as.return_stmt.first_value];
        if (rec >= ctx.nodes.size() || ctx.nodes[rec].type != NodeType::TableConstructor)
            continue;
        std::vector<std::string_view> params;
        bool params_ok = true;
        for (uint32_t k = 0; k < fd.param_count; ++k) {
            uint32_t pid = ctx.block_statements[fd.first_param + k];
            if (pid >= ctx.nodes.size() || ctx.nodes[pid].type != NodeType::Identifier
                || ctx.nodes[pid].as.ident.is_captured) {
                params_ok = false;
                break;
            }
            params.push_back(name_of(pid));
        }
        if (!params_ok)
            continue;
        std::vector<std::string_view> fields;
        std::vector<uint32_t> field_param;
        std::set<std::string_view> field_seen;
        bool rec_ok = true;
        const auto &rtc = ctx.nodes[rec].as.table_cons;
        for (uint32_t k = 0; k < rtc.count && rec_ok; ++k) {
            uint32_t ki = ctx.block_statements[rtc.first_item + k * 2];
            uint32_t vv = ctx.block_statements[rtc.first_item + k * 2 + 1];
            if (ki >= ctx.nodes.size() || ctx.nodes[ki].type != NodeType::String) {
                rec_ok = false;
                break;
            }
            std::string_view fname(ctx.nodes[ki].as.string.text, ctx.nodes[ki].as.string.length);
            if (!field_seen.insert(fname).second) {
                rec_ok = false;
                break;
            }
            uint32_t pidx = 0xFFFFFFFF;
            if (vv < ctx.nodes.size() && ctx.nodes[vv].type == NodeType::Identifier
                && !ctx.nodes[vv].as.ident.is_global) {
                std::string_view vn = name_of(vv);
                for (uint32_t p = 0; p < params.size(); ++p) {
                    if (params[p] == vn) {
                        pidx = p;
                        break;
                    }
                }
            }
            if (pidx == 0xFFFFFFFF) {
                rec_ok = false;
                break;
            }
            fields.push_back(fname);
            field_param.push_back(pidx);
        }
        if (!rec_ok || fields.empty())
            continue;

        std::vector<FieldKind> kinds(fields.size(), FieldKind::Unknown);
        bool items_ok = true;
        for (uint32_t k = 0; k < tc.count && items_ok; ++k) {
            uint32_t ki = ctx.block_statements[tc.first_item + k * 2];
            uint32_t vv = ctx.block_statements[tc.first_item + k * 2 + 1];
            if (ki != 0xFFFFFFFF) {
                items_ok = false;
                break;
            }
            if (vv >= ctx.nodes.size() || ctx.nodes[vv].type != NodeType::CallExpression) {
                items_ok = false;
                break;
            }
            const auto &ce = ctx.nodes[vv].as.call_expr;
            if (name_of(ce.target) != ctor_name || ce.arg_count != params.size()) {
                items_ok = false;
                break;
            }
            for (size_t f = 0; f < fields.size() && items_ok; ++f) {
                uint32_t arg = ctx.block_statements[ce.first_arg + field_param[f]];
                if (!simple_numeric_init(ctx, arg) || !yields_number(ctx, state, arg, &sk.known_numbers)) {
                    items_ok = false;
                    break;
                }
                FieldKind fk = FieldKind::Unknown;
                if (is_integer_typed_expr(ctx, state, arg))
                    fk = FieldKind::Int;
                else if (yields_number(ctx, state, arg, &sk.known_numbers))
                    fk = FieldKind::Double;
                if (fk == FieldKind::Unknown) {
                    items_ok = false;
                    break;
                }
                if (kinds[f] == FieldKind::Unknown)
                    kinds[f] = fk;
                else if (kinds[f] != fk) {
                    items_ok = false;
                    break;
                }
            }
        }
        if (!items_ok)
            continue;
        for (FieldKind fk : kinds) {
            if (fk != FieldKind::Int && fk != FieldKind::Double) {
                items_ok = false;
                break;
            }
        }
        if (!items_ok)
            continue;
        bool names_ok = true;
        for (size_t f = 0; f < fields.size(); ++f) {
            if (!valid_member_name(fields[f])) {
                names_ok = false;
                break;
            }
        }
        if (!names_ok)
            continue;

        std::vector<uint32_t> elem_decls;
        bool uses_ok = true;
        std::vector<std::pair<uint32_t, uint32_t>> pending;
        std::vector<std::pair<std::string_view, uint32_t>> pending_names;
        auto uit = ident_uses.find(arr_name);
        if (uit != ident_uses.end()) {
            for (uint32_t u : uit->second) {
                if (u == idi || decl_ident.count(u))
                    continue;
                if (owner_of_node(state, u) != 0xFFFFFFFF)
                    continue;
                if (ctx.nodes[u].as.ident.is_global) {
                    uses_ok = false;
                    break;
                }
                uint32_t par = parent[u];
                if (par >= ctx.nodes.size()) {
                    uses_ok = false;
                    break;
                }
                if (ctx.nodes[par].type == NodeType::CallExpression) {
                    if (ctx.nodes[par].as.call_expr.target == u) {
                        uses_ok = false;
                        break;
                    }
                    uint32_t pos = arg_pos(par, u);
                    uint32_t tgt = ctx.nodes[par].as.call_expr.target;
                    std::string_view fname = name_of(tgt);
                    if (pos == 0xFFFFFFFF || fname.empty() || ctx.nodes[tgt].as.ident.is_global) {
                        uses_ok = false;
                        break;
                    }
                    uint32_t fn = 0xFFFFFFFF;
                    uint32_t decl = 0xFFFFFFFF;
                    if (!find_func_decl(fname, fn, decl)
                        || pos >= ctx.nodes[fn].as.func_def.param_count) {
                        uses_ok = false;
                        break;
                    }
                    pending.push_back({ fn, pos });
                    pending_names.push_back({ fname, decl });
                } else if (ctx.nodes[par].type == NodeType::TableAccess
                    && ctx.nodes[par].as.table_access.table == u) {
                    uint32_t tp = parent[par];
                    if (tp >= ctx.nodes.size() || ctx.nodes[tp].type != NodeType::LocalDecl) {
                        uses_ok = false;
                        break;
                    }
                    elem_decls.push_back(tp);
                } else if (ctx.nodes[par].type == NodeType::UnaryOp
                    && ctx.nodes[par].as.unary_op.op == static_cast<int>(UnaryOp::Len)
                    && ctx.nodes[par].as.unary_op.expr == u) {
                } else {
                    uses_ok = false;
                    break;
                }
            }
        }
        if (!uses_ok)
            continue;

        std::map<std::pair<uint32_t, std::string>, std::string> bindings;
        std::map<std::string_view, size_t> expected_decls;
        expected_decls[arr_name] = 1;
        std::vector<std::pair<uint32_t, uint32_t>> work = pending;
        std::vector<std::pair<std::string_view, uint32_t>> work_names = pending_names;
        bool bind_ok = true;
        size_t guard = 0;
        while (!work.empty()) {
            if (++guard > 64) {
                bind_ok = false;
                break;
            }
            auto item = work.back();
            work.pop_back();
            auto item_name = work_names.back();
            work_names.pop_back();
            uint32_t fn = item.first;
            uint32_t pos = item.second;
            const auto &fd2 = ctx.nodes[fn].as.func_def;
            uint32_t pid = ctx.block_statements[fd2.first_param + pos];
            if (pid >= ctx.nodes.size() || ctx.nodes[pid].type != NodeType::Identifier
                || ctx.nodes[pid].as.ident.is_captured) {
                bind_ok = false;
                break;
            }
            std::string_view pname = name_of(pid);
            if (reassigned[fn].count(pname)) {
                bind_ok = false;
                break;
            }
            if (!function_only_called(item_name.first)) {
                bind_ok = false;
                break;
            }
            if (!bindings.insert({{ fn, std::string(pname) }, std::string(arr_name) }).second)
                continue;
            expected_decls[pname]++;
            auto pit = ident_uses.find(pname);
            if (pit != ident_uses.end()) {
                for (uint32_t u : pit->second) {
                    if (decl_ident.count(u) || owner_of_node(state, u) != fn)
                        continue;
                    uint32_t par = parent[u];
                    if (par >= ctx.nodes.size()) {
                        bind_ok = false;
                        break;
                    }
                    if (ctx.nodes[par].type == NodeType::CallExpression) {
                        if (ctx.nodes[par].as.call_expr.target == u) {
                            bind_ok = false;
                            break;
                        }
                        uint32_t pos2 = arg_pos(par, u);
                        uint32_t tgt = ctx.nodes[par].as.call_expr.target;
                        std::string_view fname = name_of(tgt);
                        if (pos2 == 0xFFFFFFFF || fname.empty() || ctx.nodes[tgt].as.ident.is_global) {
                            bind_ok = false;
                            break;
                        }
                        uint32_t fn2 = 0xFFFFFFFF;
                        uint32_t decl2 = 0xFFFFFFFF;
                        if (!find_func_decl(fname, fn2, decl2)
                            || pos2 >= ctx.nodes[fn2].as.func_def.param_count) {
                            bind_ok = false;
                            break;
                        }
                        work.push_back({ fn2, pos2 });
                        work_names.push_back({ fname, decl2 });
                    } else if (ctx.nodes[par].type == NodeType::TableAccess
                        && ctx.nodes[par].as.table_access.table == u) {
                        uint32_t tp = parent[par];
                        if (tp >= ctx.nodes.size() || ctx.nodes[tp].type != NodeType::LocalDecl) {
                            bind_ok = false;
                            break;
                        }
                        elem_decls.push_back(tp);
                    } else if (ctx.nodes[par].type == NodeType::UnaryOp
                        && ctx.nodes[par].as.unary_op.op == static_cast<int>(UnaryOp::Len)
                        && ctx.nodes[par].as.unary_op.expr == u) {
                    } else {
                        bind_ok = false;
                        break;
                    }
                }
            }
            if (!bind_ok)
                break;
        }
        if (!bind_ok)
            continue;
        for (auto &kv : expected_decls) {
            auto dit = decl_by_name.find(kv.first);
            if (dit == decl_by_name.end() || dit->second.size() != kv.second) {
                bind_ok = false;
                break;
            }
        }
        if (!bind_ok)
            continue;
        bindings[{ 0xFFFFFFFFu, std::string(arr_name) }] = std::string(arr_name);

        bool calls_ok = true;
        for (uint32_t ci = 0; ci < ctx.nodes.size() && calls_ok; ++ci) {
            const auto &cn = ctx.nodes[ci];
            if (cn.type != NodeType::CallExpression)
                continue;
            std::string_view fname = name_of(cn.as.call_expr.target);
            if (fname.empty() || ctx.nodes[cn.as.call_expr.target].as.ident.is_global)
                continue;
            uint32_t fn = 0xFFFFFFFF;
            uint32_t fdecl = 0xFFFFFFFF;
            if (!find_func_decl(fname, fn, fdecl))
                continue;
            const auto &fd3 = ctx.nodes[fn].as.func_def;
            for (uint32_t p = 0; p < fd3.param_count; ++p) {
                std::string_view pn = name_of(ctx.block_statements[fd3.first_param + p]);
                auto bit = bindings.find({ fn, std::string(pn) });
                if (bit == bindings.end())
                    continue;
                uint32_t arg = (p < cn.as.call_expr.arg_count)
                    ? ctx.block_statements[cn.as.call_expr.first_arg + p]
                    : 0xFFFFFFFFu;
                std::string_view an = name_of(arg);
                auto abit = bindings.find({ owner_of_node(state, arg), std::string(an) });
                if (an.empty() || abit == bindings.end() || abit->second != bit->second) {
                    calls_ok = false;
                    break;
                }
            }
        }
        if (!calls_ok)
            continue;

        //------------------ infer_kind: proof that a write expression is numeric and its Lua number kind
        auto owner_numeric_params = [&](uint32_t owner) {
            std::set<std::string_view> ps;
            auto pit = state.param_numbers.find(owner);
            if (pit != state.param_numbers.end())
                ps.insert(pit->second.begin(), pit->second.end());
            return ps;
        };
        std::function<FieldKind(uint32_t, uint32_t, int)> infer_kind;
        std::map<std::pair<uint32_t, std::string>, FieldKind> infer_active;
        infer_kind = [&](uint32_t e, uint32_t owner, int depth) -> FieldKind {
            if (e >= ctx.nodes.size() || depth > 48)
                return FieldKind::Unknown;
            if (is_integer_typed_expr(ctx, state, e))
                return FieldKind::Int;
            const auto &en = ctx.nodes[e];
            if (en.type == NodeType::Number)
                return FieldKind::Double;
            if (en.type == NodeType::ParenExpression)
                return infer_kind(en.as.paren_expr.expr, owner, depth + 1);
            if (en.type == NodeType::UnaryOp) {
                int uop = en.as.unary_op.op;
                if (uop == static_cast<int>(UnaryOp::Len))
                    return FieldKind::Int;
                if (uop == static_cast<int>(UnaryOp::Minus))
                    return infer_kind(en.as.unary_op.expr, owner, depth + 1);
                if (uop == static_cast<int>(UnaryOp::BNot)) {
                    FieldKind k = infer_kind(en.as.unary_op.expr, owner, depth + 1);
                    return k == FieldKind::Int ? FieldKind::Int : FieldKind::Unknown;
                }
                return FieldKind::Unknown;
            }
            if (en.type == NodeType::BinaryOp) {
                int op = en.as.bin_op.op;
                bool arith = (op >= static_cast<int>(BinaryOp::Add) && op <= static_cast<int>(BinaryOp::Div))
                    || (op >= static_cast<int>(BinaryOp::Mod) && op <= static_cast<int>(BinaryOp::Shr));
                if (!arith)
                    return FieldKind::Unknown;
                FieldKind lk = infer_kind(en.as.bin_op.left, owner, depth + 1);
                FieldKind rk = infer_kind(en.as.bin_op.right, owner, depth + 1);
                if (lk == FieldKind::Unknown || rk == FieldKind::Unknown)
                    return FieldKind::Unknown;
                if (op == static_cast<int>(BinaryOp::Div) || op == static_cast<int>(BinaryOp::Pow))
                    return FieldKind::Double;
                return (lk == FieldKind::Int && rk == FieldKind::Int) ? FieldKind::Int : FieldKind::Double;
            }
            if (en.type == NodeType::TableAccess) {
                FieldKind sfk = struct_field_kind(ctx, state, e);
                if (sfk != FieldKind::Unknown)
                    return sfk;
                auto op = owner_numeric_params(owner);
                return yields_number(ctx, state, e, &sk.known_numbers, std::string_view(), &op)
                    ? FieldKind::Double : FieldKind::Unknown;
            }
            if (en.type == NodeType::Identifier) {
                std::string_view nm(en.as.ident.name, en.as.ident.length);
                if (!en.as.ident.is_global) {
                    auto rkey = std::make_pair(owner, std::string(nm));
                    auto ait = infer_active.find(rkey);
                    if (ait != infer_active.end())
                        return ait->second;
                    if (owner_numeric_params(owner).count(nm))
                        return FieldKind::Double;
                    if (yields_number(ctx, state, e, &sk.known_numbers))
                        return FieldKind::Double;
                    auto olt = owner_locals.find({ owner, nm });
                    if (olt != owner_locals.end() && olt->second.size() == 1) {
                        const auto &ld = ctx.nodes[olt->second.front()];
                        if (ld.type == NodeType::LocalDecl && ld.as.local_decl.ident_count == 1
                            && ld.as.local_decl.value_count == 1) {
                            uint32_t init = ctx.block_statements[ld.as.local_decl.first_value];
                            FieldKind ik = infer_kind(init, owner, depth + 1);
                            if (ik != FieldKind::Unknown) {
                                if (!reassigned[owner].count(nm))
                                    return ik;
                                infer_active[rkey] = ik;
                                bool ok = true;
                                for (uint32_t an = 0; an < ctx.nodes.size() && ok; ++an) {
                                    const auto &asg = ctx.nodes[an];
                                    if (asg.type != NodeType::Assignment)
                                        continue;
                                    for (uint32_t ti = 0; ti < asg.as.assign.target_count; ++ti) {
                                        uint32_t tgt = ctx.block_statements[asg.as.assign.first_target + ti];
                                        if (tgt >= ctx.nodes.size() || ctx.nodes[tgt].type != NodeType::Identifier)
                                            continue;
                                        if (name_of(tgt) != nm || owner_of_node(state, tgt) != owner)
                                            continue;
                                        if (ti >= asg.as.assign.value_count) {
                                            ok = false;
                                            break;
                                        }
                                        uint32_t rhs = ctx.block_statements[asg.as.assign.first_value + ti];
                                        FieldKind vk = infer_kind(rhs, owner, depth + 1);
                                        if (vk == FieldKind::Unknown || vk != ik) {
                                            ok = false;
                                            break;
                                        }
                                    }
                                }
                                infer_active.erase(rkey);
                                if (ok)
                                    return ik;
                            }
                        }
                    }
                } else if (yields_number(ctx, state, e, &sk.known_numbers)) {
                    return FieldKind::Double;
                }
                return FieldKind::Unknown;
            }
            if (en.type == NodeType::CallExpression || en.type == NodeType::IntrinsicCall) {
                auto op = owner_numeric_params(owner);
                return yields_number(ctx, state, e, &sk.known_numbers, std::string_view(), &op)
                    ? FieldKind::Double : FieldKind::Unknown;
            }
            auto op = owner_numeric_params(owner);
            return yields_number(ctx, state, e, &sk.known_numbers, std::string_view(), &op)
                ? FieldKind::Double : FieldKind::Unknown;
        };

        std::map<std::pair<uint32_t, std::string>, StructArrayElem> elems;
        bool elems_ok = true;
        std::vector<std::pair<uint32_t, std::string>> tentative;
        {
            std::set<std::pair<uint32_t, std::string>> tent_seen;
            for (uint32_t tp0 : elem_decls) {
                const auto &ln0 = ctx.nodes[tp0];
                if (ln0.type != NodeType::LocalDecl || ln0.as.local_decl.ident_count != 1)
                    continue;
                std::string_view en0 = name_of(ctx.block_statements[ln0.as.local_decl.first_ident]);
                if (en0.empty())
                    continue;
                auto key0 = std::make_pair(owner_of_node(state, tp0), std::string(en0));
                if (!tent_seen.insert(key0).second)
                    continue;
                StructArrayElem e0;
                e0.fields.assign(fields.begin(), fields.end());
                e0.kinds = kinds;
                state.struct_array_elems[key0] = std::move(e0);
                tentative.push_back(key0);
            }
        }
        std::set<uint32_t> elem_decl_set(elem_decls.begin(), elem_decls.end());
        std::set<uint32_t> elem_seen;
        for (uint32_t tp : elem_decls) {
            if (!elem_seen.insert(tp).second)
                continue;
            const auto &ln = ctx.nodes[tp];
            if (ln.type != NodeType::LocalDecl || ln.as.local_decl.ident_count != 1
                || ln.as.local_decl.value_count != 1) {
                elems_ok = false;
                break;
            }
            uint32_t eid = ctx.block_statements[ln.as.local_decl.first_ident];
            uint32_t ev = ctx.block_statements[ln.as.local_decl.first_value];
            if (eid >= ctx.nodes.size() || ev >= ctx.nodes.size() || ctx.nodes[eid].type != NodeType::Identifier
                || ctx.nodes[eid].as.ident.is_global || ctx.nodes[eid].as.ident.is_captured
                || ctx.nodes[ev].type != NodeType::TableAccess) {
                elems_ok = false;
                break;
            }
            std::string_view ename = name_of(eid);
            uint32_t eowner = owner_of_node(state, tp);
            auto _olt = owner_locals.find({ eowner, ename });
            bool _decls_ok = _olt != owner_locals.end()
                && owner_decls[{ eowner, ename }] == static_cast<uint32_t>(_olt->second.size())
                && !reassigned[eowner].count(ename);
            if (_decls_ok) {
                for (uint32_t _ld : _olt->second) {
                    if (!elem_decl_set.count(_ld)) {
                        _decls_ok = false;
                        break;
                    }
                }
            }
            if (!_decls_ok) {
                elems_ok = false;
                break;
            }
            const auto &ta = ctx.nodes[ev].as.table_access;
            std::string_view base = name_of(ta.table);
            if (base.empty() || !bindings.count({ eowner, std::string(base) })) {
                elems_ok = false;
                break;
            }
            if (!yields_number(ctx, state, ta.key)) {
                elems_ok = false;
                break;
            }
            auto eit = ident_uses.find(ename);
            if (eit != ident_uses.end()) {
                for (uint32_t u : eit->second) {
                    if (decl_ident.count(u))
                        continue;
                    if (owner_of_node(state, u) != eowner)
                        continue;
                    if (ctx.nodes[u].as.ident.is_global) {
                        elems_ok = false;
                        break;
                    }
                    uint32_t par = parent[u];
                    if (par >= ctx.nodes.size() || ctx.nodes[par].type != NodeType::TableAccess
                        || ctx.nodes[par].as.table_access.table != u) {
                        elems_ok = false;
                        break;
                    }
                    uint32_t fkey = ctx.nodes[par].as.table_access.key;
                    if (fkey >= ctx.nodes.size() || ctx.nodes[fkey].type != NodeType::String) {
                        elems_ok = false;
                        break;
                    }
                    std::string_view fld(ctx.nodes[fkey].as.string.text, ctx.nodes[fkey].as.string.length);
                    size_t fi = 0xFFFFFFFFu;
                    for (size_t f = 0; f < fields.size(); ++f) {
                        if (fields[f] == fld) {
                            fi = f;
                            break;
                        }
                    }
                    if (fi == 0xFFFFFFFFu) {
                        elems_ok = false;
                        break;
                    }
                    uint32_t fp = parent[par];
                    if (fp >= ctx.nodes.size()) {
                        elems_ok = false;
                        break;
                    }
                    uint32_t wv = 0xFFFFFFFF;
                    if (access_target_value(par, wv)) {
                        bool _bad_value = wv == 0xFFFFFFFF || wv >= ctx.nodes.size()
                            || ctx.nodes[wv].type == NodeType::String || ctx.nodes[wv].type == NodeType::TableConstructor
                            || ctx.nodes[wv].type == NodeType::FunctionDef || ctx.nodes[wv].type == NodeType::NilLiteral
                            || ctx.nodes[wv].type == NodeType::TrueLiteral || ctx.nodes[wv].type == NodeType::FalseLiteral
                            || (ctx.nodes[wv].type == NodeType::BinaryOp
                                && ctx.nodes[wv].as.bin_op.op == static_cast<int>(BinaryOp::Concat));
                        if (_bad_value) {
                            elems_ok = false;
                            break;
                        }
                        FieldKind _wk = infer_kind(wv, eowner, 0);
                        if (_wk == FieldKind::Unknown || fi >= kinds.size() || _wk != kinds[fi]) {
                            elems_ok = false;
                            break;
                        }
                    }
                }
            }
            if (!elems_ok)
                break;
            auto _ekey = std::make_pair(eowner, std::string(ename));
            if (elems.count(_ekey))
                continue;
            StructArrayElem e;
            e.fields.assign(fields.begin(), fields.end());
            e.kinds = kinds;
            elems[_ekey] = std::move(e);
        }
        if (!elems_ok) {
            for (auto &tk : tentative)
                state.struct_array_elems.erase(tk);
            continue;
        }

        StructLocal sl;
        sl.fields.assign(fields.begin(), fields.end());
        sl.kinds = kinds;
        sl.late.assign(fields.size(), false);
        std::string key = struct_shape_key(sl);
        auto &shape = state.struct_shapes[key];
        if (shape.name.empty()) {
            std::string tn = "S_";
            for (size_t i = 0; i < sl.fields.size(); ++i) {
                if (i)
                    tn += "_";
                tn += sl.fields[i];
                tn += "_";
                tn += (sl.kinds[i] == FieldKind::Int ? 'i' : (sl.kinds[i] == FieldKind::Double ? 'd' : 's'));
            }
            bool dup = true;
            while (dup) {
                dup = false;
                for (auto &kv : state.struct_shapes) {
                    if (kv.second.name == tn) {
                        tn += "_r";
                        dup = true;
                        break;
                    }
                }
            }
            shape.fields = sl.fields;
            shape.kinds = sl.kinds;
            shape.late = sl.late;
            shape.name = tn;
        }
        StructArray arr;
        arr.name = std::string(arr_name);
        arr.shape_name = shape.name;
        arr.cpp_name = "sarr_" + std::to_string(state.struct_arrays.size() + 1);
        arr.fields.assign(fields.begin(), fields.end());
        arr.kinds = kinds;
        arr.length = tc.count;
        arr.decl_node = di;
        arr.field_param = field_param;
        state.struct_arrays[arr.name] = std::move(arr);
        for (auto &kv : bindings)
            state.struct_array_bindings[kv.first] = kv.second;
        for (auto &kv : elems)
            state.struct_array_elems[kv.first] = std::move(kv.second);
        state.table_typed_locals.erase(std::string(arr_name));
        for (auto &kv : elems)
            state.table_typed_locals.erase(kv.first.second);
        return;
    }
}

}
