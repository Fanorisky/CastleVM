#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace rook {
namespace fs = std::filesystem;
struct Loc {
    int file = 0, line = 1, column = 1;
};
struct Diagnostic : std::runtime_error {
    std::string path, message;
    Loc loc;
    Diagnostic(std::string path, Loc loc, std::string msg);
};

struct Slot {
    std::string type, name;
};
struct Contract {
    int id;
    std::vector<int> slots;
    bool operator==(const Contract&) const = default;
};
struct Class {
    std::string name;
    int base = -1;
    std::vector<Slot> fields;
    std::vector<int> methods;
    bool abstract = false;
    std::vector<Contract> contracts{};
};

inline constexpr int bytecodeVersion = 3;
// Opcodes are append-only. Their order is part of the RBC wire format.
// clang-format off
#define ROOK_OPS(X) \
    X(Int) X(Float) X(Bool) X(String) X(Move) X(Widen) \
    X(AddI) X(SubI) X(MulI) X(DivI) X(ModI) X(NegI) \
    X(AddF) X(SubF) X(MulF) X(DivF) X(NegF) X(Concat) \
    X(Equal) X(LessI) X(LeI) X(LessF) X(LeF) X(Not) \
    X(Jump) X(Unless) X(Call) X(Virtual) X(Builtin) X(External) X(Return) \
    X(New) X(Get) X(Set) X(Array) X(Load) X(Store) X(Length) X(Push) X(Pop) X(Remove) X(Clear) X(Dispatch) X(Extend)
enum class Op {
#define ROOK_ENUM(op) op,
    ROOK_OPS(ROOK_ENUM)
#undef ROOK_ENUM
    Count
};
// clang-format on
const char* opname(Op op);

// a = destination (or receiver for stores), b/c = operands, imm = literal or table index.
struct Ins {
    Op op;
    Loc loc;
    int a = -1, b = -1, c = -1;
    int64_t imm = 0;
    std::vector<int> args;
};
struct Function {
    std::string name, result;
    int params = 0;
    std::vector<Slot> regs;
    std::vector<Ins> code;
    Loc loc;
};
struct Program {
    int entry = -1;
    std::vector<std::string> files, strings;
    // Lowering can discover new specializations while a function is being emitted.
    // The index tables must preserve references across append operations.
    std::deque<Class> classes;
    std::deque<Function> functions, externals;
    // Disassembly reports the version read. Serialization always writes the current format.
    int inputVersion = bytecodeVersion;
    std::vector<int> dispatchTable(const Class&) const;
    int classId(const std::string& name) const;
    bool assignable(const std::string& from, const std::string& to) const;
};
struct Builtin {
    std::string name, result;
    std::vector<std::string> params;
};
const std::vector<Builtin>& builtins();
inline bool arrayType(const std::string& t) {
    return t.size() >= 3 && t.front() == '[' && t.back() == ']';
}
inline std::string element(const std::string& t) {
    return t.substr(1, t.size() - 2);
}

void verify(const Program& p);
void save(const Program& p, std::ostream& out);
Program load(std::istream& in);
void disassemble(const Program& p, std::ostream& out);
void emitC(const Program& p, std::ostream& out);

struct SourceSymbol {
    enum class Kind { Class, Struct, Interface, Enum, Variant, Field, Constant, Function, Method };
    Kind kind;
    std::string name, prefix, signature;
    Loc loc;
};
struct TestCase {
    std::string name;
    Loc loc;
    int function;
};
struct CompileOptions {
    std::vector<fs::path> roots;
    std::map<std::string, fs::path> packages;
    std::function<std::optional<std::string>(const fs::path&)> overlay;
    bool requireMain = true;
    // Optional declaration index in source spelling, before specialization.
    std::function<void(const SourceSymbol&)> symbol;
    std::function<void(const TestCase&)> test;
};
Program compile(const fs::path& input, const CompileOptions& opts = {});
} // namespace rook
