#include "inliner.hpp"

#include <limits>
#include <set>
#include <unordered_map>
#include <utility>

namespace hir {
namespace {
using LabelMap = std::unordered_map<std::size_t, LabelId>;

bool is_recursive(std::size_t start, const std::vector<Function>& functions) {
    // A path back to start detects both direct and mutual recursion
    std::vector<bool> visited(functions.size());
    std::vector<std::size_t> pending{start};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        if (visited[current]) continue;
        visited[current] = true;
        for (const auto& operation : functions[current].operations) {
            if (operation.opcode != Opcode::Call) continue;
            const auto callee = std::get<FunctionId>(operation.args[1]).index;
            if (callee == start) return true;
            if (!visited[callee]) pending.push_back(callee);
        }
    }
    return false;
}

LabelId fresh_label(std::set<std::size_t>& occupied) {
    std::size_t next = 0;
    while (!occupied.insert(next).second) {
        if (next == std::numeric_limits<std::size_t>::max())
            throw ValidationError("inline: no free label IDs");
        ++next;
    }
    return LabelId{next};
}

LabelMap clone_labels(const Function& caller, const Function& callee) {
    // Each call site needs fresh labels so its jumps stay inside the correct copy
    std::set<std::size_t> occupied;
    for (const auto& operation : caller.operations)
        if (operation.opcode == Opcode::Label)
            occupied.insert(std::get<LabelId>(operation.args[0]).index);
    LabelMap labels;
    for (const auto& operation : callee.operations)
        if (operation.opcode == Opcode::Label) {
            const auto original = std::get<LabelId>(operation.args[0]);
            labels.emplace(original.index, fresh_label(occupied));
        }
    return labels;
}

std::vector<ObjectId> clone_objects(Function& caller, const Function& callee) {
    std::vector<ObjectId> objects;
    const auto prefix = "inline_" + callee.name + "_" + std::to_string(caller.objects.size()) + "_";
    for (const auto& object : callee.objects) {
        // A parameter becomes an independent local copy, preserving pass-by-value semantics
        const auto storage = object.storage == Storage::Parameter ? Storage::Local : object.storage;
        objects.push_back(caller.add_object(prefix + object.name, object.type, storage));
    }
    return objects;
}

ObjectId remap_object(ObjectId object, const std::vector<ObjectId>& objects) {
    // Global objects retain their original identity
    return object.global ? object : objects.at(object.index);
}

Operation clone_operation(Operation operation, const std::vector<ObjectId>& objects,
                          const LabelMap& labels) {
    // Rename local objects and labels, leaving function IDs and constants unchanged
    for (auto& operand : operation.args) {
        if (auto* object = std::get_if<ObjectId>(&operand)) *object = remap_object(*object, objects);
        else if (auto* label = std::get_if<LabelId>(&operand)) *label = labels.at(label->index);
    }
    for (auto& argument : operation.arguments) argument = remap_object(argument, objects);
    return operation;
}

bool fits_budget(const Function& caller, const Function& callee, const InlineOptions& options) {
    if (callee.operations.size() >= options.max_callee_operations) return false;
    if (caller.operations.size() > options.max_caller_operations) return false;

    // Replace one Call with parameter copies, an entry Jump and the cloned body
    // Every non-void Return additionally needs a Copy into the original call destination
    auto remaining = options.max_caller_operations - (caller.operations.size() - 1);
    auto consume = [&](std::size_t count) {
        if (count > remaining) return false;
        remaining -= count;
        return true;
    };
    if (!consume(callee.parameters.size()) || !consume(1) || !consume(callee.operations.size())) return false;
    if (callee.result.kind != TypeKind::Void)
        for (const auto& operation : callee.operations)
            if (operation.opcode == Opcode::Return && !consume(1)) return false;
    return true;
}

void inline_call(Function& caller, std::size_t index, const Function& callee) {
    const auto call = caller.operations[index];
    // Normalized HIR already has a continuation label immediately after Call
    const auto continuation = std::get<LabelId>(caller.operations.at(index + 1).args[0]);
    const auto labels = clone_labels(caller, callee);
    const auto objects = clone_objects(caller, callee);
    std::vector<Operation> replacement;
    for (std::size_t i = 0; i < callee.parameters.size(); ++i)
        replacement.push_back(op(Opcode::Copy, objects.at(callee.parameters[i].index),
                                 call.arguments[i], {}, call.loc));
    const auto entry = std::get<LabelId>(callee.operations.front().args[0]);
    replacement.push_back(op(Opcode::Jump, labels.at(entry.index), {}, {}, call.loc));

    for (const auto& original : callee.operations) {
        auto operation = clone_operation(original, objects, labels);
        if (operation.opcode == Opcode::Return) {
            if (callee.result.kind != TypeKind::Void)
                replacement.push_back(op(Opcode::Copy, call.args[0], operation.args[0], {}, operation.loc));
            // Return must resume the caller instead of returning from it
            replacement.push_back(op(Opcode::Jump, continuation, {}, {}, operation.loc));
        } else replacement.push_back(std::move(operation));
    }

    std::vector<Operation> result;
    result.insert(result.end(), caller.operations.begin(), caller.operations.begin() + index);
    result.insert(result.end(), replacement.begin(), replacement.end());
    result.insert(result.end(), caller.operations.begin() + index + 1, caller.operations.end());
    caller.operations = std::move(result);
    build_cfg(caller);
}
}

bool inline_small_functions(TranslationUnit& unit, const InlineOptions& options) {
    verify(unit);
    // Stable callee bodies make the thresholds independent of function declaration order
    const auto originals = unit.functions;
    std::vector<bool> eligible(originals.size());
    for (std::size_t i = 0; i < originals.size(); ++i) {
        const auto& callee = originals[i];
        // Recursive callees stay as calls to avoid repeatedly expanding a call cycle
        eligible[i] = !callee.external && !callee.variadic && !is_recursive(i, originals);
    }

    bool changed = false;
    for (auto& caller : unit.functions) {
        if (caller.external) continue;
        std::size_t index = 0;
        while (index < caller.operations.size()) {
            const auto& operation = caller.operations[index];
            if (operation.opcode != Opcode::Call) { ++index; continue; }
            const auto id = std::get<FunctionId>(operation.args[1]).index;
            const auto& callee = originals[id];
            if (!eligible[id] || !fits_budget(caller, callee, options)) { ++index; continue; }

            // Build a complete replacement before changing the caller
            auto expanded = caller;
            inline_call(expanded, index, callee);
            if (expanded.operations.size() > options.max_caller_operations) { ++index; continue; }
            caller = std::move(expanded);
            changed = true;
            // Continue through the inserted body to consider its small nested calls
        }
    }
    verify(unit);
    return changed;
}

} // namespace hir
