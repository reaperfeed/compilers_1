#include <catch2/catch_test_macros.hpp>
#include "inliner.hpp"

#include <algorithm>

namespace {
using namespace hir;

struct Fixture {
    TranslationUnit unit;
    ObjectId argument, returned;

    Fixture() {
        unit.functions.resize(2);
        auto& callee = unit.functions[0];
        callee.name = "twice";
        callee.result = Type::int_type();
        callee.parameter_types = {Type::int_type()};
        const auto parameter = callee.add_object("x", Type::int_type(), Storage::Parameter);
        const auto result = callee.add_object("result", Type::int_type());
        callee.operations = {op(Opcode::Add, result, parameter, parameter), op(Opcode::Return, result)};

        auto& caller = unit.functions[1];
        caller.name = "main";
        caller.result = Type::int_type();
        argument = caller.add_object("argument", Type::int_type());
        returned = caller.add_object("returned", Type::int_type());
        auto call = op(Opcode::Call, returned, FunctionId{0});
        call.arguments = {argument};
        caller.operations = {op(Opcode::Constant, argument, Constant{Type::int_type(), int64_t{12}}),
                             call, op(Opcode::Return, returned)};
        build_cfg(unit);
        verify(unit);
    }

    Function& caller() { return unit.functions[1]; }
    Function& callee() { return unit.functions[0]; }
    std::size_t calls() {
        return std::count_if(caller().operations.begin(), caller().operations.end(), [](const Operation& operation) {
            return operation.opcode == Opcode::Call;
        });
    }
};
}

TEST_CASE("Inline: clones parameters and resumes the caller") {
    Fixture x;
    REQUIRE(inline_small_functions(x.unit));
    REQUIRE(x.calls() == 0);
    REQUIRE(x.caller().parameters.empty());
    REQUIRE(x.caller().objects.size() == 4);
    REQUIRE(x.caller().objects[2].storage == Storage::Local);
    REQUIRE(x.callee().objects[0].storage == Storage::Parameter);
    REQUIRE(x.callee().operations.size() == 3);
    REQUIRE(x.caller().operations.back().opcode == Opcode::Return);
    REQUIRE(std::get<ObjectId>(x.caller().operations.back().args[0]) == x.returned);
    REQUIRE_NOTHROW(verify(x.unit));
    REQUIRE_FALSE(inline_small_functions(x.unit));
}

TEST_CASE("Inline: N is a strict callee bound") {
    Fixture x;
    InlineOptions options;
    options.max_callee_operations = x.callee().operations.size();
    REQUIRE_FALSE(inline_small_functions(x.unit, options));
    REQUIRE(x.calls() == 1);
    ++options.max_callee_operations;
    REQUIRE(inline_small_functions(x.unit, options));
    REQUIRE(x.calls() == 0);
}

TEST_CASE("Inline: M includes copies labels and jumps after substitution") {
    Fixture reference;
    inline_small_functions(reference.unit);
    const auto exact_size = reference.caller().operations.size();
    REQUIRE(exact_size == 10);

    Fixture x;
    InlineOptions options;
    options.max_caller_operations = exact_size - 1;
    REQUIRE_FALSE(inline_small_functions(x.unit, options));
    REQUIRE(x.caller().objects.size() == 2);
    options.max_caller_operations = exact_size;
    REQUIRE(inline_small_functions(x.unit, options));
    REQUIRE(x.caller().operations.size() == exact_size);
}

TEST_CASE("Inline: zero limits disable substitution") {
    Fixture x;
    REQUIRE_FALSE(inline_small_functions(x.unit, InlineOptions{0, 256}));
    REQUIRE_FALSE(inline_small_functions(x.unit, InlineOptions{32, 0}));
    REQUIRE(x.calls() == 1);
}

TEST_CASE("Inline: two call sites receive separate objects and labels") {
    Fixture x;
    const auto second_result = x.caller().add_object("second", Type::int_type());
    auto second_call = op(Opcode::Call, second_result, FunctionId{0});
    second_call.arguments = {x.returned};
    x.caller().operations.back() = second_call;
    x.caller().operations.push_back(op(Opcode::Return, second_result));
    build_cfg(x.unit);
    REQUIRE(inline_small_functions(x.unit));
    REQUIRE(x.calls() == 0);
    REQUIRE(x.caller().objects.size() == 7);
    REQUIRE_NOTHROW(verify(x.unit));
}

TEST_CASE("Inline: a limited caller budget permits only the first call") {
    Fixture x;
    auto second_call = x.caller().operations[2];
    x.caller().operations.insert(x.caller().operations.end() - 1, second_call);
    build_cfg(x.unit);
    InlineOptions options;
    options.max_caller_operations = x.caller().operations.size() + 5;
    REQUIRE(inline_small_functions(x.unit, options));
    REQUIRE(x.calls() == 1);
    REQUIRE(x.caller().operations.size() == options.max_caller_operations);
    REQUIRE_NOTHROW(verify(x.unit));
}

