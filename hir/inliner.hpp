#pragma once

#include "hir.hpp"

namespace hir {

struct InlineOptions {
    std::size_t max_callee_operations = 32;
    std::size_t max_caller_operations = 256;
};

// Counts all HIR operations, including labels and parameter/return copies
// Callee size must be strictly below N, resulting caller size must not exceed M
bool inline_small_functions(TranslationUnit& unit, const InlineOptions& options = {});

} // namespace hir
