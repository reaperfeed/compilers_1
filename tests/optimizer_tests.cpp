#include <catch2/catch_test_macros.hpp>
#include "optimizer.hpp"
#include "loop_optimizer.hpp"
#include <algorithm>
#include <limits>
#include <sstream>
#include <utility>

namespace {
using namespace hir;
struct Fixture {
    TranslationUnit u;
    explicit Fixture(Type result = Type::int_type()) {
        Function f;
        f.name = "test";
        f.result = std::move(result);
        u.functions.push_back(f);
    }
    Function& f() { return u.functions[0]; }
    ObjectId obj(Type t = Type::int_type()) { return f().add_object("v", t); }
    void emit(Operation o) { f().operations.push_back(o); }
    void number(ObjectId id, int64_t n) { emit(op(Opcode::Constant, id, Constant{Type::int_type(), n})); }
    void run() { build_cfg(u); optimize_local(u); }
    std::size_t count(Opcode code) { return std::count_if(f().operations.begin(), f().operations.end(), [=](auto& o) { return o.opcode == code; }); }
};
}

TEST_CASE("Local optimizer: propagates copies and folds a constant chain") {
    Fixture x; auto a=x.obj(), b=x.obj(), c=x.obj(), r=x.obj();
    x.number(a, 2); x.emit(op(Opcode::Copy,b,a)); x.number(c,3);
    x.emit(op(Opcode::Add,r,b,c)); x.emit(op(Opcode::Return,r)); x.run();
    REQUIRE(x.f().operations.size() == 3); // label, constant, return
    REQUIRE(std::get<int64_t>(std::get<Constant>(x.f().operations[1].args[1]).value) == 5);
    std::ostringstream before, after; dump(x.u,before); optimize_local(x.u); dump(x.u,after);
    REQUIRE(before.str() == after.str());
}

TEST_CASE("Local optimizer: integer identities work with an unknown parameter") {
    for (auto code : {Opcode::Add, Opcode::Sub, Opcode::Mul, Opcode::Div}) {
        Fixture x;
        auto a=x.f().add_object("arg",Type::int_type(),Storage::Parameter);
        x.f().parameter_types={Type::int_type()};
        auto b=x.obj(), r=x.obj(); x.number(b,code==Opcode::Add || code==Opcode::Sub ? 0 : 1);
        x.emit(op(code,r,a,b)); x.emit(op(Opcode::Return,r)); x.run();
        REQUIRE(x.count(code)==0); REQUIRE(x.count(Opcode::Copy)==0);
        REQUIRE(std::get<ObjectId>(x.f().operations.back().args[0]) == a);
    }
}

TEST_CASE("Local optimizer: removes overwritten values and dead chains") {
    Fixture x; auto a=x.obj(), b=x.obj(), dead=x.obj();
    x.number(a,1); x.number(b,3); x.emit(op(Opcode::Mul,dead,a,b));
    x.number(a,7); x.emit(op(Opcode::Return,a)); x.run();
    REQUIRE(x.count(Opcode::Constant)==1); REQUIRE(x.count(Opcode::Mul)==0);
}

TEST_CASE("Local optimizer: removes redundant assignment chains") {
    Fixture x;
    auto source = x.f().add_object("source", Type::int_type(), Storage::Parameter);
    x.f().parameter_types = {Type::int_type()};
    auto first = x.obj(), second = x.obj(), result = x.obj();
    x.emit(op(Opcode::Add, first, source, source));
    x.emit(op(Opcode::Copy, second, first));
    x.emit(op(Opcode::Copy, result, second));
    x.emit(op(Opcode::Return, result));
    x.run();
    REQUIRE(x.count(Opcode::Copy) == 0);
    REQUIRE(x.count(Opcode::Add) == 1);
    REQUIRE(std::get<ObjectId>(x.f().operations.back().args[0]) == first);
}

TEST_CASE("Local optimizer: redefinitions invalidate constants") {
    Fixture x; auto a=x.obj(), one=x.obj(), r=x.obj();
    auto p=x.f().add_object("arg",Type::int_type(),Storage::Parameter); x.f().parameter_types={Type::int_type()};
    x.number(a,5); x.emit(op(Opcode::Copy,a,p)); x.number(one,1);
    x.emit(op(Opcode::Add,r,a,one)); x.emit(op(Opcode::Return,r)); x.run();
    REQUIRE(x.count(Opcode::Add)==1);
}

