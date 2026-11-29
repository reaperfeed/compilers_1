#include "loop_optimizer.hpp"

#include <algorithm>
#include <deque>
#include <functional>
#include <ostream>
#include <set>
#include <sstream>
#include <utility>

namespace hir {
namespace {
constexpr std::size_t no_block = static_cast<std::size_t>(-1);

std::vector<std::size_t> reverse_postorder(const Function& function) {
    // DFS records postorder, then reversing it gives the analysis order
    std::vector<bool> visited(function.cfg.blocks.size());
    std::vector<std::size_t> postorder;
    std::function<void(std::size_t)> visit = [&](std::size_t block) {
        if (visited[block]) return;
        visited[block] = true;
        for (const auto& edge : function.cfg.blocks[block].successors) visit(edge.block);
        postorder.push_back(block);
    };
    if (!function.cfg.blocks.empty()) visit(0);
    std::reverse(postorder.begin(), postorder.end());
    return postorder;
}

bool dominates(const DominatorInfo& info, std::size_t dominator, std::size_t block) {
    // A matrix lookup keeps the back-edge test simple
    return block < info.dominators.size() && info.dominators[block][dominator];
}

bool pure_operation(const Operation& operation, const Function& function) {
    // LICM moves only operations whose result does not depend on memory or control flow
    switch (operation.opcode) {
    case Opcode::Constant: case Opcode::Copy:
    case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
    case Opcode::BitAnd: case Opcode::BitOr: case Opcode::BitXor:
    case Opcode::Shl: case Opcode::Shr: case Opcode::Neg: case Opcode::LogicalNot: case Opcode::BitNot:
    case Opcode::Eq: case Opcode::Ne: case Opcode::Lt: case Opcode::Gt: case Opcode::Le: case Opcode::Ge:
        return true;
    case Opcode::Convert: {
        // A float-to-integer conversion can trap when a loop would otherwise be skipped
        const auto source = std::get<ObjectId>(operation.args[1]);
        return !source.global && function.objects[source.index].type.kind != TypeKind::Float;
    }
    default:
        return false;
    }
}

std::string block_set(const std::vector<std::size_t>& blocks) {
    std::ostringstream text;
    text << '{';
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (i) text << ',';
        text << blocks[i];
    }
    text << '}';
    return text.str();
}
}

DominatorInfo analyze_dominators(const Function& function) {
    // Solve the DOM data-flow equations until the sets stop changing
    DominatorInfo result;
    // RPO provides a stable order for the forward data-flow iterations
    result.rpo = reverse_postorder(function);
    // Blocks absent from RPO are unreachable and keep the no_block marker
    result.rpo_index.assign(function.cfg.blocks.size(), no_block);
    for (std::size_t i = 0; i < result.rpo.size(); ++i) result.rpo_index[result.rpo[i]] = i;

    const auto count = function.cfg.blocks.size();
    // The matrix is indexed as [block][possible dominator]
    result.dominators.assign(count, std::vector<bool>(count, false));
    result.immediate_dominator.assign(count, no_block);
    if (result.rpo.empty()) return result;

    const auto entry = result.rpo[0];
    // Entry has no predecessor, so it is dominated only by itself
    result.dominators[entry][entry] = true;
    for (const auto block : result.rpo) {
        if (block == entry) continue;
        // Every other block starts with the largest possible set
        std::fill(result.dominators[block].begin(), result.dominators[block].end(), true);
    }

    bool changed;
    do {
        changed = false;
        for (std::size_t order = 1; order < result.rpo.size(); ++order) {
            const auto block = result.rpo[order];
            // Start with the universal set and intersect predecessor sets
            std::vector<bool> next(count, true);
            bool has_reachable_predecessor = false;
            for (const auto predecessor : function.cfg.blocks[block].predecessors) {
                // Unreachable predecessors cannot contribute to a path from entry
                if (result.rpo_index[predecessor] == no_block) continue;
                has_reachable_predecessor = true;
                for (std::size_t candidate = 0; candidate < count; ++candidate)
                    next[candidate] = next[candidate] && result.dominators[predecessor][candidate];
            }
            // Every block dominates itself
            if (!has_reachable_predecessor) {
                // A reachable block without reachable predecessors keeps only itself
                next.assign(count, false);
            }
            next[block] = true;
            // A changed row requires another complete iteration
            if (next != result.dominators[block]) {
                result.dominators[block] = std::move(next);
                changed = true;
            }
        }
    } while (changed);

    // The deepest strict dominator is the immediate dominator
    for (const auto block : result.rpo) {
        if (block == entry) {
            // Entry has no real parent. The implementation uses entry itself
            result.immediate_dominator[block] = block;
            continue;
        }
        std::size_t best = no_block;
        std::size_t best_depth = 0;
        for (const auto candidate : result.rpo) {
            // Only strict dominators can become idom
            if (candidate == block || !result.dominators[block][candidate]) continue;
            // The deepest strict dominator is the closest parent
            const auto depth = std::count(result.dominators[candidate].begin(),
                                          result.dominators[candidate].end(), true);
            if (best == no_block || depth > best_depth) best = candidate, best_depth = depth;
        }
        result.immediate_dominator[block] = best;
    }
    return result;
}

