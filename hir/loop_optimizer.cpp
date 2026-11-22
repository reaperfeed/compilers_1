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

bool pure_operation(const Operation& operation) {
    // LICM moves only operations whose result does not depend on memory or control flow
    switch (operation.opcode) {
    case Opcode::Constant: case Opcode::Copy:
    case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
    case Opcode::BitAnd: case Opcode::BitOr: case Opcode::BitXor:
    case Opcode::Shl: case Opcode::Shr: case Opcode::Neg: case Opcode::LogicalNot: case Opcode::BitNot:
    case Opcode::Eq: case Opcode::Ne: case Opcode::Lt: case Opcode::Gt: case Opcode::Le: case Opcode::Ge:
    case Opcode::Convert:
        return true;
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
            pending.push_back(source);
            while (!pending.empty()) {
                const auto block = pending.front();
                pending.pop_front();
                for (const auto predecessor : function.cfg.blocks[block].predecessors) {
                    // Walking predecessors collects every block that can reach the back edge
                    if (members.insert(predecessor).second && predecessor != header)
                        pending.push_back(predecessor);
                }
            }

            NaturalLoop loop;
            loop.header = header;
            loop.blocks.assign(members.begin(), members.end());
            std::vector<std::size_t> outside_predecessors;
            for (const auto predecessor : function.cfg.blocks[header].predecessors)
                if (!members.contains(predecessor)) outside_predecessors.push_back(predecessor);
            // LICM needs exactly one outside predecessor as an insertion point
            if (outside_predecessors.size() == 1) loop.preheader = outside_predecessors[0];

            const auto duplicate = std::find_if(loops.begin(), loops.end(), [&](const NaturalLoop& other) {
                return other.header == loop.header && other.blocks == loop.blocks;
            });
            if (duplicate == loops.end()) loops.push_back(std::move(loop));
        }
    }
    return loops;
}

bool hoist_loop_invariants(Function& function) {
    // Move safe invariant operations before a loop's unique preheader jump
    build_cfg(function);
    const auto dominators = analyze_dominators(function);
    const auto loops = find_natural_loops(function, dominators);
    for (const auto& loop : loops) {
        // Multiple loop entries would require edge splitting or several insertion points
        if (loop.preheader == no_block) continue;

        const auto& preheader = function.cfg.blocks[loop.preheader];
        std::set<std::size_t> loop_blocks(loop.blocks.begin(), loop.blocks.end());
        std::vector<std::size_t> definition_count(function.objects.size());
        std::vector<std::size_t> candidates;
        for (const auto block : loop.blocks) {
            const auto& basic_block = function.cfg.blocks[block];
            for (std::size_t i = basic_block.begin; i + 1 < basic_block.end; ++i) {
                const auto destination = definition(function.operations[i]);
                // Count definitions before selecting invariant candidates
                if (destination && !destination->global) ++definition_count[destination->index];
            }
        }

        std::set<std::size_t> invariant_objects;
        bool found;
        // Repeat because one invariant operation can make another invariant
        do {
            found = false;
            for (const auto block : loop.blocks) {
                const auto& basic_block = function.cfg.blocks[block];
                for (std::size_t i = basic_block.begin; i + 1 < basic_block.end; ++i) {
                    const auto& operation = function.operations[i];
                    const auto destination = definition(operation);
                    // Terminators, side effects and instructions without a result stay put
                    if (!destination || destination->global || !pure_operation(operation)) continue;
                    if (std::find(candidates.begin(), candidates.end(), i) != candidates.end()) continue;
                    // A destination reassigned in the loop cannot be safely hoisted
                    if (definition_count[destination->index] != 1) continue;
                    bool invariant = true;
                    for (const auto object : uses(operation, function, TranslationUnit{})) {
                        if (object.global) continue;
                        bool defined_in_loop = false;
                        for (const auto other_block : loop.blocks) {
                            const auto& other = function.cfg.blocks[other_block];
                            for (std::size_t j = other.begin; j < other.end; ++j)
                                if (definition(function.operations[j]) == object) defined_in_loop = true;
                        }
                        // Internal sources must already be known invariant
                        if (defined_in_loop && !invariant_objects.contains(object.index)) invariant = false;
                    }
                    if (invariant) {
                        // This destination can be used by a later invariant candidate
                        candidates.push_back(i);
                        invariant_objects.insert(destination->index);
                        found = true;
                    }
                }
            }
        } while (found);
        if (candidates.empty()) continue;

        std::vector<bool> hoist(function.operations.size());
        std::vector<Operation> moved;
        for (const auto index : candidates) {
            hoist[index] = true;
            // Keep the original order when moving operations to the preheader
            moved.push_back(std::move(function.operations[index]));
        }
        const auto insertion = preheader.end - 1;
        std::vector<Operation> result;
        for (std::size_t i = 0; i < function.operations.size(); ++i) {
            // Insert immediately before the preheader terminator
            if (i == insertion) result.insert(result.end(), moved.begin(), moved.end());
            if (!hoist[i]) result.push_back(std::move(function.operations[i]));
        }
        function.operations = std::move(result);
        build_cfg(function);
        return true;
    }
    return false;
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