TEST_CASE("Local optimizer: preserves values across block boundaries") {
    Fixture x; auto a=x.obj(), b=x.obj(), r=x.obj();
    x.number(a,2); x.emit(op(Opcode::Jump,LabelId{1})); x.emit(op(Opcode::Label,LabelId{1}));
    x.number(b,3); x.emit(op(Opcode::Add,r,a,b)); x.emit(op(Opcode::Return,r)); x.run();
    REQUIRE(x.count(Opcode::Add)==1); REQUIRE(x.count(Opcode::Constant)==2);
}

TEST_CASE("Local optimizer: aliases cannot make stale constants") {
    Fixture x; auto a=x.obj(), b=x.obj(), r=x.obj(), p=x.obj(Type::pointer(Type::int_type()));
    x.f().objects[a.index].storage = Storage::Local;
    x.number(a,2); x.emit(op(Opcode::AddressOf,p,a)); x.number(b,9);
    x.emit(op(Opcode::Store,p,b)); x.emit(op(Opcode::Add,r,a,b)); x.emit(op(Opcode::Return,r)); x.run();
    REQUIRE(x.count(Opcode::Store)==1); REQUIRE(x.count(Opcode::Add)==1);
    REQUIRE(x.count(Opcode::Constant)==2);
}

TEST_CASE("Local optimizer: preserves unused division by zero and overflow division") {
    for (int64_t divisor : {int64_t{0}, int64_t{-1}}) {
        Fixture x; auto a=x.obj(), b=x.obj(), dead=x.obj(), r=x.obj();
        x.number(a,std::numeric_limits<int64_t>::min()); x.number(b,divisor);
        x.emit(op(Opcode::Div,dead,a,b)); x.number(r,0); x.emit(op(Opcode::Return,r)); x.run();
        REQUIRE(x.count(Opcode::Div)==1);
    }
}

TEST_CASE("Local optimizer: avoids signed overflow during folding") {
    for (auto code : {Opcode::Add,Opcode::Sub,Opcode::Mul}) {
        Fixture x; auto a=x.obj(), b=x.obj(), r=x.obj();
        x.number(a,std::numeric_limits<int64_t>::max()); x.number(b,code==Opcode::Sub ? -2 : 2);
        x.emit(op(code,r,a,b)); x.emit(op(Opcode::Return,r)); x.run(); REQUIRE(x.count(code)==1);
    }
}

TEST_CASE("Local optimizer: floating point identities are left alone") {
    Fixture x; auto a=x.obj(Type::float_type()), b=x.obj(Type::float_type()), r=x.obj(Type::float_type());
    x.f().result=Type::float_type();
    x.emit(op(Opcode::Constant,a,Constant{Type::float_type(),0.0}));
    x.emit(op(Opcode::Constant,b,Constant{Type::float_type(),1.0}));
    x.emit(op(Opcode::Mul,r,a,b)); x.emit(op(Opcode::Return,r)); x.run(); REQUIRE(x.count(Opcode::Mul)==1);
}

TEST_CASE("Local optimizer: preserves global writes and unused calls") {
    Fixture x; auto g=x.u.add_global("global",Type::int_type()); auto r=x.obj();
    Function callee; callee.name="side_effect"; callee.external=true; callee.result=Type::int_type();
    x.u.functions.push_back(callee);
    x.number(g,7); x.emit(op(Opcode::Call,r,FunctionId{1}));
    x.emit(op(Opcode::Return,g)); x.run();
    REQUIRE(x.count(Opcode::Call)==1); REQUIRE(x.count(Opcode::Constant)==1);
}

TEST_CASE("Local optimizer: preserves call arguments while rewriting copies") {
    Fixture x;
    Function callee;
    callee.name = "callee";
    callee.external = true;
    callee.result = Type::int_type();
    callee.parameter_types = {Type::int_type()};
    x.u.functions.push_back(callee);
    auto value = x.obj(), copy = x.obj(), result = x.obj();
    x.number(value, 12);
    x.emit(op(Opcode::Copy, copy, value));
    auto call = op(Opcode::Call, result, FunctionId{1});
    call.arguments = {copy};
    x.emit(call);
    x.emit(op(Opcode::Return, result));

    x.run();
    const auto& calls = x.f().operations;
    const auto it = std::find_if(calls.begin(), calls.end(), [](const auto& operation) {
        return operation.opcode == Opcode::Call;
    });
    REQUIRE(it != calls.end());
    REQUIRE(it->arguments.size() == 1);
}