std::vector<NaturalLoop> find_natural_loops(const Function& function,
                                            const DominatorInfo& dominators) {
    // A back edge whose target dominates its source defines a natural loop
    std::vector<NaturalLoop> loops;
    for (std::size_t source = 0; source < function.cfg.blocks.size(); ++source) {
        for (const auto& edge : function.cfg.blocks[source].successors) {
            const auto header = edge.block;
            // A back edge must return to a block that dominates its source
            if (!dominates(dominators, header, source)) continue;

            // Header and source are the first two members of the natural loop
            std::set<std::size_t> members{header, source};
            std::deque<std::size_t> pending;
            // A self-loop must not walk through the header's outside predecessors
            if (source != header) pending.push_back(source);
            while (!pending.empty()) {
                const auto block = pending.front();
                pending.pop_front();
                for (const auto predecessor : function.cfg.blocks[block].predecessors) {
                    if (dominators.rpo_index[predecessor] == no_block) continue;
                    // Walking predecessors collects every block that can reach the back edge
                    if (members.insert(predecessor).second && predecessor != header)
                        pending.push_back(predecessor);
                }
            }

            NaturalLoop loop;
            loop.header = header;
            loop.blocks.assign(members.begin(), members.end());
            const auto duplicate = std::find_if(loops.begin(), loops.end(), [&](const NaturalLoop& other) {
                return other.header == loop.header;
            });
            if (duplicate == loops.end()) loops.push_back(std::move(loop));
            else {
                // Several back edges to one header belong to the same loop
                members.insert(duplicate->blocks.begin(), duplicate->blocks.end());
                duplicate->blocks.assign(members.begin(), members.end());
            }
        }
    }
    for (auto& loop : loops) {
        std::vector<std::size_t> outside;
        for (const auto predecessor : function.cfg.blocks[loop.header].predecessors)
            if (std::find(loop.blocks.begin(), loop.blocks.end(), predecessor) == loop.blocks.end())
                outside.push_back(predecessor);
        // Resolve the preheader after merging all back edges of the loop
        if (outside.size() == 1) loop.preheader = outside.front();
    }
    return loops;
}

