#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <iosfwd>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace rook {
namespace fs = std::filesystem;
struct Loc {
    int file = 0, line = 1, column = 1;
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

inline constexpr int bytecodeVersion = 9;
// Opcodes are append-only. Their order is part of the RBC wire format.
// clang-format off
#define ROOK_OPS(X) \
    X(Int) X(Float) X(Bool) X(String) X(Move) X(Widen) \
    X(AddI) X(SubI) X(MulI) X(DivI) X(ModI) X(NegI) \
    X(AddF) X(SubF) X(MulF) X(DivF) X(NegF) X(Concat) \
    X(Equal) X(LessI) X(LeI) X(LessF) X(LeF) X(Not) \
    X(Jump) X(Unless) X(Call) X(Virtual) X(Builtin) X(External) X(Return) \
    X(New) X(Get) X(Set) X(Array) X(Load) X(Store) X(Length) X(Push) X(Pop) X(Remove) X(Clear) X(Dispatch) X(Extend) \
    X(Float32) X(WidenF32) X(AddF32) X(SubF32) X(MulF32) X(DivF32) X(NegF32) X(LessF32) X(LeF32) \
    X(AndI) X(OrI) X(XorI) X(ShlI) X(ShrI)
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
    // Fields to allocate per class, so that Extend can turn an object into a derived one.
    std::vector<int> reservedFields() const;
    int classId(const std::string& name) const;
    // Return the constructed class of a verified field-for-field copy, or -1.
    int recordCopy(const Function&) const;
    bool assignable(const std::string& from, const std::string& to) const;
};
struct Builtin {
    std::string name, result;
    std::vector<std::string> params;
    bool internal() const { return name.starts_with("__rook_"); }
};
const std::vector<Builtin>& builtins();
inline bool arrayType(const std::string& t) {
    return t.size() >= 3 && t.front() == '[' && t.back() == ']';
}
inline std::string element(const std::string& t) {
    return t.substr(1, t.size() - 2);
}

// Compilers may qualify a declaration with its module as "$file<module>::name".
// Remove these qualifiers from a name, a type or a message shown to a person.
std::string displayName(std::string_view text);

void verify(const Program& p);
void save(const Program& p, std::ostream& out);
Program load(std::istream& in);
void disassemble(const Program& p, std::ostream& out);
} // namespace rook
