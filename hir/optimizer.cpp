#include "optimizer.hpp"
#include "loop_optimizer.hpp"

#include <limits>
#include <optional>
#include <queue>
#include <unordered_map>
#include <vector>

namespace hir {
namespace {
using Integer = std::int64_t;

std::optional<Integer> calculate(Opcode code, Integer a, Integer b) {
    // check the bounds first, then perform the operation
    const auto lo = std::numeric_limits<Integer>::min();
    const auto hi = std::numeric_limits<Integer>::max();
    switch (code) {
    case Opcode::Add:
        if ((b > 0 && a > hi - b) || (b < 0 && a < lo - b)) return {};
        return a + b;
    case Opcode::Sub:
        if ((b < 0 && a > hi + b) || (b > 0 && a < lo + b)) return {};
        return a - b;
    case Opcode::Mul:
        if (a > 0 ? (b > 0 ? a > hi / b : b < lo / a)
                  : (a < 0 && (b > 0 ? a < lo / b : b < 0 && a < hi / b))) return {};
        return a * b;
    case Opcode::Div: case Opcode::Mod:
        if (b == 0 || (a == lo && b == -1)) return {};
        return code == Opcode::Div ? a / b : a % b;
    default: return {};
    }
}

std::optional<bool> compare_constants(Opcode code, const Constant& left, const Constant& right) {
    // comparisons return bool, so they use a separate folding helper
    if (const auto* a = std::get_if<Integer>(&left.value)) {
        const auto* b = std::get_if<Integer>(&right.value);
        if (!b) return {};
        // integer comparison is safe after both operands are known constants
        switch (code) {
        case Opcode::Eq: return *a == *b;
        case Opcode::Ne: return *a != *b;
        case Opcode::Lt: return *a < *b;
        case Opcode::Gt: return *a > *b;
        case Opcode::Le: return *a <= *b;
        case Opcode::Ge: return *a >= *b;
        default: return {};
        }
    }
    if (const auto* a = std::get_if<bool>(&left.value)) {
        const auto* b = std::get_if<bool>(&right.value);
        if (!b) return {};
        // boolean values only support equality and inequality here
        if (code == Opcode::Eq) return *a == *b;
        if (code == Opcode::Ne) return *a != *b;
    }
    return {};
}

std::vector<bool> pinned_objects(const Function& f) {
    // these objects cannot be freely replaced because their value may be visible through an address
    std::vector<bool> pinned(f.objects.size());
    for (std::size_t i = 0; i < f.objects.size(); ++i)
        pinned[i] = !f.objects[i].type.is_scalar();
    for (const auto& o : f.operations) {
        if (o.opcode == Opcode::AddressOf || o.opcode == Opcode::FieldAddress || o.opcode == Opcode::ElementAddress) {
            const auto id = std::get<ObjectId>(o.args[1]);
            if (!id.global) pinned[id.index] = true;
        }
    }
    return pinned;
}

bool rewrite_object(Operand& operand, const std::unordered_map<std::size_t, ObjectId>& aliases) {
    // replace a temporary variable name with the original object from the copy table
    auto* id = std::get_if<ObjectId>(&operand);
    if (!id || id->global) return false;
    auto it = aliases.find(id->index);
    if (it == aliases.end() || *id == it->second) return false;
    *id = it->second;
    return true;
}

bool removable(const Operation& o, const Function& f, const TranslationUnit& u) {
    // only operations without observable side effects are listed here
    switch (o.opcode) {
    case Opcode::Constant: case Opcode::Copy: return true;
    case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
    case Opcode::BitAnd: case Opcode::BitOr: case Opcode::BitXor:
    case Opcode::Neg: case Opcode::BitNot: case Opcode::LogicalNot:
    case Opcode::Eq: case Opcode::Ne: case Opcode::Lt: case Opcode::Gt:
    case Opcode::Le: case Opcode::Ge:
        return u.object(f, std::get<ObjectId>(o.args[1])).type.kind != TypeKind::Pointer;
    default: return false;
    }
}

// Pass 1: propagate only known constants through copies
bool propagate_constants(Function& f, const TranslationUnit&, const std::vector<bool>& pinned) {
    // the known table exists only inside one basic block
    bool changed = false;
    const auto n = f.objects.size();
    for (const auto& block : f.cfg.blocks) {
        std::vector<std::optional<Constant>> known(n);
        auto constant = [&](const Operand& operand) -> std::optional<Constant> {
            const auto* id = std::get_if<ObjectId>(&operand);
            if (!id || id->global || pinned[id->index]) return {};
            return known[id->index];
        };
        for (std::size_t i = block.begin; i < block.end; ++i) {
            auto& operation = f.operations[i];
            const auto destination = definition(operation);
            if (!destination) continue;
            if (operation.opcode == Opcode::Copy) {
                // if the source is known, the copy can be written as an ordinary constant
                if (auto value = constant(operation.args[1])) {
                    operation = op(Opcode::Constant, *destination, *value, {}, operation.loc);
                    changed = true;
                }
            }
            if (!destination->global && !pinned[destination->index]) {
                // a new definition always replaces the previous fact about the variable
                known[destination->index].reset();
                if (operation.opcode == Opcode::Constant)
                    known[destination->index] = std::get<Constant>(operation.args[1]);
                else if (operation.opcode == Opcode::Copy)
                    known[destination->index] = constant(operation.args[1]);
            }
        }
    }
    return changed;
}

// Pass 2: fold integer expressions, comparisons, branches, and safe identities
bool simplify_algebraic(Function& f, const TranslationUnit& u, const std::vector<bool>& pinned) {
    // this pass works only with integer results
    bool changed = false;
    const auto n = f.objects.size();
    for (const auto& block : f.cfg.blocks) {
        std::vector<std::optional<Constant>> known(n);
        auto constant = [&](const Operand& operand) -> std::optional<Constant> {
            const auto* id = std::get_if<ObjectId>(&operand);
            if (!id || id->global || pinned[id->index]) return {};
            return known[id->index];
        };
        for (std::size_t i = block.begin; i < block.end; ++i) {
            auto& operation = f.operations[i];
            if (operation.opcode == Opcode::Branch) {
                if (auto condition = constant(operation.args[0])) {
                    if (const auto* value = std::get_if<bool>(&condition->value)) {
                        // a known condition has only one possible successor
                        const auto target = *value ? operation.args[1] : operation.args[2];
                        operation = op(Opcode::Jump, target, {}, {}, operation.loc);
                        changed = true;
                    }
                }
                continue;
            }
            const auto destination = definition(operation);
            if (!destination) continue;
            if (operation.opcode == Opcode::Eq || operation.opcode == Opcode::Ne ||
                operation.opcode == Opcode::Lt || operation.opcode == Opcode::Gt ||
                operation.opcode == Opcode::Le || operation.opcode == Opcode::Ge) {
                // folding the comparison first can make the following branch constant
                const auto left = constant(operation.args[1]);
                const auto right = constant(operation.args[2]);
                if (left && right) {
                    if (auto value = compare_constants(operation.opcode, *left, *right)) {
                        operation = op(Opcode::Constant, *destination,
                                       Constant{Type::bool_type(), *value}, {}, operation.loc);
                        changed = true;
                    }
                }
            }
            if (u.object(f, *destination).type.kind == TypeKind::Int) {
                const auto left = constant(operation.args[1]);
                const auto right = constant(operation.args[2]);
                const auto* a = left ? std::get_if<Integer>(&left->value) : nullptr;
                const auto* b = right ? std::get_if<Integer>(&right->value) : nullptr;
                if (a && b) {
                    // two known constants are folded into one
                    if (auto value = calculate(operation.opcode, *a, *b)) {
                        operation = op(Opcode::Constant, *destination, Constant{Type::int_type(), *value}, {}, operation.loc);
                        changed = true;
                    }
                } else if ((operation.opcode == Opcode::Add && b && *b == 0) ||
                           (operation.opcode == Opcode::Sub && b && *b == 0) ||
                           (operation.opcode == Opcode::Mul && b && *b == 1) ||
                           (operation.opcode == Opcode::Div && b && *b == 1)) {
                    // the right identity element does not change the left operand
                    operation = op(Opcode::Copy, *destination, operation.args[1], {}, operation.loc);
                    changed = true;
                } else if ((operation.opcode == Opcode::Add && a && *a == 0) ||
                           (operation.opcode == Opcode::Mul && a && *a == 1)) {
                    // the left identity element does not change the right operand
                    operation = op(Opcode::Copy, *destination, operation.args[2], {}, operation.loc);
                    changed = true;
                } else if (operation.opcode == Opcode::Mul && ((a && *a == 0) || (b && *b == 0))) {
                    // a zero multiplier gives zero even when the other multiplier is unknown
                    operation = op(Opcode::Constant, *destination, Constant{Type::int_type(), Integer{0}}, {}, operation.loc);
                    changed = true;
                }
            }
            if (!destination->global && !pinned[destination->index]) {
                known[destination->index].reset();
                if (operation.opcode == Opcode::Constant)
                    known[destination->index] = std::get<Constant>(operation.args[1]);
                else if (operation.opcode == Opcode::Copy)
                    known[destination->index] = constant(operation.args[1]);
            }
        }
    }
    return changed;
}

// Pass 3: forward copy substitution and backward local DCE
bool eliminate_dead_code(Function& f, const TranslationUnit& u, const std::vector<bool>& pinned) {
    // remove intermediate copies first so DCE sees their real sources
    bool changed = false;
    std::vector<bool> copy_erase(f.operations.size());
    auto used_outside_block = [&](ObjectId object, const BasicBlock& block) {
        for (std::size_t i = 0; i < f.operations.size(); ++i) {
            if (i >= block.begin && i < block.end) continue;
            for (const auto used : uses(f.operations[i], f, u))
                if (used == object) return true;
        }
        return false;
    };
    for (const auto& block : f.cfg.blocks) {
        std::unordered_map<std::size_t, ObjectId> aliases;
        for (std::size_t i = block.begin; i < block.end; ++i) {
            auto& operation = f.operations[i];
            if (operation.opcode == Opcode::Branch || operation.opcode == Opcode::Return ||
                operation.opcode == Opcode::Store)
                rewrite_object(operation.args[0], aliases);
            for (std::size_t arg = 1; arg < operation.args.size(); ++arg)
                rewrite_object(operation.args[arg], aliases);
            for (auto& argument : operation.arguments) {
                Operand operand = argument;
                if (rewrite_object(operand, aliases)) argument = std::get<ObjectId>(operand);
            }
            const auto destination = definition(operation);
            if (destination && !destination->global) {
                // redefining the object invalidates its old alias
                aliases.erase(destination->index);
                if (operation.opcode == Opcode::Copy && !pinned[destination->index] &&
                    !used_outside_block(*destination, block)) {
                    if (const auto* source = std::get_if<ObjectId>(&operation.args[1])) {
                        aliases[destination->index] = *source;
                        // all following reads of destination can use source directly
                        copy_erase[i] = true;
                        changed = true;
                    }
                }
            }
        }
    }

    if (changed) {
        // removing copies changed the basic-block ranges
        std::vector<Operation> result;
        for (std::size_t i = 0; i < f.operations.size(); ++i)
            if (!copy_erase[i]) result.push_back(std::move(f.operations[i]));
        f.operations = std::move(result);
        build_cfg(f);
    }

    std::vector<bool> live(pinned.size(), false);
    std::vector<bool> erase(f.operations.size());
    for (const auto& block : f.cfg.blocks) {
        // the second step goes right to left so real value consumers are seen first
        live = pinned;
        for (std::size_t i = 0; i < f.operations.size(); ++i)
            if (i < block.begin || i >= block.end)
                for (auto id : uses(f.operations[i], f, u)) if (!id.global) live[id.index] = true;
        for (std::size_t i = block.end; i-- > block.begin;) {
            const auto& operation = f.operations[i];
            const auto destination = definition(operation);
            if (destination && !destination->global && !pinned[destination->index] &&
                !live[destination->index] && removable(operation, f, u)) {
                // the result is unused and the operation is safe to remove
                erase[i] = true;
                changed = true;
                continue;
            }
            if (destination && !destination->global) live[destination->index] = pinned[destination->index];
            for (auto id : uses(operation, f, u)) if (!id.global) live[id.index] = true;
        }
    }
    std::vector<Operation> result;
    for (std::size_t i = 0; i < f.operations.size(); ++i)
        if (!erase[i]) result.push_back(std::move(f.operations[i]));
    f.operations = std::move(result);
    return changed;
}

// Pass 4: remove basic blocks that cannot be reached from the entry block
bool eliminate_unreachable_code(Function& f) {
    // start from the entry block and follow every CFG successor
    if (f.cfg.blocks.empty()) return false;

    std::vector<bool> reachable(f.cfg.blocks.size());
    std::queue<std::size_t> pending;
    reachable[0] = true;
    pending.push(0);
    while (!pending.empty()) {
        const auto block = pending.front();
        pending.pop();
        for (const auto& edge : f.cfg.blocks[block].successors) {
            // each discovered successor becomes reachable exactly once
            if (!reachable[edge.block]) {
                reachable[edge.block] = true;
                pending.push(edge.block);
            }
        }
    }

    std::vector<bool> erase(f.operations.size());
    bool changed = false;
    for (std::size_t block = 0; block < f.cfg.blocks.size(); ++block) {
        if (reachable[block]) continue;
        // the whole block is dead, including its label and terminator
        changed = true;
        const auto& basic_block = f.cfg.blocks[block];
        for (std::size_t i = basic_block.begin; i < basic_block.end; ++i)
            erase[i] = true;
    }
    if (!changed) return false;

    std::vector<Operation> result;
    for (std::size_t i = 0; i < f.operations.size(); ++i)
        if (!erase[i]) result.push_back(std::move(f.operations[i]));
    f.operations = std::move(result);
    build_cfg(f);
    return true;
}
}

void optimize_local(TranslationUnit& unit) {
    verify(unit);
    for (auto& function : unit.functions) {
        if (function.external) continue;
        const auto pinned = pinned_objects(function);
        build_cfg(function);
        bool changed;
        do {
            // repeat passes while removing copies exposes new DCE opportunities
            changed = false;
            changed |= propagate_constants(function, unit, pinned);
            changed |= simplify_algebraic(function, unit, pinned);
            build_cfg(function);
            changed |= eliminate_dead_code(function, unit, pinned);
            build_cfg(function);
            changed |= eliminate_unreachable_code(function);
            changed |= hoist_loop_invariants(function);
            if (changed) build_cfg(function);
        } while (changed);
    }
    build_cfg(unit);
    verify(unit);
}
}