TEST_CASE("Local optimizer: dead multiplication by zero does not delete a load") {
    Fixture x;
    auto p=x.f().add_object("ptr",Type::pointer(Type::int_type()),Storage::Parameter);
    x.f().parameter_types={Type::pointer(Type::int_type())};
    auto loaded=x.obj(), zero=x.obj(), r=x.obj();
    x.emit(op(Opcode::Load,loaded,p)); x.number(zero,0);
    x.emit(op(Opcode::Mul,r,loaded,zero)); x.emit(op(Opcode::Return,r)); x.run();
    REQUIRE(x.count(Opcode::Mul)==0); REQUIRE(x.count(Opcode::Load)==1);
}

TEST_CASE("Local optimizer: removes unreachable blocks after return") {
    Fixture x;
    auto live = x.obj(), dead = x.obj();
    x.number(live, 7);
    x.emit(op(Opcode::Return, live));
    x.number(dead, 99);
    x.emit(op(Opcode::Return, dead));

    build_cfg(x.u);
    REQUIRE(x.f().cfg.blocks.size() == 2);
    optimize_local(x.u);
    REQUIRE(x.f().cfg.blocks.size() == 1);
    REQUIRE(x.count(Opcode::Constant) == 1);
    REQUIRE(std::get<int64_t>(std::get<Constant>(x.f().operations[1].args[1]).value) == 7);
}

TEST_CASE("Loop analysis: computes RPO dominators and a natural loop") {
    Fixture x(Type::void_type());
    auto condition = x.f().add_object("condition", Type::bool_type(), Storage::Parameter);
    x.f().parameter_types = {Type::bool_type()};
    x.emit(op(Opcode::Label, LabelId{0}));
    x.emit(op(Opcode::Branch, condition, LabelId{1}, LabelId{2}));
    x.emit(op(Opcode::Label, LabelId{1}));
    x.emit(op(Opcode::Jump, LabelId{0}));
    x.emit(op(Opcode::Label, LabelId{2}));
    x.emit(op(Opcode::Return));
    build_cfg(x.u);

    const auto dominators = analyze_dominators(x.f());
    REQUIRE(dominators.rpo.size() == 3);
    REQUIRE(dominators.rpo.front() == 0);
    REQUIRE(dominators.dominators[1][0]);
    REQUIRE(dominators.dominators[1][1]);
    const auto loops = find_natural_loops(x.f(), dominators);
    REQUIRE(loops.size() == 1);
    REQUIRE(loops[0].header == 0);
    REQUIRE(loops[0].preheader == static_cast<std::size_t>(-1));
}

TEST_CASE("Local optimizer: folds constant comparisons and branches") {
    Fixture x;
    auto condition = x.obj(Type::bool_type());
    auto left = x.obj(), right = x.obj();
    auto live = x.obj(), dead = x.obj();
    x.number(left, 2);
    x.number(right, 3);
    x.emit(op(Opcode::Lt, condition, left, right));
    x.emit(op(Opcode::Branch, condition, LabelId{1}, LabelId{2}));
    x.emit(op(Opcode::Label, LabelId{1}));
    x.number(live, 7);
    x.emit(op(Opcode::Return, live));
    x.emit(op(Opcode::Label, LabelId{2}));
    x.number(dead, 99);
    x.emit(op(Opcode::Return, dead));

    x.run();
    REQUIRE(x.f().cfg.blocks.size() == 2);
    REQUIRE(x.count(Opcode::Branch) == 0);
    REQUIRE(x.count(Opcode::Jump) == 1);
    REQUIRE(x.count(Opcode::Constant) == 1);
}

namespace {
struct NestedLoopFixture : Fixture {
    ObjectId invariant, outer_dependent;

