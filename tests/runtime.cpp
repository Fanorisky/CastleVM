#include "rook/embed.h"
#include "rook/host.hpp"
#include "rook/vm.hpp"
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <thread>

using namespace rook;
namespace {
void require(bool condition, const char* label) {
    if (!condition) throw std::runtime_error(label);
}
template <class F> void reject(F fn, const std::string& expected) {
    try {
        fn();
    } catch (const std::exception& error) {
        if (std::string(error.what()).find(expected) == std::string::npos) throw;
        return;
    }
    throw std::runtime_error("expected error containing " + expected);
}
// A frame whose registers all hold references, as roots for values made by a test.
struct Host {
    CvContext& ctx;
    std::vector<CvSlot> regs;
    Host(CvContext& ctx, size_t count) : ctx(ctx), regs(count) {
        ctx.references.assign(1, {});
        for (size_t i = 0; i < count; ++i) ctx.references[0].push_back(int(i));
        ctx.stack.push_back({0, regs.data(), 0});
    }
    ~Host() { ctx.stack.pop_back(); }
};
std::string encode(const Program& program) {
    std::ostringstream out;
    save(program, out);
    return out.str();
}
std::string versioned(std::string bytes, int version) {
    bytes.at(4) = char(version);
    return bytes;
}
uint32_t read32(const std::string& bytes, size_t& offset) {
    require(offset <= bytes.size() && bytes.size() - offset >= 4, "truncated test bytecode");
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i)
        value |= uint32_t(static_cast<unsigned char>(bytes[offset++])) << (8 * i);
    return value;
}
void skipString(const std::string& bytes, size_t& offset) {
    const auto size = read32(bytes, offset);
    require(size <= bytes.size() - offset, "truncated test string");
    offset += size;
}
size_t firstClassFreeInstruction(const std::string& bytes) {
    size_t offset = 8 + 4; // Header and entry function.
    const auto files = read32(bytes, offset);
    for (uint32_t i = 0; i < files; ++i) skipString(bytes, offset);
    const auto strings = read32(bytes, offset);
    for (uint32_t i = 0; i < strings; ++i) skipString(bytes, offset);
    require(read32(bytes, offset) == 0, "test fixture unexpectedly has classes");
    const auto functions = read32(bytes, offset);
    require(functions > 0, "test fixture has no function");
    skipString(bytes, offset); // Function name.
    skipString(bytes, offset); // Return type.
    offset += 4 + 12; // Parameter count and source location.
    const auto registers = read32(bytes, offset);
    for (uint32_t i = 0; i < registers; ++i) {
        skipString(bytes, offset);
        skipString(bytes, offset);
    }
    require(read32(bytes, offset) > 0, "test fixture has no instruction");
    require(offset < bytes.size(), "truncated first instruction");
    return offset;
}
Program sample() {
    Program p;
    p.entry = 0;
    p.files = {"example.rk"};
    p.functions.push_back({"main", "Int", 0, {{"Int", "first"}, {"Int", "second"}}, {}, {}});
    p.functions[0].code = {{Op::Int, {}, 0, -1, -1, 20, {}},
                           {Op::Int, {}, 1, -1, -1, 22, {}},
                           {Op::AddI, {}, 0, 0, 1, 0, {}},
                           {Op::Return, {}, 0, -1, -1, 0, {}}};
    return p;
}
void bitwise() {
    auto evaluate = [](Op op, int64_t left, int64_t right) {
        auto p = sample();
        p.functions[0].code[0].imm = left;
        p.functions[0].code[1].imm = right;
        p.functions[0].code[2].op = op;
        std::ostringstream out;
        save(p, out);
        std::istringstream in(out.str());
        return VM(load(in)).run();
    };
    require(evaluate(Op::AndI, 12, 10) == 8 && evaluate(Op::OrI, 12, 10) == 14 &&
                evaluate(Op::XorI, 12, 10) == 6,
            "bitwise result");
    require(evaluate(Op::ShlI, 3, 4) == 48 && evaluate(Op::ShrI, 200, 3) == 25, "shift result");
    // The result of a run is an int, so shift the sign bit back into its range.
    auto sign = sample();
    sign.functions[0].regs = {{"Int", "x"}, {"Int", "count"}};
    sign.functions[0].code = {{Op::Int, {}, 0, -1, -1, 1, {}},
                              {Op::Int, {}, 1, -1, -1, 63, {}},
                              {Op::ShlI, {}, 0, 0, 1, 0, {}},
                              {Op::ShrI, {}, 0, 0, 1, 0, {}},
                              {Op::Return, {}, 0, -1, -1, 0, {}}};
    require(VM(sign).run() == -1, "sign bit or arithmetic shift");
    for (auto op : {Op::ShlI, Op::ShrI})
        for (int count : {-1, 64})
            reject([&] { evaluate(op, 1, count); }, "outside 0 to 63");
    auto p = sample();
    p.functions[0].code[2].op = Op::AndI;
    std::ostringstream out;
    save(p, out);
    auto bytes = out.str();
    bytes[4] = 7;
    std::istringstream old(bytes);
    reject([&] { load(old); }, "bytecode");
}
void codec() {
    auto p = sample();
    std::ostringstream out;
    save(p, out);
    auto bytes = out.str();
    require(bytes.at(4) == bytecodeVersion, "incorrect header");
    for (int version = 1; version <= bytecodeVersion; ++version) {
        // A class-free program using only original opcodes has the same payload in each format.
        bytes[4] = char(version);
        std::istringstream in(bytes);
        auto loaded = load(in);
        require(loaded.inputVersion == version && VM(loaded).run() == 42, "legacy bytecode");
        std::ostringstream encoded;
        save(loaded, encoded);
        require(encoded.str() == out.str(), "noncanonical bytecode");
    }
    for (size_t i = 0; i < bytes.size(); ++i) {
        std::istringstream in(bytes.substr(0, i));
        reject([&] { load(in); }, "bytecode");
    }
    std::istringstream extra(bytes + "x");
    reject([&] { load(extra); }, "trailing");
    bytes[4] = 99;
    std::istringstream future(bytes);
    reject([&] { load(future); }, "version");
    auto& code = p.functions[0].code;
    code[1] = {Op::Jump, {}, -1, -1, -1, 2, {}};
    reject([&] { verify(p); }, "uninitialized register");
    code[1].imm = 100;
    reject([&] { verify(p); }, "index out of range");
    code[1].op = Op::Count;
    reject([&] { verify(p); }, "unknown opcode");
}
void rbcVersions() {
    auto base = sample();
    auto baseBytes = encode(base);
    auto v1Bytes = versioned(baseBytes, 1);
    std::istringstream v1(v1Bytes);
    auto oldBase = load(v1);
    require(oldBase.inputVersion == 1 && VM(oldBase).run() == 42, "RBC 1 base fixture");
    require(encode(oldBase) == baseBytes, "RBC 1 did not canonicalize to RBC 8");

    Program dispatch;
    dispatch.entry = 0;
    dispatch.files = {"dispatch.rk"};
    Function main{"main", "Int", 0,
                   {{"Int", "payload"}, {"Box", "box"}, {"Int", "answer"}}, {}, {}};
    main.code = {{Op::Int, {}, 0, -1, -1, 42, {}},
                 {Op::New, {}, 1, -1, -1, 1, {0}},
                 {Op::Dispatch, {}, 2, -1, -1, 1, {1}},
                 {Op::Return, {}, 2, -1, -1, 0, {}}};
    Function contract{"value", "Int", 1, {{"HasValue", "self"}}, {}, {}};
    Function implementation{"boxValue", "Int", 1,
                            {{"Box", "self"}, {"Int", "answer"}},
                            {{Op::Get, {}, 1, 0, -1, 0, {}},
                             {Op::Return, {}, 1, -1, -1, 0, {}}},
                            {}};
    dispatch.functions = {main, contract, implementation};
    Class interface;
    interface.name = "HasValue";
    interface.abstract = true;
    interface.methods = {1};
    Class box;
    box.name = "Box";
    box.fields = {{"Int", "value"}};
    box.methods = {2};
    box.contracts = {{0, {0}}};
    dispatch.classes = {interface, box};
    const auto dispatchBytes = encode(dispatch);
    auto v2Bytes = versioned(dispatchBytes, 2);
    std::istringstream v2(v2Bytes);
    auto oldDispatch = load(v2);
    require(oldDispatch.inputVersion == 2 && VM(oldDispatch).run() == 42,
            "RBC 2 interface/dispatch fixture");
    require(encode(oldDispatch) == dispatchBytes, "RBC 2 did not canonicalize to RBC 8");
    auto invalidV1Dispatch = versioned(dispatchBytes, 1);
    reject([&] {
        std::istringstream in(invalidV1Dispatch);
        load(in);
    }, "invalid");
    auto classFreeV1Dispatch = versioned(baseBytes, 1);
    const auto firstOpcode = firstClassFreeInstruction(classFreeV1Dispatch);
    require(classFreeV1Dispatch.at(firstOpcode) == char(Op::Int),
            "class-free fixture did not locate its first Int opcode");
    classFreeV1Dispatch.at(firstOpcode) = char(Op::Dispatch);
    reject([&] {
        std::istringstream in(classFreeV1Dispatch);
        load(in);
    }, "invalid or truncated");

    Program extend;
    extend.entry = 0;
    extend.files = {"extend.rk"};
    Function makeChild{"main", "Int", 0,
                       {{"Int", "baseValue"}, {"Base", "base"}, {"Int", "ownValue"},
                        {"Child", "child"}, {"Int", "result"}},
                       {{Op::Int, {}, 0, -1, -1, 10, {}},
                        {Op::New, {}, 1, -1, -1, 0, {0}},
                        {Op::Int, {}, 2, -1, -1, 42, {}},
                        {Op::Extend, {}, 3, 1, -1, 1, {2}},
                        {Op::Get, {}, 4, 3, -1, 1, {}},
                        {Op::Return, {}, 4, -1, -1, 0, {}}},
                       {}};
    extend.functions = {makeChild};
    Class baseClass;
    baseClass.name = "Base";
    baseClass.fields = {{"Int", "baseValue"}};
    Class childClass;
    childClass.name = "Child";
    childClass.base = 0;
    childClass.fields = {{"Int", "baseValue"}, {"Int", "ownValue"}};
    extend.classes = {baseClass, childClass};
    const auto extendBytes = encode(extend);
    auto v3Bytes = versioned(extendBytes, 3);
    std::istringstream v3(v3Bytes);
    auto oldExtend = load(v3);
    require(oldExtend.inputVersion == 3 && VM(oldExtend).run() == 42,
            "RBC 3 Extend fixture");
    require(encode(oldExtend) == extendBytes, "RBC 3 did not canonicalize to RBC 8");
    auto invalidV2Extend = versioned(extendBytes, 2);
    reject([&] {
        std::istringstream in(invalidV2Extend);
        load(in);
    }, "invalid or truncated");
}
void singlePrecision() {
    auto p = sample();
    auto& f = p.functions[0];
    f.regs = {{"Float32", "x"}, {"Float32", "one"}, {"Float", "wide"}, {"Int", "result"}};
    f.code = {{Op::Float32, {}, 0, -1, -1, std::bit_cast<uint32_t>(16777216.0f), {}},
              {Op::Float32, {}, 1, -1, -1, std::bit_cast<uint32_t>(1.0f), {}},
              {Op::AddF32, {}, 0, 0, 1, 0, {}},
              {Op::WidenF32, {}, 2, 0, -1, 0, {}},
              {Op::Builtin, {}, 3, -1, -1, CV_ToInt, {2}},
              {Op::Return, {}, 3, -1, -1, 0, {}}};
    std::stringstream stream;
    save(p, stream);
    require(VM(load(stream)).run() == 16777216, "binary32 arithmetic lost rounding");
    auto bytes = stream.str();
    bytes[4] = 3;
    std::istringstream legacy(bytes);
    reject([&] { load(legacy); }, "invalid or truncated");
    Program narrow;
    narrow.entry = 0;
    narrow.files = {"float32.rk"};
    Function narrowMain{"main", "Int", 0,
                        {{"Float", "wide"}, {"Float32", "narrow"}, {"Float", "widened"},
                         {"Int", "result"}},
                        {{Op::Float, {}, 0, -1, -1, std::bit_cast<int64_t>(0.25), {}},
                         {Op::Builtin, {}, 1, -1, -1, CV_ToFloat32, {0}},
                         {Op::WidenF32, {}, 2, 1, -1, 0, {}},
                         {Op::Builtin, {}, 3, -1, -1, CV_ToInt, {2}},
                         {Op::Return, {}, 3, -1, -1, 0, {}}},
                        {}};
    narrow.functions = {narrowMain};
    const auto narrowBytes = encode(narrow);
    auto narrowV4 = versioned(narrowBytes, 4);
    std::istringstream current(narrowV4);
    auto currentProgram = load(current);
    require(currentProgram.inputVersion == 4 && VM(currentProgram).run() == 0,
            "RBC 4 binary32 builtin fixture");
    require(encode(currentProgram) == narrowBytes, "RBC 4 did not canonicalize to RBC 8");
    auto narrowV3 = versioned(narrowBytes, 3);
    reject([&] {
        std::istringstream old(narrowV3);
        load(old);
    }, "invalid or truncated");
    f.code[0].imm = INT64_MAX;
    reject([&] { verify(p); }, "bad Float32 literal");
    f.code[0].imm = 0;
    f.code[2].op = Op::AddF;
    reject([&] { verify(p); }, "expected Float");
    CvContext ctx;
    auto arg = cv_float(0.1);
    auto value = cv_builtin(&ctx, CV_ToFloat32, &arg);
    require(value.tag == CV_FLOAT32 && value.f32 == 0.1f && display(ctx, value) == "0.1",
            "binary32 callback type or formatting");
    require(std::signbit(cv_narrow(-0.0)) && std::isnan(cv_narrow(NAN)) &&
                cv_narrow(0x1.fffffe8p127) == FLT_MAX && std::isinf(cv_narrow(0x1.ffffffp127)) &&
                cv_narrow(-0x1.ffffffp127) == -INFINITY,
            "narrowing boundaries");
    auto divide = p;
    divide.functions[0].regs = {{"Float32", "x"}, {"Float32", "y"}, {"Int", "result"}};
    divide.functions[0].code = {
        {Op::Float32, {}, 0, -1, -1, std::bit_cast<uint32_t>(0.1f), {}},
        {Op::Float32, {}, 1, -1, -1, std::bit_cast<uint32_t>(-0.0f), {}},
        {Op::DivF32, {}, 0, 0, 1, 0, {}},
        {Op::Int, {}, 2, -1, -1, 0, {}},
        {Op::Return, {}, 2, -1, -1, 0, {}}};
    reject([&] { VM(divide).run(); }, "division by zero");
    ctx.collect(&value, 1);
    require(ctx.heap.empty(), "scalar mistaken for a GC root");
}
void hostBindings() {
    auto p = sample();
    p.externals.push_back({"award", "Int", 1, {{"Int", "value"}}, {}, {}});
    p.functions[0].code[2] = {Op::External, {}, 0, -1, -1, 0, {1}};
    reject([&] { VM(p).run(); }, "unbound native function");
    int bonus = 20;
    CvBinding binding{"award",
                      [](CvContext*, const CvValue* args, int count, void* user) {
                          if (count != 1 || args[0].tag != CV_INT) return cv_void();
                          return cv_int(args[0].i + *static_cast<int*>(user));
                      },
                      &bonus};
    CvHost config{};
    config.bindings = &binding;
    config.count = 1;
    std::ostringstream out;
    save(p, out);
    const auto bytes = out.str();
    char error[16];
    int status = 0;
    auto run = [&] {
        return cv_run_bytes(bytes.data(), bytes.size(), &config, &status, error, sizeof error);
    };
    require(!run() && status == 42 && !error[0], "C binding");
    config.instruction_limit = 2;
    require(run() && !status && error[0] && !error[15], "C host error buffer");
    config.instruction_limit = 0;
    config.bindings = nullptr;
    require(run() && !status && error[0], "missing host bindings");
}
struct Mock : Platform {
    CvContext* owner = nullptr;
    void attach(CvContext* context) override {
        require(!owner && context->platform.get() == this, "wrong platform context");
        owner = context;
    }
    int count = 0;
    int resolutions = 0;
    CvNative resolve(std::string_view name) override {
        if (name != "readFrame") return nullptr;
        ++resolutions;
        return [](CvContext* ctx, const CvValue*, int n, void*) {
            if (n != 0) throw std::runtime_error("unexpected frame arguments");
            return ctx->platform->call(CV_Frame, nullptr);
        };
    }
    CvValue call(CvBuiltin op, const CvValue*) override {
        if (op == CV_Present) {
            ++count;
            return cv_void();
        }
        if (op == CV_Frame) return cv_int(count);
        throw std::runtime_error("unexpected platform call");
    }
    void finish() override { require(count == 1, "invalid frame count"); }
};
void platform() {
    auto p = sample();
    p.functions[0].code = {{Op::Builtin, {}, -1, -1, -1, CV_Present, {}},
                           {Op::Builtin, {}, 0, -1, -1, CV_Frame, {}},
                           {Op::Return, {}, 0, -1, -1, 0, {}}};
    reject([&] { VM(p).run(); }, "no game platform linked");
    Options opts;
    opts.platformFactory = [](const Options&) -> std::unique_ptr<Platform> {
        return std::make_unique<Mock>();
    };
    require(VM(p, opts).run() == 1 && VM(p, opts).run() == 1, "per-VM platform ownership");
    parseOptions(opts, {"--renderer", "custom", "--render-stats"});
    require(opts.renderer == "custom" && opts.renderStats, "platform rendering options");
    reject([&] { parseOptions(opts, {"--renderer"}); }, "missing value");
    p.externals.push_back({"readFrame", "Int", 0, {}, {}, {}});
    p.functions[0].code[1] = {Op::External, {}, 0, -1, -1, 0, {}};
    p.functions[0].code.insert(p.functions[0].code.begin() + 1, p.functions[0].code[1]);
    VM linked(p, opts);
    require(linked.run() == 1 && static_cast<Mock&>(*linked.context().platform).owner == &linked.context() &&
                static_cast<Mock&>(*linked.context().platform).resolutions == 1,
            "cached platform binding");
    VM overridden(p, opts);
    overridden.bind("readFrame", [](CvContext*, const CvValue*, int, void*) { return cv_int(17); });
    require(overridden.run() == 17, "explicit binding precedence");
    CvContext context;
    context.platform = opts.platformFactory(opts);
    reject([&] { cv_external(&context, 0, "missing", CV_INT, nullptr, 0); }, "unbound native");
    reject([&] { cv_external(&context, 1, "readFrame", CV_FLOAT, nullptr, 0); }, "bad native return");
    reject([&] { cv_external(&context, 2, "readFrame", CV_INT, nullptr, 1); }, "frame arguments");
    require(!context.inNative, "native scope restored after an exception");
    std::string longName = "exampleHostExtensionWithALongName";
    cv_bind(
        &context, longName.c_str(),
        [](CvContext*, const CvValue*, int, void*) { return cv_int(24); }, nullptr);
    std::string_view lookup(longName);
    require(context.bindings.contains(lookup), "borrowed name lookup");
    longName.clear();
    require(cv_external(&context, 3, "exampleHostExtensionWithALongName", CV_INT, nullptr, 0).i == 24,
            "binding owns the registered name");
    opts.platformFactory = [](const Options&) -> std::unique_ptr<Platform> { return nullptr; };
    reject([&] { VM(p, opts).run(); }, "platform factory returned null");
}
void recordCopy() {
    auto p = sample();
    p.classes.push_back({"Pair", -1, {{"Int", "x"}, {"Int", "y"}}, {}, false, {}});
    auto& main = p.functions[0];
    main.regs.insert(main.regs.end(), {{"Pair", "source"}, {"Pair", "copy"}});
    main.code.resize(2);
    main.code.insert(main.code.end(), {{Op::New, {}, 2, -1, -1, 0, {0, 1}},
                                       {Op::Call, {}, 3, -1, -1, 1, {2}},
                                       {Op::Set, {}, 3, 1, -1, 0, {}},
                                       {Op::Get, {}, 0, 2, -1, 0, {}},
                                       {Op::Get, {}, 1, 3, -1, 1, {}},
                                       {Op::AddI, {}, 0, 0, 1, 0, {}},
                                       {Op::Return, {}, 0, -1, -1, 0, {}}});
    p.functions.push_back({"duplicate",
                           "Pair",
                           1,
                           {{"Pair", "src"}, {"Int", "x"}, {"Int", "y"}, {"Pair", "dst"}},
                           {{Op::Get, {}, 1, 0, -1, 0, {}},
                            {Op::Get, {}, 2, 0, -1, 1, {}},
                            {Op::New, {}, 3, -1, -1, 0, {1, 2}},
                            {Op::Return, {}, 3, -1, -1, 0, {}}},
                           {}});
    verify(p);
    auto& copy = p.functions[1];
    require(p.recordCopy(copy) == 0, "structural copy recognition");
    Options opts;
    opts.interpret = true;
    VM fast(p, opts);
    require(fast.run() == 42 && fast.context().ticks == 13 && fast.context().heap.size() == 2 &&
                VM(p).run() == 42,
            "copy lost identity or ticks");
    opts.limit = 6;
    reject([&] { VM(p, opts).run(); }, "at duplicate (example.rk:1:1)");
    opts.limit = 13;
    opts.profile = true;
    VM checked(p, opts);
    require(checked.run() == 42 && checked.context().stats.at(1).instructions == 4,
            "profile lost copy instructions");
    copy.name = "Pair.$copy";
    copy.code[2].args = {2, 1};
    require(p.recordCopy(copy) < 0 && VM(p).run() == 40, "reordered fields misidentified as copy");
    copy.code[1].a = 1;
    copy.code[2].args = {1, 1};
    require(p.recordCopy(copy) < 0 && VM(p).run() == 42, "overwritten field misidentified as copy");
}
// Paired instructions and pauses of the interpreter loop must not change results, instruction
// counts or error locations. A profiled run executes every instruction on its own.
void pairs() {
    auto p = sample();
    auto& main = p.functions[0];
    main.regs = {{"Int", "i"},     {"Int", "end"}, {"Bool", "more"}, {"Int", "one"},
                 {"Int", "total"}, {"[Int]", "values"}, {"Int", "x"}, {"Int", "y"}};
    main.code = {{Op::Int, {}, 0, -1, -1, 0, {}},
                 {Op::Int, {}, 4, -1, -1, 0, {}},
                 {Op::Int, {}, 1, -1, -1, 50000, {}},
                 {Op::LessI, {}, 2, 0, 1, 0, {}},
                 {Op::Unless, {}, 2, -1, -1, 9, {}},
                 {Op::Call, {}, 4, -1, -1, 1, {4, 0}},
                 {Op::Int, {}, 3, -1, -1, 1, {}},
                 {Op::AddI, {}, 0, 0, 3, 0, {}},
                 {Op::Jump, {}, -1, -1, -1, 3, {}},
                 {Op::Return, {}, 4, -1, -1, 0, {}}};
    p.functions.push_back({"mix",
                           "Int",
                           2,
                           {{"Int", "a"}, {"Int", "b"}, {"Int", "sum"}, {"Int", "m"}},
                           {{Op::AddI, {}, 2, 0, 1, 0, {}},
                            {Op::Int, {}, 3, -1, -1, 9973, {}},
                            {Op::ModI, {}, 2, 2, 3, 0, {}},
                            {Op::Return, {}, 2, -1, -1, 0, {}}},
                           {}});
    Options opts, single;
    single.interpret = true;
    opts.profile = true;
    VM fast(p, single), counted(p, opts);
    require(VM(p).run() == int(int64_t(49999) * 25000 % 9973), "compiled loop result");
    const int expected = int(int64_t(49999) * 25000 % 9973);
    require(fast.run() == expected && counted.run() == expected, "long loop result");
    require(fast.context().ticks == counted.context().ticks, "paired instruction count");
    main.code = {{Op::Int, {}, 0, -1, -1, 7, {}},
                 {Op::Array, {}, 5, -1, -1, 0, {0}},
                 {Op::Int, {}, 1, -1, -1, 0, {}},
                 {Op::Load, {0, 3, 1}, 6, 5, 1, 0, {}},
                 {Op::Load, {0, 4, 9}, 7, 5, 0, 0, {}},
                 {Op::Return, {}, 6, -1, -1, 0, {}}};
    reject([&] { VM(p).run(); }, "out of bounds for length 1\n  at main (example.rk:4:9)");
    main.code[3] = {Op::Load, {0, 3, 1}, 6, 5, 0, 0, {}};
    main.code[4] = {Op::Move, {0, 4, 9}, 7, 6, -1, 0, {}};
    reject([&] { VM(p).run(); }, "at main (example.rk:3:1)");
}
// A native callback that fails inside its own frame keeps the location it recorded.
void nativeFrame() {
    auto p = sample();
    auto& main = p.functions[0];
    main.regs = {{"Int", "x"}};
    main.code = {{Op::External, {0, 3, 1}, 0, -1, -1, 0, {}}, {Op::Return, {}, 0, -1, -1, 0, {}}};
    p.externals = {{"host", "Int", {}}};
    p.functions.push_back({"helper",
                           "Int",
                           0,
                           {{"Int", "x"}},
                           {{Op::Int, {0, 7, 5}, 0, -1, -1, 0, {}}, {Op::Return, {}, 0, -1, -1, 0, {}}},
                           {}});
    VM vm(p);
    vm.bind("host", [](CvContext* c, const CvValue*, int, void*) -> CvValue {
        // The first instruction of the helper.
        cv_tick(c, c->top + 1, 2);
        throw std::runtime_error("native failure");
    });
    reject([&] { vm.run(); }, "at helper (example.rk:7:5)\n  at main (example.rk:3:1)");
}
// Compilers qualify names with a module. People only see the source name.
void names() {
    require(displayName("$file$src$a::Item") == "Item" &&
                displayName("[$filelocal:3alib$src$inner::Box<$file:sdk$plain::Part>]") == "[Box<Part>]" &&
                displayName("$filepkg3::one::make and $file0::x") == "one::make and x" &&
                displayName("core::Option $file $file-a::b") == "core::Option $file $file-a::b",
            "display names");
    auto p = sample();
    p.functions[0].name = "$file$src$main::start";
    p.functions[0].regs = {{"Int", "x"}};
    p.functions[0].code = {{Op::External, {0, 3, 1}, 0, -1, -1, 0, {}}, {Op::Return, {}, 0, -1, -1, 0, {}}};
    p.externals = {{"host", "Int", {}}};
    VM vm(p);
    vm.bind("host", [](CvContext*, const CvValue*, int, void*) -> CvValue {
        throw std::runtime_error("native failure");
    });
    reject([&] { vm.run(); }, "at start (example.rk:3:1)");
    std::ostringstream listing;
    disassemble(p, listing);
    require(listing.str().find("f0 start(") != std::string::npos, "disassembly names");
}
void nestedReload() {
    auto p = sample();
    p.functions[0].code = {{Op::Call, {}, -1, -1, -1, 1, {}},
                           {Op::Call, {}, 0, -1, -1, 2, {}},
                           {Op::Return, {}, 0, -1, -1, 0, {}}};
    p.functions.push_back(
        {"render",
         "Void",
         0,
         {},
         {{Op::Builtin, {}, -1, -1, -1, CV_Present, {}}, {Op::Return, {}, -1, -1, -1, 0, {}}},
         {}});
    p.functions.push_back({"score",
                           "Int",
                           0,
                           {{"Int", "points"}},
                           {{Op::Int, {}, 0, -1, -1, 1, {}}, {Op::Return, {}, 0, -1, -1, 0, {}}},
                           {}});
    Options opts;
    opts.platformFactory = [](const Options&) -> std::unique_ptr<Platform> {
        return std::make_unique<Mock>();
    };
    VM vm(p, opts);
    p.functions[2].code[0].imm = 42;
    vm.watch([&]() -> std::optional<Program> { return p; });
    require(vm.run() == 42 && (vm.compiled() || vm.context().ticks == 7), "caller did not resume after nested reload");
    opts.limit = 6;
    reject([&] { VM(p, opts).run(); }, "instruction limit exceeded\n  at main (example.rk:1:1)");

    auto endless = sample();
    endless.functions[0].code = {{Op::Builtin, {0, 4, 5}, -1, -1, -1, CV_Present, {}},
                                 {Op::Jump, {0, 5, 5}, -1, -1, -1, 1, {}}};
    opts.limit = 0;
    opts.turns = 100000;
    opts.interpret = true;
    reject([&] { VM(endless, opts).run(); },
           "instruction limit exceeded\n  at main (example.rk:5:5)");
}
struct FrameMock : Mock {
    void finish() override {}
};
Function intFunction(std::string name, std::vector<Slot> regs, std::vector<Ins> code) {
    return {std::move(name), "Int", 0, std::move(regs), std::move(code), {}};
}
// main presents once inside Hero.update, then five times on its own, and returns Hero.update().
Program retrySample() {
    const Ins present{Op::Builtin, {}, -1, -1, -1, CV_Present, {}};
    auto p = sample();
    p.classes.push_back({"Hero", -1, {{"Int", "health"}}, {}});
    p.functions[0].code = {{Op::Call, {}, 0, -1, -1, 1, {}}};
    p.functions[0].code.insert(p.functions[0].code.end(), 5, present);
    p.functions[0].code.push_back({Op::Call, {}, 0, -1, -1, 2, {}});
    p.functions[0].code.push_back({Op::Return, {}, 0, -1, -1, 0, {}});
    p.functions.push_back(intFunction(
        "Hero.update", {{"Int", "value"}},
        {{Op::Int, {}, 0, -1, -1, 1, {}}, present, {Op::Return, {}, 0, -1, -1, 0, {}}}));
    p.functions.push_back(intFunction(
        "score", {{"Int", "value"}},
        {{Op::Int, {}, 0, -1, -1, 1, {}}, {Op::Return, {}, 0, -1, -1, 0, {}}}));
    return p;
}
size_t occurrences(const std::string& text, const std::string& part) {
    size_t count = 0;
    for (size_t at = 0; (at = text.find(part, at)) != text.npos; at += part.size())
        ++count;
    return count;
}
struct Watched {
    int64_t result;
    std::string log;
};
Watched watched(const Program& p, std::function<std::optional<Program>(int)> next) {
    Options opts;
    opts.platformFactory = [](const Options&) -> std::unique_ptr<Platform> {
        return std::make_unique<FrameMock>();
    };
    VM vm(p, opts);
    int frame = 0;
    vm.watch([&] { return next(++frame); });
    std::ostringstream log;
    struct Restore {
        std::streambuf* previous;
        ~Restore() { std::cerr.rdbuf(previous); }
    } restore{std::cerr.rdbuf(log.rdbuf())};
    const auto result = vm.run();
    return {result, log.str()};
}
void pause() {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
}
void retriedReload() {
    const std::string blocked = "keeping current code: function Hero.update is active, will retry";
    const std::string applied = "reloaded at frame boundary";
    const auto original = retrySample();
    auto edited = original;
    edited.functions[1].code[0].imm = 5;
    edited.functions[2].code[0].imm = 10;
    auto run = watched(original, [&](int frame) -> std::optional<Program> {
        if (frame == 1) return edited;
        if (frame == 4) pause();
        return std::nullopt;
    });
    require(run.result == 10 && occurrences(run.log, blocked) == 1 &&
                occurrences(run.log, applied) == 1,
            "pending reload was not applied once idle");

    auto newer = original;
    newer.functions[2].code[0].imm = 20;
    run = watched(original, [&](int frame) -> std::optional<Program> {
        if (frame == 1) return edited;
        if (frame == 2) return newer;
        if (frame == 4) pause();
        return std::nullopt;
    });
    require(run.result == 20 && occurrences(run.log, applied) == 1,
            "newer candidate did not replace the pending reload");

    run = watched(original, [&](int frame) -> std::optional<Program> {
        if (frame == 1) return edited;
        if (frame == 2) throw std::runtime_error("syntax error");
        if (frame == 4) pause();
        return std::nullopt;
    });
    require(run.result == 1 && !occurrences(run.log, applied) &&
                occurrences(run.log, "keeping current code: syntax error") == 1,
            "failed compile kept the pending reload");

    // The entry function never leaves the stack.
    auto loop = original;
    loop.functions[0].code.insert(loop.functions[0].code.begin(), {Op::Int, {}, 0, -1, -1, 0, {}});
    run = watched(original, [&](int frame) -> std::optional<Program> {
        if (frame == 1) return loop;
        if (frame > 3) pause();
        return std::nullopt;
    });
    require(run.result == 1 && !occurrences(run.log, applied) &&
                occurrences(run.log, "function main is active, will retry") == 1,
            "blocked main loop was reported more than once");
}
void suspendedReload() {
    auto p = retrySample();
    p.classes.push_back({"$frame2$task$score", -1, {{"Int", "$state"}}, {3}});
    p.functions[0].regs.push_back({"$frame2$task$score", "task"});
    p.functions[0].code[0] = {Op::Int, {}, 0, -1, -1, 1, {}};
    p.functions[0].code.insert(p.functions[0].code.begin() + 1,
                               {{Op::New, {}, 2, -1, -1, 1, {0}}, {Op::Call, {}, 1, -1, -1, 3, {2}}});
    p.functions[0].code.insert(p.functions[0].code.begin() + 5,
                               {{Op::Int, {}, 0, -1, -1, 0, {}}, {Op::Set, {}, 2, 0, -1, 0, {}}});
    p.functions.push_back({"$frame2$task$score.resume",
                           "Int",
                           1,
                           {{"$frame2$task$score", "self"}, {"Int", "value"}},
                           {{Op::Int, {}, 1, -1, -1, 1, {}}, {Op::Return, {}, 1, -1, -1, 0, {}}},
                           {}});
    auto edited = p;
    edited.functions[2].code[0].imm = 7;
    edited.functions[3].code[0].imm = 7;
    const auto run = watched(p, [&](int frame) -> std::optional<Program> {
        if (frame == 1) return edited;
        if (frame == 3) pause();
        return std::nullopt;
    });
    require(run.result == 7 &&
                occurrences(run.log, "coroutine score is suspended, will retry") == 1 &&
                occurrences(run.log, "reloaded at frame boundary") == 1,
            "suspended coroutine reload was not retried");
}
void rejectedReload() {
    const auto original = retrySample();
    auto rejected = [&](const char* reason, auto edit) {
        auto changed = original;
        changed.functions[2].code[0].imm = 10;
        edit(changed);
        const auto run = watched(original, [&](int frame) -> std::optional<Program> {
            if (frame == 1) return changed;
            if (frame == 4) pause();
            return std::nullopt;
        });
        require(run.result == 1 && !occurrences(run.log, "reloaded") &&
                    occurrences(run.log, "keeping current code: " + std::string(reason) +
                                             ", restart required") == 1,
                reason);
    };
    rejected("class Hero changed layout",
             [](Program& p) { p.classes[0].fields.push_back({"Int", "armor"}); });
    rejected("class Enemy was added", [](Program& p) { p.classes.push_back({"Enemy", -1, {}, {}}); });
    rejected("function bonus was added", [](Program& p) {
        p.functions.push_back(p.functions[2]);
        p.functions.back().name = "bonus";
    });
    rejected("function score changed signature", [](Program& p) {
        p.functions[0].code[6] = {Op::Call, {}, 0, -1, -1, 2, {0}};
        p.functions[2].params = 1;
    });
    rejected("source file list changed", [](Program& p) { p.files.push_back("enemy.rk"); });
}
void frames() {
    Registers file;
    int first, second, third;
    auto* outer = file.push(4, first);
    outer[3].i = 99;
    auto* nested = file.push(4, second);
    require(nested == outer + 4 && file.slots == 8, "overlapping frames");
    file.pop(4, nested, second);
    require(file.push(2, second) == nested && file.slots == 6, "registers not reused");
    // A frame that does not fit moves to another segment, and the current one stays valid.
    auto* large = file.push(Registers::segment, third);
    large[Registers::segment - 1].i = 7;
    require(third == second + 1 && outer[3].i == 99, "large frame");
    file.pop(Registers::segment, large, third);
    require(file.push(Registers::segment, third) == large, "segment not reused");
    file.pop(Registers::segment, large, third);
    file.pop(2, nested, second);
    file.pop(4, outer, first);
    require(file.slots == 0 && file.push(1, first) == outer, "dirty register file");

    // Recursion to exactly the limit. Every frame starts with cleared registers.
    auto deep = sample();
    deep.functions[0].regs = {{"Int", "depth"}, {"Int", "result"}};
    deep.functions[0].code = {{Op::Int, {}, 0, -1, -1, 4095, {}},
                              {Op::Call, {}, 1, -1, -1, 1, {0}},
                              {Op::Return, {}, 1, -1, -1, 0, {}}};
    deep.functions.push_back({"down",
                              "Int",
                              1,
                              {{"Int", "n"}, {"Int", "one"}, {"Bool", "more"}, {"String", "text"},
                               {"Int", "length"}},
                              {{Op::Int, {}, 1, -1, -1, 1, {}},
                               {Op::LessI, {}, 2, 1, 0, 0, {}},
                               {Op::Unless, {}, 2, -1, -1, 6, {}},
                               {Op::SubI, {}, 0, 0, 1, 0, {}},
                               {Op::Call, {}, 1, -1, -1, 1, {0}},
                               {Op::Return, {}, 1, -1, -1, 0, {}},
                               {Op::Builtin, {}, 3, -1, -1, CV_Str, {0}},
                               {Op::Builtin, {}, -1, -1, -1, CV_Collect, {}},
                               {Op::Builtin, {}, 4, -1, -1, CV_HeapSize, {}},
                               {Op::Return, {}, 4, -1, -1, 0, {}}},
                              {}});
    VM limit(deep);
    require(limit.run() == 1 && limit.context().registers.slots == 0, "recursion to the limit");
    deep.functions[0].code[0].imm = 4096;
    reject([&] { VM(deep).run(); }, "stack overflow");
    Options shallow;
    shallow.maxFrames = 100;
    reject([&] { VM(deep, shallow).run(); }, "stack overflow");

    auto p = sample();
    p.externals.push_back({"total", "Int", 12, std::vector<Slot>(12, {"Int", "arg"}), {}, {}});
    p.functions[0].code[2] = {Op::External, {}, 0, -1, -1, 0, {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1}};
    VM vm(p);
    vm.bind("total", [](CvContext*, const CvValue* args, int n, void*) {
        int64_t sum = 0;
        for (int i = 0; i < n; ++i)
            sum += args[i].i;
        return cv_int(sum);
    });
    require(vm.run() == 252 && (vm.compiled() || vm.context().ticks == 4), "wide arguments");
}
void buffers() {
    CvContext ctx;
    int64_t capacity = 0;
    auto grow = [&](void* p, int64_t hint) {
        return static_cast<int64_t*>(cv_grow_buffer(&ctx, p, &capacity, sizeof(int64_t), hint));
    };
    auto* first = grow(nullptr, 2);
    first[0] = 42;
    first[1] = 7;
    auto* second = grow(nullptr, 1);
    second[0] = 8;
    capacity = 2;
    first = grow(first, 2);
    require(capacity == 4 && first[0] == 42 && first[1] == 7, "local buffer growth");
    capacity = 1;
    second = grow(second, 1);
    require(capacity == 2 && second[0] == 8, "independent local buffer growth");
    reject([&] { cv_grow_buffer(&ctx, nullptr, &capacity, SIZE_MAX, 1); }, "capacity exceeded");
    grow(nullptr, INT64_MAX);
    require(capacity > 0 && capacity <= 131072, "bounded initial capacity");
    // Compiled code keeps the address on the machine stack.
    ctx.stackBase = static_cast<const char*>(__builtin_frame_address(0));
    ctx.collect();
    require(first[1] == 7 && second[0] == 8 && ctx.heap.empty(), "untraced frame buffer");
}
void heap() {
    CvContext ctx;
    auto root = cv_array(&ctx, 0, nullptr);
    cv_push(root, cv_array(&ctx, 0, nullptr));
    cv_push(cv_get(root, 0), root);
    cv_push(root, root);
    reject([&] { cv_get(root, -1); }, "index -1 out of bounds for length 2");
    reject([&] { cv_set(root, 2, root); }, "index 2 out of bounds for length 2");
    reject([&] { cv_push(root, cv_int(1)); }, "wrong element type");
    reject([] { cv_bounds_error(INT64_MIN, 0); },
           "index -9223372036854775808 out of bounds for length 0");
    {
        Host host(ctx, 1);
        host.regs[0].obj = root.obj;
        ctx.collect();
        require(ctx.heap.size() == 2 && cv_get(cv_get(root, 0), 0).obj == root.obj, "live cycle");
    }
    ctx.collect();
    require(ctx.heap.empty(), "unreachable cycle");
    auto fresh = cv_string(&ctx, "fresh");
    auto reused = cv_array(&ctx, 0, nullptr);
    require(cv_length(reused).i == 0 && std::string(cv_chars(fresh)) == "fresh" &&
                ctx.heap.size() == 2,
            "old contents survived recycling");

    // Cells of every size keep their contents, and free cells are used again.
    CvContext sizes;
    std::vector<uint8_t> ints(1100, CV_INT);
    std::vector<CvClass> classes;
    for (int count : {0, 1, 2, 7, 15, 16, 17, 60, 200, 1023, 1024, 1100})
        classes.push_back({"Sized", nullptr, nullptr, ints.data(), count, count});
    sizes.load({nullptr, nullptr, classes.data(), nullptr, 0, int(classes.size())}, nullptr, 0);
    auto make = [&](int cls) {
        std::vector<CvValue> values;
        for (int i = 0; i < classes[cls].count; ++i) values.push_back(cv_int(cls * 10000 + i));
        return cv_new(&sizes, cls, classes[cls].count, values.data());
    };
    auto intact = [&](CvValue v, int cls) {
        for (int i = 0; i < classes[cls].count; ++i)
            if (cv_get(v, i).i != cls * 10000 + i) return false;
        return true;
    };
    Host host(sizes, classes.size());
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 300; ++i)
            for (int cls = 0; cls < int(classes.size()); ++cls) {
                auto v = make(cls);
                if (i == 150) host.regs[cls].obj = v.obj;
            }
        sizes.collect();
        require(sizes.heap.size() == classes.size(), "live objects after a collection");
        for (int cls = 0; cls < int(classes.size()); ++cls) {
            CvValue v;
            v.tag = CV_OBJECT;
            v.obj = host.regs[cls].obj;
            require(intact(v, cls), "damaged object");
        }
    }
    // Words that point into a cell keep it. Others do not name a cell.
    auto* cell = static_cast<char*>(host.regs[3].obj);
    require(sizes.heap.find(uintptr_t(cell + 13)) == host.regs[3].obj &&
                sizes.heap.find(uintptr_t(host.regs[11].obj) + 8000) == host.regs[11].obj &&
                !sizes.heap.find(uintptr_t(&sizes)) && !sizes.heap.find(0) &&
                !sizes.heap.find(uintptr_t(cell) & ~uintptr_t(Heap::blockSize - 1)),
            "conservative lookup");

    // Growing an array returns its old storage to the heap.
    CvContext large;
    auto array = cv_array(&large, 0, nullptr);
    for (int i = 0; i < 100000; ++i)
        cv_push(array, cv_int(i));
    require(large.heap.size() == 1 && cv_get(array, 77777).i == 77777, "grown array");
    for (int i = 0; i < 100; ++i) cv_remove(array, 0);
    require(cv_length(array).i == 99900 && cv_get(array, 0).i == 100 && cv_pop(array).i == 99999,
            "removed elements");
    cv_clear(array);
    reject([&] { cv_pop(array); }, "pop from empty array");
    large.collect();
    require(large.heap.empty(), "large backing store");
    for (auto value : {cv_bool(1), cv_float32(1.5f), cv_float(2.5)}) {
        auto packed = cv_array(&large, 1, &value);
        for (int i = 0; i < 9; ++i) cv_push(packed, value);
        cv_remove(packed, 3);
        require(cv_length(packed).i == 9 && cv_equal(cv_get(packed, 8), value).i, "packed elements");
    }

    CvContext text;
    const std::string megabyte(1024 * 1024, 'x');
    for (int i = 0; i < 200; ++i) {
        cv_string(&text, megabyte.c_str());
        require(text.heap.size() <= 5, "large text did not trigger a collection");
    }
}
void gcFrames() {
    CvContext ctx;
    const uint8_t field = CV_INT;
    const CvClass record{"Point", nullptr, nullptr, &field, 1, 1};
    ctx.load({nullptr, nullptr, &record, nullptr, 0, 1}, nullptr, 0);
    Host roots(ctx, 2);
    auto points = cv_array(&ctx, 0, nullptr);
    roots.regs[0].obj = points.obj;
    // Include the fast path used by native code, plus buffers that grow past one block.
    for (int i = 0; i < 12000; ++i) {
        auto* p = cv_object(&ctx, sizeof(CvObject), 0);
        p->fields[0].i = i;
        cv_push(points, cv_reference(CV_OBJECT, p));
    }
    ctx.collect();
    require(ctx.heap.allocations() == 12001 && ctx.heap.size() == 12001, "fast allocation count");
    require(ctx.markWork.capacity() < 4096, "scalar records filled the mark stack");
    auto arrays = cv_array(&ctx, 0, nullptr);
    roots.regs[1].obj = arrays.obj;
    for (int i = 0; i < 9000; ++i) cv_push(arrays, cv_array(&ctx, 0, nullptr));
    ctx.collect();
    auto* storage = ctx.markWork.data();
    require(ctx.markWork.capacity() >= 9000, "wide graph did not fill the mark stack");
    ctx.collect();
    require(ctx.markWork.data() == storage, "reallocated work list for an unchanged scene");
    for (int i = 0; i < 12000; ++i) {
        auto n = cv_int(i);
        cv_new(&ctx, 0, 1, &n);
        require(cv_get(cv_get(points, i), 0).i == i, "overwrote a live cell");
    }
    require(ctx.heap.allocations() == 33002, "retained object count affected allocations");
    roots.regs[0].obj = roots.regs[1].obj = nullptr;
    ctx.collect();
    require(ctx.heap.empty() && ctx.markWork.capacity() <= 4096, "retained scene scratch space");
    auto& m = ctx.metrics;
    require(m.collections >= 4 && m.reclaimed == 33002 && ctx.heap.allocations() == 33002,
            "unprofiled GC counts");
    require(m.gcMs >= 0 && std::abs(m.gcMarkMs + m.gcCleanupMs - m.gcMs) < 1e-6,
            "unprofiled GC phases");
}
void gcSlices() {
    CvContext ctx;
    const uint8_t field = CV_INT;
    const CvClass record{"Point", nullptr, nullptr, &field, 1, 1};
    ctx.load({nullptr, nullptr, &record, nullptr, 0, 1}, nullptr, 0);
    Host roots(ctx, 3);
    auto points = cv_array(&ctx, 0, nullptr);
    roots.regs[0].obj = points.obj;
    for (int i = 0; i < 10000; ++i) {
        auto n = cv_int(i);
        cv_push(points, cv_new(&ctx, 0, 1, &n));
    }
    auto* first = static_cast<HeapObject*>(cv_get(points, 0).obj);
    auto* block = reinterpret_cast<Heap::Block*>(uintptr_t(first) & ~(Heap::blockSize - 1));
    roots.regs[1].obj = first;
    ctx.collect();
    require(!block->scalar && ctx.heap.step(std::chrono::microseconds(0)) == 0, "disabled sweep");
    ctx.heap.step(std::chrono::seconds(1));
    require(block->scalar, "missed a dense block");
    // Reach the same objects twice and cross two mark counter resets.
    roots.regs[2].obj = points.obj;
    auto second = cv_get(points, 1);
    auto* implicit = static_cast<HeapObject*>(second.obj);
    for (int i = 0; i < 512; ++i) {
        ctx.collect();
        require(block->whole && ctx.heap.marked(first) && ctx.heap.size() == 10001,
                "whole block counted twice");
        require(ctx.heap.marked(implicit) && ctx.heap.find(uintptr_t(implicit) + 12) == implicit,
                "interior pointer into dense block");
    }
    ctx.heap.step(std::chrono::seconds(1));
    cv_set(points, 1, cv_get(points, 2));
    ctx.collect();
    require(!block->whole && !block->scalar && ctx.heap.size() == 10000 &&
                !ctx.heap.marked(implicit) && !ctx.heap.find(uintptr_t(second.obj)),
            "kept a missing array element");
    ctx.heap.step(std::chrono::seconds(1));
    auto n = cv_int(-1);
    cv_set(points, 1, cv_new(&ctx, 0, 1, &n));
    ctx.collect();
    require(ctx.heap.size() == 10001 && cv_get(cv_get(points, 1), 0).i == -1, "refilled gap");
    cv_clear(points);
    ctx.collect();
    require(ctx.heap.size() == 2 && ctx.heap.marked(first), "lost an independent root");

    // The next allocation can race ahead of the next slice on the same thread.
    auto keep = cv_string(&ctx, "still here after sweeping a block full of text");
    roots.regs[1].obj = keep.obj;
    for (int round = 0; round < 12; ++round) {
        for (int i = 0; i < 3000; ++i) cv_string(&ctx, "garbage that owns external storage");
        ctx.collect();
        ctx.heap.step(std::chrono::microseconds(1));
        for (int i = 0; i < 500; ++i) cv_string(&ctx, "more garbage with external storage");
        ctx.heap.step(std::chrono::seconds(1));
        require(std::string(cv_chars(keep)) == "still here after sweeping a block full of text",
                "swept live text");
    }
    ctx.collect();
    require(ctx.heap.size() == 2 && ctx.heap.allocations() == 52003, "sweep changed object count");
}
void gcProfile() {
    gcFrames();
    gcSlices();
    CvContext profile;
    profile.options.profile = true;
    std::ostringstream report;
    auto* previous = std::cerr.rdbuf(report.rdbuf());
    for (int i = 0; i < 256; ++i)
        cv_array(&profile, 0, nullptr);
    profile.heap.threshold = 0;
    cv_array(&profile, 0, nullptr);
    profile.finish();
    std::cerr.rdbuf(previous);
    require(report.str().find("Castle GC event: heap_before=256 heap_after=0 reclaimed=256 pause_ms=") !=
                std::string::npos,
            "profile omitted GC event details");
    require(report.str().find("Castle GC end: heap_live=1") != std::string::npos,
            "profile omitted final live heap size");

    CvContext ordinary;
    std::ostringstream quiet;
    previous = std::cerr.rdbuf(quiet.rdbuf());
    for (int i = 0; i < 257; ++i)
        cv_array(&ordinary, 0, nullptr);
    ordinary.finish();
    std::cerr.rdbuf(previous);
    require(quiet.str().empty(), "unprofiled GC emitted timing output");
}
void stdlib() {
    Options opts;
    parseOptions(opts, {"--renderer", "custom", "--", "first", "--headless", "--debug"}, true);
    require(opts.renderer == "custom" && !opts.headless && !opts.debug &&
                opts.applicationArgs == std::vector<std::string>{"first", "--headless", "--debug"},
            "application args were not separated from runtime flags");
    Options plain;
    parseOptions(plain, {"folder", "--headless", "--", "-x"});
    require(plain.headless && plain.applicationArgs == std::vector<std::string>{"folder", "-x"},
            "words without a dash belong to the program");

    CvContext ctx;
    ctx.options = opts;
    auto args = cv_builtin(&ctx, CV_StdArgs, nullptr);
    require(cv_length(args).i == 3 && display(ctx, cv_get(args, 0)) == "first" &&
                display(ctx, cv_get(args, 2)) == "--debug",
            "application arguments were not returned as strings");

    auto input = cv_string(&ctx, R"({"k":"\uD83D\uDE80\u0000","n":9.001e999})");
    auto tokens = cv_builtin(&ctx, CV_StdJsonTokens, &input);
    const auto text = cv_get(tokens, 8);
    require(display(ctx, cv_get(tokens, 0)) == "ok" &&
                display(ctx, text) == std::string("\xF0\x9F\x9A\x80\0", 5) &&
                display(ctx, cv_get(tokens, 16)) == "9.001e999",
            "JSON tokenizer did not preserve Unicode or number spelling");
    auto quoted = cv_builtin(&ctx, CV_StdJsonQuote, &text);
    require(display(ctx, cv_get(quoted, 0)) == "\"🚀\\u0000\"", "JSON string escaping");
    auto invalid = cv_string(&ctx, R"("\ud800")");
    tokens = cv_builtin(&ctx, CV_StdJsonTokens, &invalid);
    require(display(ctx, cv_get(tokens, 0)) == "error", "unpaired surrogate was accepted");

    auto number = cv_string(&ctx, "-1.25e2");
    auto parsed = cv_builtin(&ctx, CV_StdJsonFloat, &number);
    require(cv_length(parsed).i == 1 && cv_get(parsed, 0).f == -125, "JSON number conversion");
    number = cv_string(&ctx, "1e9999");
    parsed = cv_builtin(&ctx, CV_StdJsonFloat, &number);
    require(cv_length(parsed).i == 0, "JSON number overflow was accepted");

    auto pathParts = std::array<CvValue, 2>{cv_string(&ctx, "a/"), cv_string(&ctx, "b/../c.txt")};
    require(display(ctx, cv_builtin(&ctx, CV_StdPathJoin, pathParts.data())) == "a/c.txt",
            "path join normalization");
#ifdef _WIN32
    require(_wputenv_s(L"CASTLE_STDLIB_TEST", L"\u03BB") == 0, "set environment");
#else
    require(setenv("CASTLE_STDLIB_TEST", "\xCE\xBB", 1) == 0, "set environment");
#endif
    auto variable = cv_string(&ctx, "CASTLE_STDLIB_TEST");
    auto found = cv_builtin(&ctx, CV_StdEnvGet, &variable);
    require(cv_length(found).i == 1 && display(ctx, cv_get(found, 0)) == "\xCE\xBB",
            "environment value is not UTF-8");
    variable = cv_string(&ctx, "CASTLE_STDLIB_MISSING");
    require(cv_length(cv_builtin(&ctx, CV_StdEnvGet, &variable)).i == 0,
            "missing environment variable was returned");
    require(cv_builtin(&ctx, CV_StdUnixMillis, nullptr).tag == CV_INT &&
                cv_builtin(&ctx, CV_StdMonotonicMillis, nullptr).tag == CV_INT,
            "clock builtins did not return Int");

    const uint8_t original[] = {0, 1, 127, 128, 255};
    auto byteValue = cv_bytes(&ctx, sizeof original, original);
    require(byteValue.tag == CV_BYTES && cv_bytes_size(byteValue) == sizeof original &&
                cv_bytes_data(byteValue)[4] == 255 && cv_length(byteValue).i == 5,
            "managed Bytes value");
    std::array<CvValue, 3> byteArgs{byteValue, cv_int(1), cv_int(255)};
    cv_builtin(&ctx, CV_StdBytesSet, byteArgs.data());
    require(cv_builtin(&ctx, CV_StdBytesGet, byteArgs.data()).i == 255,
            "Bytes get and set");
    byteArgs[1] = cv_int(1);
    byteArgs[2] = cv_int(3);
    auto slice = cv_builtin(&ctx, CV_StdBytesSlice, byteArgs.data());
    require(cv_bytes_size(slice) == 3 && cv_bytes_data(slice)[0] == 255 &&
                cv_bytes_data(slice)[2] == 128,
            "Bytes slice");
    std::array<CvValue, 2> pair{slice, slice};
    auto combined = cv_builtin(&ctx, CV_StdBytesConcat, pair.data());
    require(cv_bytes_size(combined) == 6 && cv_bytes_data(combined)[3] == 255,
            "Bytes concatenation");
    pair[0] = byteValue;
    auto array = cv_builtin(&ctx, CV_StdBytesToArray, pair.data());
    require(cv_length(array).i == 5 && cv_get(array, 4).i == 255, "Bytes to array");
    auto badIndex = std::array<CvValue, 3>{byteValue, cv_int(5), cv_int(0)};
    reject([&] { cv_builtin(&ctx, CV_StdBytesGet, badIndex.data()); }, "out of bounds");
    reject([&] { cv_builtin(&ctx, CV_StdBytesSet, badIndex.data()); }, "out of bounds");
    badIndex[1] = cv_int(0);
    badIndex[2] = cv_int(256);
    reject([&] { cv_builtin(&ctx, CV_StdBytesSet, badIndex.data()); }, "between 0 and 255");
    const std::array<CvValue, 1> invalidValues{cv_int(256)};
    std::array<CvValue, 1> invalidArray{cv_array(&ctx, 1, invalidValues.data())};
    reject([&] { cv_builtin(&ctx, CV_StdBytesFromArray, invalidArray.data()); },
           "between 0 and 255");
    std::array<CvValue, 1> invalidUtf8{cv_bytes(&ctx, 2, original + 3)};
    require(cv_length(cv_builtin(&ctx, CV_StdDecodeUtf8, invalidUtf8.data())).i == 0,
            "invalid UTF-8 Bytes were accepted");

    std::error_code probeError;
    auto probePath = host::executablePath(probeError).parent_path() / "process_probe";
#ifdef _WIN32
    probePath += ".exe";
#endif
    auto probe = probePath.string();
    auto executable = cv_string(&ctx, probe.c_str());
    auto argument = cv_string(&ctx, "space and shell ; $(touch nope)");
    std::array<CvValue, 1> processArgs{argument};
    auto argArray = cv_array(&ctx, int(processArgs.size()), processArgs.data());
    std::array<CvValue, 2> runArgs{executable, argArray};
    auto processResult = cv_builtin(&ctx, CV_StdProcessRun, runArgs.data());
    require(display(ctx, cv_get(processResult, 0)) == "ok" &&
                display(ctx, cv_get(processResult, 1)) == "0" &&
                display(ctx, cv_get(processResult, 2)) == "space and shell ; $(touch nope)" &&
                display(ctx, cv_get(processResult, 3)).empty(),
            "process argument boundaries or captured output");
    auto failFlag = cv_string(&ctx, "--fail");
    std::array<CvValue, 1> failArgs{failFlag};
    runArgs[1] = cv_array(&ctx, 1, failArgs.data());
    processResult = cv_builtin(&ctx, CV_StdProcessRun, runArgs.data());
    require(display(ctx, cv_get(processResult, 0)) == "ok" &&
                display(ctx, cv_get(processResult, 1)) == "1",
            "nonzero process exit should be a completed result");
    executable = cv_string(&ctx, "/not/a/rook/process");
    runArgs[0] = executable;
    runArgs[1] = argArray;
    processResult = cv_builtin(&ctx, CV_StdProcessRun, runArgs.data());
    require(display(ctx, cv_get(processResult, 0)) == "error" &&
                display(ctx, cv_get(processResult, 1)).find("cannot launch") == 0,
            "missing process executable should be a launch error");

    executable = cv_string(&ctx, probe.c_str());
    auto sleepFlag = cv_string(&ctx, "--sleep");
    auto delay = cv_string(&ctx, "20");
    std::array<CvValue, 2> delayArgs{sleepFlag, delay};
    runArgs = {executable, cv_array(&ctx, 2, delayArgs.data())};
    auto started = cv_builtin(&ctx, CV_StdProcessStart, runArgs.data());
    require(display(ctx, cv_get(started, 0)) == "ok", "asynchronous process launch failed");
    auto handle = cv_get(started, 1);
    std::array<CvValue, 1> pollArgs{handle};
    auto polled = cv_builtin(&ctx, CV_StdProcessPoll, pollArgs.data());
    require(display(ctx, cv_get(polled, 0)) == "pending", "process poll did not yield pending");
    for (int i = 0; i < 100 && display(ctx, cv_get(polled, 0)) == "pending"; ++i)
        polled = cv_builtin(&ctx, CV_StdProcessPoll, pollArgs.data());
    require(display(ctx, cv_get(polled, 0)) == "done" && display(ctx, cv_get(polled, 1)) == "0",
            "asynchronous process did not complete successfully");

    const auto echoFlag = cv_string(&ctx, "--echo"), nowhere = cv_string(&ctx, "");
    const auto child = [&](CvValue flag, CvValue directory) {
        const CvValue open[]{executable, cv_array(&ctx, 1, &flag), directory};
        return cv_builtin(&ctx, CV_StdProcessOpen, open);
    };
    const auto echo = child(echoFlag, nowhere);
    require(display(ctx, cv_get(echo, 0)) == "ok", "two-way process launch failed");
    const auto id = cv_get(echo, 1);
    std::vector<uint8_t> sent(300000);
    for (size_t i = 0; i < sent.size(); ++i) sent[i] = uint8_t(i * 7);
    const CvValue write[]{id, cv_bytes(&ctx, int(sent.size()), sent.data()), cv_bool(false)};
    require(display(ctx, cv_get(cv_builtin(&ctx, CV_StdProcessWrite, write), 0)) == "ok", "write");
    std::string received, state, code, complaint;
    const auto listen = [&](auto enough) {
        for (int i = 0; i < 5000 && !enough(); ++i) {
            const auto reply = cv_builtin(&ctx, CV_StdProcessRead, &id);
            state = display(ctx, cv_get(reply, 0));
            code = display(ctx, cv_get(reply, 1));
            received += display(ctx, cv_get(reply, 2));
            complaint += display(ctx, cv_get(reply, 3));
            if (state == "running") std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    listen([&] { return received.size() >= 290000; });
    require(state == "running" && received.size() >= 290000, "reading while the process runs");
    const CvValue last[]{id, cv_bytes(&ctx, 0, nullptr), cv_bool(true)};
    cv_builtin(&ctx, CV_StdProcessWrite, last);
    require(display(ctx, cv_get(cv_builtin(&ctx, CV_StdProcessWrite, write), 0)) == "error",
            "write after the end");
    listen([&] { return state == "done"; });
    require(code == "7" && complaint == "end" &&
                received == std::string(sent.begin(), sent.end()),
            "two-way process output");
    require(display(ctx, cv_get(cv_builtin(&ctx, CV_StdProcessRead, &id), 0)) == "error",
            "ended process keeps no handle");
    const auto stopped = cv_get(child(echoFlag, nowhere), 1);
    cv_builtin(&ctx, CV_StdProcessStop, &stopped);
    require(display(ctx, cv_get(cv_builtin(&ctx, CV_StdProcessRead, &stopped), 0)) == "error",
            "stopped process");
    require(display(ctx, cv_get(child(echoFlag, cv_string(&ctx, "/no/such/folder")), 0)) == "error",
            "missing directory");
    const auto closed = cv_get(child(cv_string(&ctx, "--fail"), nowhere), 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const CvValue late[]{closed, write[1], cv_bool(false)};
    cv_builtin(&ctx, CV_StdProcessWrite, late);

    auto p = sample();
    p.functions[0].code[0] = {Op::Builtin, {}, 0, -1, -1, CV_StdUnixMillis, {}};
    const auto encoded = encode(p);
    std::istringstream current(encoded);
    require(load(current).inputVersion == bytecodeVersion, "new builtin encoding");
    Program byteProgram;
    byteProgram.entry = 0;
    byteProgram.files = {"bytes.rk"};
    byteProgram.functions.push_back({"main", "Int", 0,
                                     {{"[Int]", "source"}, {"Bytes", "result"}, {"Int", "code"}},
                                     {{Op::Array, {}, 0, -1, -1, 0, {}},
                                      {Op::Builtin, {}, 1, -1, -1, CV_StdBytesFromArray, {0}},
                                      {Op::Int, {}, 2, -1, -1, 0, {}},
                                      {Op::Return, {}, 2, -1, -1, 0, {}}},
                                     {}});
    std::stringstream byteStream;
    save(byteProgram, byteStream);
    require(load(byteStream).inputVersion == bytecodeVersion, "Bytes type verification");
    auto oldBytes = encode(byteProgram);
    oldBytes[4] = 5;
    reject([&] {
        std::istringstream stream(oldBytes);
        load(stream);
    }, "invalid");

    Program asyncBuiltin;
    asyncBuiltin.entry = 0;
    asyncBuiltin.files = {"process.rk"};
    asyncBuiltin.functions.push_back({"main", "Int", 0,
                                      {{"String", "executable"}, {"[String]", "args"},
                                       {"[String]", "result"}, {"Int", "code"}},
                                      {{Op::String, {}, 0, -1, -1, 0, {}},
                                       {Op::Array, {}, 1, -1, -1, 0, {}},
                                       {Op::Builtin, {}, 2, -1, -1, CV_StdProcessStart, {0, 1}},
                                       {Op::Int, {}, 3, -1, -1, 0, {}},
                                       {Op::Return, {}, 3, -1, -1, 0, {}}},
                                      {}});
    asyncBuiltin.strings = {"/usr/bin/true"};
    auto oldAsync = encode(asyncBuiltin);
    oldAsync[4] = 6;
    reject([&] {
        std::istringstream stream(oldAsync);
        load(stream);
    }, "asynchronous process builtins require RBC 7");
    Program regexBuiltin = asyncBuiltin;
    regexBuiltin.functions[0].regs[1] = {"String", "flags"};
    regexBuiltin.functions[0].code[1] = {Op::String, {}, 1, -1, -1, 0, {}};
    regexBuiltin.functions[0].code[2].imm = CV_StdRegexCompile;
    auto oldRegex = encode(regexBuiltin);
    oldRegex[4] = 7;
    reject([&] {
        std::istringstream stream(oldRegex);
        load(stream);
    }, "builtin requires RBC 8");
}
void listenerLifetime() {
    CvContext ctx;
    auto host = std::make_unique<Host>(ctx, 1);
    auto listen = [&](int port) {
        const CvValue args[]{cv_string(&ctx, "127.0.0.1"), cv_int(port), cv_string(&ctx, ""),
                             cv_string(&ctx, "")};
        // Trigger a collection between opening the socket and returning its handle.
        ctx.heap.threshold = 0;
        auto reply = cv_builtin(&ctx, CV_StdHttpListen, args);
        require(display(ctx, cv_get(reply, 0)) == "ok", "could not bind released listener");
        return reply;
    };
    auto opened = listen(0);
    const int port = std::stoi(display(ctx, cv_get(opened, 2)));
    const auto root = cv_get(opened, 1);
    host->regs[0].obj = root.obj;
    ctx.collect();
    auto waiting = cv_builtin(&ctx, CV_StdHttpAccept, &root);
    require(display(ctx, cv_get(waiting, 0)) == "pending", "GC closed a reachable listener");
    host.reset();
    ctx.collect();
    auto rebound = listen(port);
    auto handle = cv_get(rebound, 1);
    cv_builtin(&ctx, CV_StdHttpClose, &handle);
    ctx.collect();

    ctx.options.stringBudget = 10;
    reject([&] { listen(port); }, "string allocation budget exceeded");
    ctx.options.stringBudget = 0;
    listen(port);
    ctx.collect();
}

void handleAllocation() {
    CvContext ctx;
    auto empty = cv_array(&ctx, 0, nullptr);
    std::error_code probeError;
    auto probePath = host::executablePath(probeError).parent_path() / "process_probe";
#ifdef _WIN32
    probePath += ".exe";
#endif
    auto probe = probePath.string();
    auto sleepFlag = cv_string(&ctx, "--sleep");
    auto delay = cv_string(&ctx, "30000");
    const CvValue sleepArgs[]{sleepFlag, delay};
    auto sleepArray = cv_array(&ctx, 2, sleepArgs);
    const CvValue child[]{cv_string(&ctx, probe.c_str()), sleepArray};
    const CvValue client[]{cv_string(&ctx, "GET"), cv_string(&ctx, "http://127.0.0.1/"), empty,
                           cv_bytes(&ctx, 0, nullptr), cv_string(&ctx, "")};
    ctx.options.stringBudget = 1;
    reject([&] { cv_builtin(&ctx, CV_StdProcessStart, child); }, "string allocation budget");
    reject([&] { cv_builtin(&ctx, CV_StdHttpStart, client); }, "string allocation budget");
    ctx.options.stringBudget = 0;

    // Both registries start at handle 1. Neither operation could return it.
    auto id = cv_string(&ctx, "1");
    auto process = cv_builtin(&ctx, CV_StdProcessPoll, &id);
    require(display(ctx, cv_get(process, 1)) == "unknown process handle", "child still running");
    auto http = cv_builtin(&ctx, CV_StdHttpPoll, &id);
    require(display(ctx, cv_get(http, 1)) == "HTTP: connection closed", "client still running");
}

void networking() {
    CvContext ctx;
    ctx.options.profile = true;
    ctx.inNative = true;
    auto str = [&](const char* s) { return cv_string(&ctx, s); };
    auto call = [&](CvBuiltin op, std::initializer_list<CvValue> args) {
        return cv_builtin(&ctx, op, args.begin());
    };
    auto field = [&](CvValue reply, int i) { return display(ctx, cv_get(reply, i)); };
    auto empty = cv_array(&ctx, 0, nullptr);
    uint8_t bytes[]{0, 127, 255};
    auto body = cv_bytes(&ctx, sizeof bytes, bytes);
    auto listen = call(CV_StdHttpListen, {str("127.0.0.1"), cv_int(0), str(""), str("")});
    require(field(listen, 0) == "ok", "could not listen on localhost");
    auto listener = cv_get(listen, 1);
    auto url = "http://127.0.0.1:" + field(listen, 2) + "/data";
    auto start = call(CV_StdHttpStart, {str("POST"), str(url.c_str()), empty, body, str("")});
    require(field(start, 0) == "ok", "HTTP client start");
    auto client = cv_get(start, 1);
    CvValue peer = cv_void();
    bool answered = false, sent = false, received = false;
    for (int i = 0; i < 5000 && !(sent && received); ++i) {
        if (!received) {
            auto response = call(CV_StdHttpPoll, {client});
            if (field(response, 0) != "pending") {
                require(field(response, 0) == "ok" && field(response, 1) == "201" &&
                            field(response, 2) == std::string("\0\x7f\xff", 3),
                        "binary response");
                received = true;
            }
        }
        if (peer.tag == CV_VOID) {
            auto accepted = call(CV_StdHttpAccept, {listener});
            if (field(accepted, 0) == "ok") peer = cv_get(accepted, 1);
        }
        if (peer.tag == CV_VOID || sent) continue;
        auto request = call(CV_StdHttpPoll, {peer});
        if (field(request, 0) == "pending") continue;
        require(field(request, 0) == "ok", "HTTP request failed");
        if (answered) {
            sent = true;
        } else {
            require(field(request, 1) == "POST" && field(request, 2) == "/data" &&
                        field(request, 3) == std::string("\0\x7f\xff", 3),
                    "binary request");
            auto reply = call(CV_StdHttpReply, {peer, cv_int(201), empty, body});
            require(field(reply, 0) == "ok", "HTTP response failed");
            answered = true;
        }
    }
    require(sent && received && ctx.metrics.httpCompleted == 2, "HTTP did not complete");
    call(CV_StdHttpClose, {listener});
    // Older programs keep the original file name in the trace.
    const char* files[] = {"score.rook"};
    const CvFunction fns[] = {{"$frame5$task$submit.resume", 1, 1, CV_RESUMES}};
    const CvClass cls{"$frame5$task$submit", nullptr, nullptr, nullptr, 0, 1};
    const CvSite site{0, 0, 14, 9};
    ctx.load({files, fns, &cls, &site, 1, 1}, nullptr, 0);
    auto* record = ctx.calls.get();
    record->self = cv_new(&ctx, 0, 0, nullptr).obj;
    cv_profile_enter(&ctx, record, 0);
    cv_tick(&ctx, record, 0);
    std::ostringstream log;
    auto* previous = std::cerr.rdbuf(log.rdbuf());
    auto closed = call(CV_StdHttpAccept, {listener});
    std::cerr.rdbuf(previous);
    cv_profile_leave(&ctx, record, false);
    --ctx.top;
    require(log.str().find("Castle async error: HTTP\n  at async submit (score.rook:14:9)") !=
                std::string::npos, "missing async caller in HTTP profile");
    require(field(closed, 0) == "error", "closed listener");
    auto invalid = call(CV_StdHttpStart, {str("GET"), str("https://"), empty, body, str("")});
    require(field(invalid, 0) == "error" && ctx.metrics.httpErrors == 2, "bad HTTP URL");
}

void streaming() {
    CvContext ctx;
    Host host(ctx, 2);
    ctx.inNative = true;
    auto str = [&](const char* s) { return cv_string(&ctx, s); };
    auto call = [&](CvBuiltin op, std::initializer_list<CvValue> args) {
        return cv_builtin(&ctx, op, args.begin());
    };
    auto field = [&](CvValue reply, int i) { return display(ctx, cv_get(reply, i)); };
    auto finish = [&](CvBuiltin op, std::initializer_list<CvValue> args) {
        auto reply = call(op, args);
        for (int i = 0; i < 5000 && field(reply, 0) == "pending"; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            reply = call(op, args);
        }
        return reply;
    };
    auto listen = call(CV_StdTcpListen, {str("127.0.0.1"), cv_int(0), str(""), str("")});
    require(field(listen, 0) == "ok", "TCP listen");
    auto listener = cv_get(listen, 1);
    const int port = std::stoi(field(listen, 2));
    auto connect = call(CV_StdTcpConnect, {str("127.0.0.1"), cv_int(port), cv_bool(false), str("")});
    require(field(connect, 0) == "ok", "TCP connect");
    auto client = cv_get(connect, 1);
    require(field(finish(CV_StdTcpFlush, {client, cv_bool(false)}), 0) == "ok", "TCP opened");
    auto accepted = finish(CV_StdTcpAccept, {listener});
    require(field(accepted, 0) == "ok" && field(accepted, 2).starts_with("127.0.0.1:"), "peer");
    auto server = cv_get(accepted, 1);

    uint8_t bytes[]{0, 10, 255};
    call(CV_StdTcpWrite, {client, cv_bytes(&ctx, sizeof bytes, bytes)});
    require(field(finish(CV_StdTcpFlush, {client, cv_bool(true)}), 0) == "ok", "TCP finish");
    require(field(finish(CV_StdTcpRead, {server, cv_int(9), cv_int(2)}), 1) == std::string(1, '\0'),
            "line");
    require(field(finish(CV_StdTcpRead, {server, cv_int(9), cv_int(0)}), 1) == "\xff", "rest");
    require(field(finish(CV_StdTcpRead, {server, cv_int(9), cv_int(2)}), 0) == "end", "end");
    require(field(call(CV_StdWsReceive, {server}), 1) == "WebSocket: not a WebSocket connection",
            "message on a byte stream");
    require(field(call(CV_StdTcpWrite, {server, cv_bytes(&ctx, 3, bytes)}), 1) ==
                "TCP: connection closed", "failed connection is released");

    // Collection keeps reachable handles and closes the others.
    ctx.inNative = false;
    host.regs[0].obj = listener.obj;
    ctx.collect();
    const auto address = cv_string(&ctx, "127.0.0.1");
    host.regs[1].obj = address.obj;
    require(field(call(CV_StdTcpAccept, {listener}), 0) == "pending", "reachable listener");
    host.regs[0].obj = nullptr;
    ctx.collect();
    ctx.inNative = true;
    const CvValue plain[]{address, cv_int(port), str(""), str("")};
    require(field(cv_builtin(&ctx, CV_StdTcpListen, plain), 0) == "ok", "abandoned listener");
}
// Job starts itself on a worker. Box carries a message through a channel.
Program threaded(std::vector<Ins> body) {
    auto p = sample();
    p.strings = {"handle"};
    p.classes.push_back({"Job", -1, {{"[Int]", "outcome"}, {"Int", "input"}}, {1}, false, {}});
    p.classes.push_back({"Box", -1, {{"[Int]", "items"}}, {}, false, {}});
    p.classes.push_back({"Tag", -1, {{"String", "text"}}, {}, false, {}});
    p.functions[0].regs = {{"Int", "result"}, {"[Int]", "list"}, {"Int", "input"},
                           {"Job", "job"},    {"[String]", "reply"}, {"Bool", "wait"},
                           {"Box", "box"},    {"Tag", "tag"}, {"String", "text"}};
    p.functions[0].code = {{Op::Array, {}, 1, -1, -1, 0, {}},
                           {Op::Int, {}, 0, -1, -1, 0, {}},
                           {Op::Int, {}, 2, -1, -1, 41, {}},
                           {Op::New, {}, 3, -1, -1, 0, {1, 2}},
                           {Op::Bool, {}, 5, -1, -1, 1, {}}};
    auto& code = p.functions[0].code;
    code.insert(code.end(), body.begin(), body.end());
    p.functions.push_back({"Job.run",
                           "Void",
                           1,
                           {{"Job", "this"}, {"Int", "value"}, {"Int", "one"}, {"[Int]", "outcome"}},
                           {{Op::Get, {}, 1, 0, -1, 1, {}},
                            {Op::Int, {}, 2, -1, -1, 1, {}},
                            {Op::AddI, {}, 1, 1, 2, 0, {}},
                            {Op::Set, {}, 0, 1, -1, 1, {}},
                            {Op::Get, {}, 3, 0, -1, 0, {}},
                            {Op::Push, {}, 3, 1, -1, 0, {}},
                            {Op::Return, {}, -1, -1, -1, 0, {}}},
                           {}});
    return p;
}
void threads() {
    const Ins start{Op::Builtin, {}, 4, -1, -1, CV_StdThreadStart, {3}};
    const Ins join{Op::Builtin, {}, 4, -1, -1, CV_StdThreadPoll, {3, 5}};
    const Ins open{Op::Builtin, {}, -1, -1, -1, CV_StdChannelOpen, {3}};
    const Ins box{Op::New, {}, 6, -1, -1, 1, {1}};
    const Ins receive{Op::Builtin, {}, 0, -1, -1, CV_StdChannelReceive, {3, 6, 5}};
    const Ins done{Op::Return, {}, 0, -1, -1, 0, {}};

    // The caller sees the outcome, but keeps its own input.
    auto p = threaded({start, join,
                       {Op::Get, {}, 1, 3, -1, 0, {}},
                       {Op::Int, {}, 0, -1, -1, 0, {}},
                       {Op::Load, {}, 0, 1, 0, 0, {}},
                       {Op::Get, {}, 2, 3, -1, 1, {}},
                       {Op::AddI, {}, 0, 0, 2, 0, {}},
                       done});
    std::istringstream encoded(encode(p));
    require(VM(load(encoded)).run() == 83, "worker outcome");
    Options opts;
    opts.limit = 100;
    require(VM(p, opts).run() == 83, "worker outcome with a limit");
    auto old = p;
    old.inputVersion = 7;
    reject([&] { verify(old); }, "requires RBC 8");
    // A handle abandoned by the program is joined with its context.
    require(VM(threaded({start, {Op::Move, {}, 0, 2, -1, 0, {}}, done})).run() == 41,
            "abandoned worker");
    reject([&] { VM(threaded({start, start, done})).run(); }, "already started");
    reject([&] { VM(threaded({join, done})).run(); }, "unknown worker");
    reject([&] { VM(threaded({open, box, receive, done})).run(); }, "waiting forever");

    auto noMethod = threaded({box, {Op::Builtin, {}, 4, -1, -1, CV_StdThreadStart, {6}}, done});
    reject([&] { verify(noMethod); }, "invalid worker class");
    auto noObject = threaded({{Op::Builtin, {}, 4, -1, -1, CV_StdThreadStart, {1}}, done});
    reject([&] { verify(noObject); }, "invalid worker class");
    auto badResult = p;
    badResult.functions[1].result = "Int";
    badResult.functions[1].code.back().a = 1;
    reject([&] { verify(badResult); }, "invalid worker method");

    // Bytecode cannot use a channel to change the type of a field.
    reject(
        [&] {
            VM(threaded({open,
                         {Op::String, {}, 8, -1, -1, 0, {}},
                         {Op::New, {}, 7, -1, -1, 2, {8}},
                         {Op::Builtin, {}, 5, -1, -1, CV_StdChannelSend, {3, 7}},
                         box, receive, done}))
                .run();
        },
        "unexpected message type");
    auto native = threaded({start, join, done});
    native.externals.push_back({"clock", "Void", 0, {}, {}, {}});
    auto& run = native.functions[1].code;
    run.insert(run.begin(), {Op::External, {}, -1, -1, -1, 0, {}});
    native.functions[0].regs.push_back({"Int", "index"});
    native.functions[0].code = threaded({start, join,
                                         {Op::Int, {}, 9, -1, -1, 1, {}},
                                         {Op::Load, {}, 8, 4, 9, 0, {}},
                                         {Op::Builtin, {}, 5, -1, -1, CV_StdUtf8Valid, {8}},
                                         {Op::Bool, {}, 5, -1, -1, 0, {}},
                                         {Op::Builtin, {}, -1, -1, -1, CV_Assert, {5, 8}},
                                         {Op::Int, {}, 0, -1, -1, 0, {}},
                                         done})
                                   .functions[0]
                                   .code;
    reject([&] { VM(native).run(); }, "native functions need the main thread: clock");
}
} // namespace
void library() {
    CvContext ctx;
    CvModule module{};
    ctx.module = module;
    auto call = [&](CvBuiltin op, std::vector<CvValue> args) {
        return cv_builtin(&ctx, op, args.data());
    };
    auto text = [&](const char* value) { return cv_string(&ctx, value); };
    auto show = [&](CvValue value) { return display(ctx, value); };
    auto raw = [&](std::string_view value) {
        return cv_bytes(&ctx, value.size(), reinterpret_cast<const uint8_t*>(value.data()));
    };
    auto hex = [&](CvValue value) { return show(call(CV_StdHexEncode, {value})); };

    require(call(CV_StdHash, {cv_float(0.0)}).i == call(CV_StdHash, {cv_float(-0.0)}).i &&
                call(CV_StdHash, {cv_float32(0.0f)}).i == call(CV_StdHash, {cv_float32(-0.0f)}).i,
            "equal zeros hash differently");
    require(call(CV_StdHash, {text("a")}).i == call(CV_StdHash, {text("a")}).i &&
                call(CV_StdHash, {text("a")}).i != call(CV_StdHash, {text("b")}).i,
            "text hash");
    require(call(CV_StdHash, {raw("a")}).i == call(CV_StdHash, {raw("b")}).i, "mutable hash");
    require(call(CV_StdTextFind, {text("h\u00e9llo"), text("l"), cv_int(0)}).i == 2 &&
                call(CV_StdTextFind, {text("h\u00e9llo"), text("l"), cv_int(3)}).i == 3 &&
                call(CV_StdTextFind, {text("abc"), text(""), cv_int(3)}).i == 3 &&
                call(CV_StdTextFind, {text("abc"), text(""), cv_int(4)}).i == -1 &&
                call(CV_StdTextFindLast, {text("\u00e9\u00e9"), text("\u00e9")}).i == 1,
            "text search");
    require(cv_length(call(CV_StdTextSplit, {text(",a,"), text(",")})).i == 3 &&
                cv_length(call(CV_StdTextSplit, {text(""), text("")})).i == 0 &&
                cv_length(call(CV_StdTextSplit, {text("h\u00e9"), text("")})).i == 2,
            "text split");
    require(show(call(CV_StdTextReplace, {text("aaa"), text("aa"), text("b")})) == "ba" &&
                show(call(CV_StdTextTrim, {text(" \t "), cv_int(3)})).empty() &&
                show(call(CV_StdTextTrim, {text(" a "), cv_int(1)})) == "a " &&
                show(call(CV_StdTextTrim, {text(" a "), cv_int(2)})) == " a",
            "text edit");
    reject([&] { call(CV_StdTextRepeat, {text("ab"), cv_int(INT64_MAX)}); }, "too large");
    auto scalars = text("a\u00e9\u20ac\U0001f600");
    auto restored = call(CV_StdTextFromPoints, {call(CV_StdTextPoints, {scalars})});
    require(show(cv_get(restored, 0)) == show(scalars), "scalar round trip");
    for (int64_t invalid : {int64_t(0), int64_t(0xd800), int64_t(0x110000)}) {
        CvValue item = cv_int(invalid);
        require(!cv_length(call(CV_StdTextFromPoints, {cv_array(&ctx, 1, &item)})).i,
                "invalid scalar accepted");
    }
    require(show(call(CV_StdTextFixed, {cv_float(2.0 / 3), cv_int(2)})) == "0.67", "fixed");
    require(hex(call(CV_StdSha256, {raw("abc")})) ==
                "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256 vector");
    require(hex(call(CV_StdHmacSha256, {raw("Jefe"), raw("what do ya want for nothing?")})) ==
                "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
            "HMAC vector");
    require(hex(call(CV_StdHmacSha256, {raw(""), raw("")})) ==
                "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad",
            "empty HMAC");
    const std::pair<const char*, const char*> vectors[] = {
        {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"}, {"foob", "Zm9vYg=="}};
    for (auto [plain, encoded] : vectors) {
        require(show(call(CV_StdBase64Encode, {raw(plain), cv_bool(0)})) == encoded, "Base64");
        auto back = call(CV_StdBase64Decode, {text(encoded), cv_bool(0)});
        require(hex(cv_get(back, 0)) == hex(raw(plain)), "Base64 round trip");
    }
    for (auto bad : {"Zg", "Zh==", "Z", "Zg=a", "Z===", "Zg==Zg=="})
        require(!cv_length(call(CV_StdBase64Decode, {text(bad), cv_bool(0)})).i, "bad Base64");
    require(hex(cv_get(call(CV_StdBase64Decode, {text("-_8"), cv_bool(1)}), 0)) == "fbff",
            "URL Base64");
    for (auto bad : {"0", "0g", "-1", "+1"})
        require(!cv_length(call(CV_StdHexDecode, {text(bad)})).i, "bad hex");
    auto random = call(CV_StdRandomBytes, {cv_int(3000)});
    require(cv_bytes_size(random) == 3000 &&
                hex(random) != hex(call(CV_StdRandomBytes, {cv_int(3000)})),
            "random bytes");
    reject([&] { call(CV_StdRandomBytes, {cv_int(-1)}); }, "random byte count");
    require(call(CV_StdTimerPoll, {cv_int(0)}).i && !call(CV_StdTimerPoll, {cv_int(INT64_MAX)}).i &&
                ctx.waitingForIO,
            "timer");

    auto p = sample();
    p.functions[0].code[0] = {Op::Builtin, {}, 0, -1, -1, CV_StdHash, {0}};
    p.functions[0].code.insert(p.functions[0].code.begin(), {Op::Int, {}, 0, -1, -1, 1, {}});
    auto encoded = encode(p);
    std::istringstream current(encoded);
    load(current);
    std::istringstream old(versioned(encoded, 8));
    reject([&] { load(old); }, "requires RBC 9");
}
int main(int argc, char** argv) {
    try {
        if (argc != 2) return 2;
        std::string name = argv[1];
        if (name == "codec")
            codec();
        else if (name == "names")
            names();
        else if (name == "bitwise")
            bitwise();
        else if (name == "versions")
            rbcVersions();
        else if (name == "float32")
            singlePrecision();
        else if (name == "host")
            hostBindings();
        else if (name == "platform")
            platform();
        else if (name == "reload")
            nestedReload();
        else if (name == "reload_retry")
            retriedReload();
        else if (name == "reload_suspended")
            suspendedReload();
        else if (name == "reload_rejected")
            rejectedReload();
        else if (name == "pairs")
            pairs();
        else if (name == "native_frame")
            nativeFrame();
        else if (name == "copy")
            recordCopy();
        else if (name == "heap")
            heap();
        else if (name == "buffers")
            buffers();
        else if (name == "frames")
            frames();
        else if (name == "gcprofile")
            gcProfile();
        else if (name == "network")
            networking();
        else if (name == "streams")
            streaming();
        else if (name == "listener")
            listenerLifetime();
        else if (name == "handles")
            handleAllocation();
        else if (name == "threads")
            threads();
        else if (name == "stdlib")
            stdlib();
        else if (name == "library")
            library();
        else
            return 2;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
