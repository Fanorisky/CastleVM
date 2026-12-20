#include "rook/program.hpp"
#include <algorithm>

namespace rook {
Diagnostic::Diagnostic(std::string path, Loc loc, std::string msg)
    : std::runtime_error(path + ":" + std::to_string(loc.line) + ":" + std::to_string(loc.column) +
                         ": error: " + msg),
      path(std::move(path)), message(std::move(msg)), loc(loc) {}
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