    NestedLoopFixture() {
        auto outer_condition = f().add_object("outer", Type::bool_type(), Storage::Parameter);
        auto inner_condition = f().add_object("inner", Type::bool_type(), Storage::Parameter);
        auto a = f().add_object("a", Type::int_type(), Storage::Parameter);
        auto b = f().add_object("b", Type::int_type(), Storage::Parameter);
        f().parameter_types = {Type::bool_type(), Type::bool_type(), Type::int_type(), Type::int_type()};
        auto sum = obj(), index = obj(), one = obj();
        invariant = obj();
        outer_dependent = obj();

        emit(op(Opcode::Label, LabelId{0}));
        number(sum, 0);
        number(index, 0);
        number(one, 1);
        emit(op(Opcode::Jump, LabelId{1}));
        emit(op(Opcode::Label, LabelId{1}));
        emit(op(Opcode::Branch, outer_condition, LabelId{2}, LabelId{6}));
        emit(op(Opcode::Label, LabelId{2}));
        emit(op(Opcode::Jump, LabelId{3}));
        emit(op(Opcode::Label, LabelId{3}));
        emit(op(Opcode::Branch, inner_condition, LabelId{4}, LabelId{5}));
        emit(op(Opcode::Label, LabelId{4}));
        emit(op(Opcode::Mul, invariant, a, b));
        emit(op(Opcode::Add, outer_dependent, invariant, index));
        emit(op(Opcode::Add, sum, sum, outer_dependent));
        emit(op(Opcode::Jump, LabelId{3}));
        emit(op(Opcode::Label, LabelId{5}));
        emit(op(Opcode::Add, index, index, one));
        emit(op(Opcode::Jump, LabelId{1}));
        emit(op(Opcode::Label, LabelId{6}));
        emit(op(Opcode::Return, sum));
        build_cfg(u);
        verify(u);
    }

    LabelId defining_block(ObjectId object) {
        for (const auto& block : f().cfg.blocks)
            for (std::size_t i = block.begin; i < block.end; ++i)
                if (definition(f().operations[i]) == object) return block.label;
        throw std::runtime_error("missing definition");
    }
};
}

TEST_CASE("LICM: one invocation moves an invariant through both nested loops") {
    NestedLoopFixture x;
    REQUIRE(x.defining_block(x.invariant) == LabelId{4});
    REQUIRE(hoist_loop_invariants(x.f()));
    REQUIRE_NOTHROW(verify(x.u));
    REQUIRE(x.defining_block(x.invariant) == LabelId{0});
    // The index changes in the outer loop, so its dependent expression stops here
    REQUIRE(x.defining_block(x.outer_dependent) == LabelId{2});
    REQUIRE_FALSE(hoist_loop_invariants(x.f()));
}

TEST_CASE("LICM: the full optimizer preserves nested invariant dependencies") {
    NestedLoopFixture x;
    optimize_local(x.u);
    REQUIRE(x.defining_block(x.invariant) == LabelId{0});
    REQUIRE(x.defining_block(x.outer_dependent) == LabelId{2});
    std::ostringstream before, after;
    dump(x.u, before);
    optimize_local(x.u);
    dump(x.u, after);
    REQUIRE(before.str() == after.str());
}

TEST_CASE("LICM: keeps a previous value when the loop may run zero times") {
    Fixture x;
    auto condition = x.f().add_object("condition", Type::bool_type(), Storage::Parameter);
    x.f().parameter_types = {Type::bool_type()};
    auto value = x.obj();
    x.number(value, 7);
    x.emit(op(Opcode::Jump, LabelId{1}));
    x.emit(op(Opcode::Label, LabelId{1}));
    x.emit(op(Opcode::Branch, condition, LabelId{2}, LabelId{3}));
    x.emit(op(Opcode::Label, LabelId{2}));
    x.number(value, 99);
    x.emit(op(Opcode::Jump, LabelId{1}));
    x.emit(op(Opcode::Label, LabelId{3}));
    x.emit(op(Opcode::Return, value));
    build_cfg(x.u);
    verify(x.u);
    REQUIRE_FALSE(hoist_loop_invariants(x.f()));
    REQUIRE_NOTHROW(verify(x.u));
}