namespace {
std::vector<std::size_t> find_invariants(const Function& function, const NaturalLoop& loop,
                                        const DominatorInfo& dominators) {
    std::vector<bool> in_loop(function.cfg.blocks.size());
    for (const auto block : loop.blocks) in_loop[block] = true;

    std::vector<std::size_t> operation_block(function.operations.size());
    std::vector<std::vector<std::size_t>> definitions(function.objects.size());
    std::vector<bool> protected_objects(function.objects.size());
    for (std::size_t i = 0; i < function.objects.size(); ++i) {
        const auto& type = function.objects[i].type;
        protected_objects[i] = !type.is_scalar() || type.kind == TypeKind::Pointer;
    }
    for (std::size_t block = 0; block < function.cfg.blocks.size(); ++block) {
        const auto& range = function.cfg.blocks[block];
        for (std::size_t i = range.begin; i < range.end; ++i) {
            operation_block[i] = block;
            const auto& operation = function.operations[i];
            // Include call results, even though Call is the last operation of a block
            if (const auto destination = definition(operation); destination && !destination->global)
                definitions[destination->index].push_back(i);
            if (operation.opcode == Opcode::AddressOf || operation.opcode == Opcode::FieldAddress ||
                operation.opcode == Opcode::ElementAddress) {
                const auto source = std::get<ObjectId>(operation.args[1]);
                if (!source.global) protected_objects[source.index] = true;
            }
        }
    }

    const auto insertion = function.cfg.blocks[loop.preheader].end - 1;
    std::vector<bool> selected(function.operations.size());
    auto invariant_source = [&](ObjectId source) {
        // Globals and address-taken objects may change through calls or aliases
        if (source.global || protected_objects[source.index]) return false;
        const auto& sites = definitions[source.index];
        for (const auto site : sites) {
            if (in_loop[operation_block[site]])
                return sites.size() == 1 && selected[site];
        }
        // A value defined outside the loop must already exist at the insertion point
        if (function.objects[source.index].storage == Storage::Parameter) return true;
        for (const auto site : sites) {
            const auto block = operation_block[site];
            if (block == loop.preheader && site < insertion) return true;
            if (block != loop.preheader && dominates(dominators, block, loop.preheader)) return true;
        }
        return false;
    };

    std::vector<std::size_t> candidates;
    bool found;
    do {
        found = false;
        for (const auto block : loop.blocks) {
            const auto& range = function.cfg.blocks[block];
            for (std::size_t i = range.begin; i + 1 < range.end; ++i) {
                const auto& operation = function.operations[i];
                const auto destination = definition(operation);
                if (selected[i] || !destination || destination->global || !pure_operation(operation, function)) continue;
                if (protected_objects[destination->index]) continue;
                // HIR is not SSA: a previous definition can be needed when the loop runs zero times
                if (definitions[destination->index].size() != 1 ||
                    function.objects[destination->index].storage == Storage::Parameter) continue;

                bool invariant = true;
                // Pure value operations read only args[1] and args[2]
                for (std::size_t arg = 1; arg < operation.args.size(); ++arg)
                    if (const auto* source = std::get_if<ObjectId>(&operation.args[arg]))
                        if (!invariant_source(*source)) invariant = false;
                if (invariant) {
                    selected[i] = true;
                    // Producers are selected first, so this order preserves dependencies
                    candidates.push_back(i);
                    found = true;
                }
            }
        }
    } while (found);
    return candidates;
}

void move_invariants(Function& function, const NaturalLoop& loop,
                     const std::vector<std::size_t>& candidates) {
    std::vector<bool> hoist(function.operations.size());
    for (const auto index : candidates) hoist[index] = true;
    const auto insertion = function.cfg.blocks[loop.preheader].end - 1;
    std::vector<Operation> result;
    for (std::size_t i = 0; i < function.operations.size(); ++i) {
        if (i == insertion)
            for (const auto index : candidates) result.push_back(std::move(function.operations[index]));
        if (!hoist[i]) result.push_back(std::move(function.operations[i]));
    }
    function.operations = std::move(result);
    build_cfg(function);
}
}

bool hoist_loop_invariants(Function& function) {
    if (function.external) return false;
    build_cfg(function);
    bool changed = false;
    while (true) {
        const auto dominators = analyze_dominators(function);
        auto loops = find_natural_loops(function, dominators);
        // Process inner loops first, then try lifting their invariants beyond the outer loops
        std::stable_sort(loops.begin(), loops.end(), [](const NaturalLoop& left, const NaturalLoop& right) {
            return left.blocks.size() < right.blocks.size();
        });

        bool moved = false;
        for (const auto& loop : loops) {
            if (loop.preheader == no_block) continue;
            const auto& preheader = function.cfg.blocks[loop.preheader];
            // A branching predecessor is not a dedicated preheader
            if (preheader.successors.size() != 1 || preheader.successors.front().block != loop.header ||
                function.operations[preheader.end - 1].opcode != Opcode::Jump) continue;
            const auto candidates = find_invariants(function, loop, dominators);
            if (candidates.empty()) continue;
            move_invariants(function, loop, candidates);
            changed = true;
            moved = true;
            // Recompute block ranges and loops before trying another nesting level
            break;
        }
        if (!moved) return changed;
    }
}