TEST_CASE("Inline: all returns in a branching callee resume the caller") {
    Fixture x;
    auto zero = x.callee().add_object("zero", Type::int_type());
    auto condition = x.callee().add_object("condition", Type::bool_type());
    const auto parameter = x.callee().parameters[0];
    x.callee().operations = {
        op(Opcode::Constant, zero, Constant{Type::int_type(), int64_t{0}}),
        op(Opcode::Lt, condition, parameter, zero),
        op(Opcode::Branch, condition, LabelId{1}, LabelId{2}),
        op(Opcode::Label, LabelId{1}), op(Opcode::Return, parameter),
        op(Opcode::Label, LabelId{2}), op(Opcode::Return, zero)
    };
    build_cfg(x.unit);
    REQUIRE(inline_small_functions(x.unit));
    REQUIRE(x.calls() == 0);
    REQUIRE(std::count_if(x.caller().operations.begin(), x.caller().operations.end(), [](const Operation& operation) {
        return operation.opcode == Opcode::Return;
    }) == 1);
    REQUIRE_NOTHROW(verify(x.unit));
}

TEST_CASE("Inline: void returns need only a jump to the continuation") {
    Fixture x;
    x.callee().result = Type::void_type();
    x.callee().operations = {op(Opcode::Return)};
    x.caller().operations[2].args[0] = {};
    x.caller().operations.back().args[0] = x.argument;
    build_cfg(x.unit);
    REQUIRE(inline_small_functions(x.unit));
    REQUIRE(x.calls() == 0);
    REQUIRE_NOTHROW(verify(x.unit));
}

TEST_CASE("Inline: external variadic and recursive callees remain calls") {
    SECTION("external") {
        Fixture x;
        x.callee().external = true;
        x.callee().operations.clear();
        x.callee().objects.clear();
        x.callee().parameters.clear();
        build_cfg(x.unit);
        REQUIRE_FALSE(inline_small_functions(x.unit));
        REQUIRE(x.calls() == 1);
    }
    SECTION("variadic") {
        Fixture x;
        x.callee().variadic = true;
        REQUIRE_FALSE(inline_small_functions(x.unit));
    }
    SECTION("direct recursion") {
        Fixture x;
        auto call = op(Opcode::Call, ObjectId{1}, FunctionId{0});
        call.arguments = {x.callee().parameters[0]};
        x.callee().operations = {call, op(Opcode::Return, ObjectId{1})};
        build_cfg(x.unit);
        REQUIRE_FALSE(inline_small_functions(x.unit));
        REQUIRE(x.calls() == 1);
    }
    SECTION("mutual recursion") {
        Fixture x;
        x.callee().operations = {op(Opcode::Call, ObjectId{1}, FunctionId{1}),
                                 op(Opcode::Return, ObjectId{1})};
        build_cfg(x.unit);
        REQUIRE_FALSE(inline_small_functions(x.unit));
        REQUIRE(x.calls() == 1);
    }
}

TEST_CASE("Inline: nested small calls are expanded within the same caller budget") {
    Fixture x;
    auto wrapper = x.callee();
    wrapper.name = "wrapper";
    auto call = op(Opcode::Call, ObjectId{1}, FunctionId{0});
    call.arguments = {wrapper.parameters[0]};
    wrapper.operations = {call, op(Opcode::Return, ObjectId{1})};
    x.unit.functions.push_back(wrapper);
    x.caller().operations[2].args[1] = FunctionId{2};
    build_cfg(x.unit);
    REQUIRE(inline_small_functions(x.unit));
    REQUIRE(x.calls() == 0);
    REQUIRE_NOTHROW(verify(x.unit));
}

TEST_CASE("Inline: cloned operations retain global object IDs") {
    Fixture x;
    const auto global = x.unit.add_global("counter", Type::int_type());
    const auto parameter = x.callee().parameters[0];
    x.callee().operations = {op(Opcode::Add, global, global, parameter),
                             op(Opcode::Copy, ObjectId{1}, global),
                             op(Opcode::Return, ObjectId{1})};
    build_cfg(x.unit);
    REQUIRE(inline_small_functions(x.unit));
    const auto add = std::find_if(x.caller().operations.begin(), x.caller().operations.end(), [](const Operation& operation) {
        return operation.opcode == Opcode::Add;
    });
    REQUIRE(add != x.caller().operations.end());
    REQUIRE(std::get<ObjectId>(add->args[0]) == global);
    REQUIRE(std::get<ObjectId>(add->args[1]) == global);
    REQUIRE(std::get<ObjectId>(add->args[2]) == ObjectId{2});
}

TEST_CASE("Inline: indirect calls remain calls") {
    Fixture x;
    const auto pointer_type = Type::pointer(Type::function(Type::int_type(), {Type::int_type()}));
    const auto pointer = x.caller().add_object("target", pointer_type, Storage::Parameter);
    x.caller().parameter_types = {pointer_type};
    x.caller().operations[2].opcode = Opcode::CallIndirect;
    x.caller().operations[2].args[1] = pointer;
    build_cfg(x.unit);
    REQUIRE_FALSE(inline_small_functions(x.unit));
    REQUIRE(x.caller().operations[2].opcode == Opcode::CallIndirect);
    REQUIRE(std::get<ObjectId>(x.caller().operations[2].args[1]) == pointer);
}