TEST_CASE("LICM: globals and address-taken objects stay in the loop") {
    NestedLoopFixture x;
    auto global = x.u.add_global("global", Type::int_type());
    auto address = x.obj(Type::pointer(Type::int_type()));
    auto local = x.f().add_object("local", Type::int_type(), Storage::Local);
    const auto body = x.f().cfg.blocks[4].begin + 1;
    x.f().operations.insert(x.f().operations.begin() + body, {
        op(Opcode::Copy, local, global),
        op(Opcode::AddressOf, address, local),
        op(Opcode::Store, address, global)
    });
    build_cfg(x.u);
    verify(x.u);
    hoist_loop_invariants(x.f());
    REQUIRE(x.defining_block(local) == LabelId{4});
    REQUIRE_NOTHROW(verify(x.u));
}

TEST_CASE("Loop analysis: a self-loop keeps its outside predecessor") {
    Fixture x;
    auto condition = x.f().add_object("condition", Type::bool_type(), Storage::Parameter);
    x.f().parameter_types = {Type::bool_type()};
    auto value = x.obj();
    x.emit(op(Opcode::Jump, LabelId{1}));
    x.emit(op(Opcode::Label, LabelId{1}));
    x.number(value, 42);
    x.emit(op(Opcode::Branch, condition, LabelId{1}, LabelId{2}));
    x.emit(op(Opcode::Label, LabelId{2}));
    x.emit(op(Opcode::Return, value));
    build_cfg(x.u);
    const auto loops = find_natural_loops(x.f(), analyze_dominators(x.f()));
    REQUIRE(loops.size() == 1);
    REQUIRE(loops.front().blocks == std::vector<std::size_t>{1});
    REQUIRE(loops.front().preheader == 0);
    REQUIRE(hoist_loop_invariants(x.f()));
    REQUIRE_NOTHROW(verify(x.u));
}

TEST_CASE("LICM: a branch before a loop is not a dedicated preheader") {
    Fixture x;
    auto condition = x.f().add_object("condition", Type::bool_type(), Storage::Parameter);
    x.f().parameter_types = {Type::bool_type()};
    auto value = x.obj();
    auto invariant = x.obj();
    x.number(value, 7);
    x.emit(op(Opcode::Branch, condition, LabelId{1}, LabelId{2}));
    x.emit(op(Opcode::Label, LabelId{1}));
    x.number(invariant, 42);
    x.emit(op(Opcode::Branch, condition, LabelId{1}, LabelId{2}));
    x.emit(op(Opcode::Label, LabelId{2}));
    x.emit(op(Opcode::Return, value));
    build_cfg(x.u);
    REQUIRE_FALSE(hoist_loop_invariants(x.f()));
    REQUIRE_NOTHROW(verify(x.u));
}

TEST_CASE("LICM: keeps potentially trapping conversions inside the loop") {
    NestedLoopFixture x;
    auto real = x.obj(Type::float_type());
    auto converted = x.obj();
    const auto body = x.f().cfg.blocks[4].begin + 1;
    x.f().operations.insert(x.f().operations.begin() + body, {
        op(Opcode::Constant, real, Constant{Type::float_type(), 1e100}),
        op(Opcode::Convert, converted, real)
    });
    build_cfg(x.u);
    verify(x.u);
    hoist_loop_invariants(x.f());
    REQUIRE(x.defining_block(converted) == LabelId{4});
    REQUIRE_NOTHROW(verify(x.u));
}

TEST_CASE("Loop analysis: back edges with the same header form one loop") {
    Fixture x(Type::void_type());
    auto condition = x.f().add_object("condition", Type::bool_type(), Storage::Parameter);
    x.f().parameter_types = {Type::bool_type()};
    x.emit(op(Opcode::Jump, LabelId{1}));
    x.emit(op(Opcode::Label, LabelId{1}));
    x.emit(op(Opcode::Branch, condition, LabelId{2}, LabelId{5}));
    x.emit(op(Opcode::Label, LabelId{2}));
    x.emit(op(Opcode::Branch, condition, LabelId{3}, LabelId{4}));
    for (std::size_t label : {3, 4}) {
        x.emit(op(Opcode::Label, LabelId{label}));
        x.emit(op(Opcode::Jump, LabelId{1}));
    }
    x.emit(op(Opcode::Label, LabelId{5}));
    x.emit(op(Opcode::Return));
    build_cfg(x.u);
    const auto loops = find_natural_loops(x.f(), analyze_dominators(x.f()));
    REQUIRE(loops.size() == 1);
    REQUIRE(loops.front().blocks == std::vector<std::size_t>{1, 2, 3, 4});
    REQUIRE(loops.front().preheader == 0);
}
