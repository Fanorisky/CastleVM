#include "rook/program.hpp"
#include <algorithm>

namespace rook {
const char* opname(Op op) {
    static const char* names[] = {
#define ROOK_NAME(op) #op,
        ROOK_OPS(ROOK_NAME)
#undef ROOK_NAME
    };
    return op < Op::Count && int(op) >= 0 ? names[int(op)] : "invalid";
}
const std::vector<Builtin>& builtins() {
    static const std::vector<Builtin> list = {
#define ROOK_BUILTIN(id, name, ret, ...) {name, ret, {__VA_ARGS__}},
#include "rook/builtins.inc"
#undef ROOK_BUILTIN
    };
    return list;
}
int Program::classId(const std::string& name) const {
    for (size_t i = 0; i < classes.size(); ++i)
        if (classes[i].name == name) return int(i);
    return -1;
}
std::vector<int> Program::reservedFields() const {
    std::vector<int> count;
    for (auto& cls : classes)
        count.push_back(int(std::max<size_t>(cls.fields.size(), 1)));
    for (auto& f : functions)
        for (auto& ins : f.code)
            if (ins.op == Op::Extend)
                for (int c = classes[ins.imm].base, depth = 0;
                     c >= 0 && size_t(depth) < classes.size(); c = classes[c].base, ++depth)
                    count[c] = std::max(count[c], int(classes[ins.imm].fields.size()));
    return count;
}
int Program::recordCopy(const Function& f) const {
    if (f.params != 1 || f.regs.empty() || f.code.size() < 3 || f.code.size() > 18 ||
        f.regs[0].type != f.result)
        return -1;
    size_t n = f.code.size() - 2;
    const auto& make = f.code[n];
    if (make.op != Op::New || size_t(make.imm) >= classes.size() || make.args.size() != n ||
        f.code.back().op != Op::Return || f.code.back().a != make.a ||
        classes[make.imm].name != f.result)
        return -1;
    for (size_t j = 0; j < n; ++j) {
        const auto& load = f.code[j];
        if (load.op != Op::Get || load.b != 0 || load.a == 0 || load.imm != int64_t(j) ||
            load.a != make.args[j])
            return -1;
        for (size_t k = 0; k < j; ++k)
            if (make.args[k] == load.a) return -1;
    }
    return int(make.imm);
}
std::vector<int> Program::dispatchTable(const Class& cls) const {
    // Map interface method IDs to concrete functions, including overrides.
    std::vector<int> table;
    for (auto& contract : cls.contracts) {
        const auto& abstract = classes[contract.id];
        for (size_t j = 0; j < contract.slots.size(); ++j) {
            table.push_back(abstract.methods[j]);
            table.push_back(cls.methods[contract.slots[j]]);
        }
    }
    table.push_back(-1);
    return table;
}
bool Program::assignable(const std::string& from, const std::string& to) const {
    if (from == to) return true;
    int i = classId(from);
    for (size_t depth = 0; i >= 0 && depth < classes.size(); ++depth) {
        const auto& c = classes.at(i);
        if (c.name == to) return true;
        for (auto& contract : c.contracts)
            if (classes.at(contract.id).name == to) return true;
        i = c.base;
    }
    return false;
}
} // namespace rook
