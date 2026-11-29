#pragma once

#include "hir.hpp"

#include <iosfwd>
#include <vector>

namespace hir {

struct DominatorInfo {
    // Data computed once and reused by loop discovery and visualization
    std::vector<std::size_t> rpo;
    std::vector<std::size_t> rpo_index;
    std::vector<std::vector<bool>> dominators;
    std::vector<std::size_t> immediate_dominator;
};

struct NaturalLoop {
    // A natural loop is identified by its header and its member blocks
    std::size_t header = 0;
    std::vector<std::size_t> blocks;
    std::size_t preheader = static_cast<std::size_t>(-1);
};

[[nodiscard]] DominatorInfo analyze_dominators(const Function& function);
[[nodiscard]] std::vector<NaturalLoop> find_natural_loops(const Function& function,
                                                           const DominatorInfo& dominators);

// Hoists safe invariants through nested loops until no further movement is possible
bool hoist_loop_invariants(Function& function);

void dump_rpo(const TranslationUnit& unit, std::ostream& out);
void dump_dominators(const TranslationUnit& unit, std::ostream& out);
void dump_loops(const TranslationUnit& unit, std::ostream& out);
void dump_loop_analysis_dot(const TranslationUnit& unit, std::ostream& out);

} // namespace hir