void dump_rpo(const TranslationUnit& unit, std::ostream& out) {
    for (const auto& function : unit.functions) {
        if (function.external) continue;
        const auto info = analyze_dominators(function);
        out << "function " << function.name << " RPO:";
        for (const auto block : info.rpo) out << ' ' << block;
        out << '\n';
    }
}

void dump_dominators(const TranslationUnit& unit, std::ostream& out) {
    for (const auto& function : unit.functions) {
        if (function.external) continue;
        const auto info = analyze_dominators(function);
        out << "function " << function.name << '\n';
        for (const auto block : info.rpo) {
            std::vector<std::size_t> set;
            for (const auto dominator : info.rpo) if (info.dominators[block][dominator]) set.push_back(dominator);
            out << "  block " << block << ": dom=" << block_set(set) << " idom=";
            if (info.immediate_dominator[block] == no_block) out << '-';
            else out << info.immediate_dominator[block];
            out << '\n';
        }
    }
}

void dump_loops(const TranslationUnit& unit, std::ostream& out) {
    for (const auto& function : unit.functions) {
        if (function.external) continue;
        const auto loops = find_natural_loops(function, analyze_dominators(function));
        out << "function " << function.name << '\n';
        for (const auto& loop : loops) {
            out << "  header=" << loop.header << " blocks=" << block_set(loop.blocks) << " preheader=";
            if (loop.preheader == no_block) out << '-'; else out << loop.preheader;
            out << '\n';
        }
    }
}

void dump_loop_analysis_dot(const TranslationUnit& unit, std::ostream& out) {
    out << "digraph LoopAnalysis {\n  node [shape=box, fontname=\"monospace\"];\n";
    for (std::size_t fi = 0; fi < unit.functions.size(); ++fi) {
        const auto& function = unit.functions[fi];
        if (function.external) continue;
        const auto info = analyze_dominators(function);
        const auto loops = find_natural_loops(function, info);
        std::set<std::size_t> headers;
        std::set<std::size_t> loop_members;
        for (const auto& loop : loops) headers.insert(loop.header);
        for (const auto& loop : loops)
            loop_members.insert(loop.blocks.begin(), loop.blocks.end());
        out << "  subgraph cluster_" << fi << " { label=\"" << function.name << "\";\n";
        for (std::size_t block = 0; block < function.cfg.blocks.size(); ++block) {
            std::ostringstream label;
            label << "B" << block << " RPO=" << info.rpo_index[block] << "\\l";
            label << "dom=";
            for (std::size_t d = 0; d < info.dominators[block].size(); ++d)
                if (info.dominators[block][d]) label << d << ',';
            label << "\\l";
            if (headers.contains(block)) label << "LOOP HEADER\\l";
            else if (loop_members.contains(block)) label << "LOOP BODY\\l";
            out << "    f" << fi << "b" << block << " [label=\"" << label.str() << "\"";
            if (headers.contains(block)) out << ", style=filled, fillcolor=lightblue";
            else if (loop_members.contains(block)) out << ", style=filled, fillcolor=lightyellow";
            out << "];\n";
            for (const auto& edge : function.cfg.blocks[block].successors)
                out << "    f" << fi << "b" << block << " -> f" << fi << "b" << edge.block << ";\n";
            const auto idom = info.immediate_dominator[block];
            if (idom != no_block && idom != block)
                out << "    f" << fi << "b" << idom << " -> f" << fi << "b" << block
                    << " [style=dashed, color=red, constraint=false];\n";
        }
        out << "  }\n";
    }
    out << "}\n";
}

} // namespace hir
