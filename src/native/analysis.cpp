#include "flow.hpp"
#include "rook/castle.h"
#include <algorithm>
#include <numeric>
#include <unordered_map>

namespace rook::native {
namespace {
// A virtual call is direct only if every possible receiver resolves the
// slot to the same function. Include overrides inherited by grandchildren.
struct Dispatch {
    std::vector<std::vector<int>> methods;
    std::unordered_map<int, int> contracts;

    explicit Dispatch(const Program& p) {
        for (auto& cls : p.classes)
            methods.push_back(cls.methods);
        for (auto& cls : p.classes) {
            for (int b = cls.base; b >= 0; b = p.classes[b].base)
                for (size_t i = 0; i < methods[b].size(); ++i)
                    if (methods[b][i] != cls.methods[i]) methods[b][i] = -1;
            const auto table = p.dispatchTable(cls);
            for (size_t i = 0; i + 1 < table.size(); i += 2) {
                auto [it, inserted] = contracts.emplace(table[i], table[i + 1]);
                if (!inserted && it->second != table[i + 1]) it->second = -1;
            }
        }
    }
    int resolve(const Program& p, const Function& f, const Ins& i) const {
        if (i.op == Op::Call) return int(i.imm);
        if (i.op == Op::Virtual) return methods[p.classId(f.regs[i.args[0]].type)][i.imm];
        if (i.op == Op::Dispatch) {
            auto it = contracts.find(int(i.imm));
            if (it != contracts.end()) return it->second;
        }
        return -1;
    }
};

// Registers joined by a move or a common typed call must agree on their
// representation. A single escape (capture, identity test, external call,
// reference field, etc.) forces the entire connected set back onto the heap.
struct Groups {
    std::vector<int> parent;
    explicit Groups(size_t size) : parent(size) { std::iota(parent.begin(), parent.end(), 0); }
    int find(int r) {
        if (r < 0 || parent[r] == r) return r;
        return parent[r] = find(parent[r]);
    }
    void reject(int r) {
        if (int root = find(r); root >= 0) parent[root] = -1;
    }
    void join(int a, int b) {
        int x = find(a), y = find(b);
        if (x < 0)
            reject(y);
        else
            parent[x] = y;
    }
};

bool simpleBuiltin(int id) {
    switch (id) {
    case CV_ToFloat:
    case CV_ToFloat32:
    case CV_Min:
    case CV_Max:
    case CV_Abs:
    case CV_Sqrt:
    case CV_Sin:
    case CV_Cos:
    case CV_Floor:
    case CV_Ceil:
        return true;
    default:
        return false;
    }
}

struct Analysis {
    const Program& p;
    const Plan& plan;
    std::unordered_map<std::string, int> records;

    Analysis(const Program& p, const Plan& plan) : p(p), plan(plan) {
        for (int id : plan.layouts)
            records.emplace(p.classes[id].name, id);
    }

    // A kernel is a small, non-recursive function with no runtime calls,
    // possible traps or escaping references. Its callers can use the native
    // calling convention and leave inlining to the C compiler.
    bool analyze(const Function& f, FunctionPlan& info, bool kernel, size_t budget = 0) const {
        const Uses uses(f);
        Groups groups(f.regs.size());
        info.layout.assign(f.regs.size(), -1);
        if (!kernel) planArrays(f, uses, info, p, records, budget);
        size_t slots = 0;
        for (size_t j = 0; j < f.regs.size(); ++j) {
            auto& t = f.regs[j].type;
            if (scalar(t) || info.array(j)) continue;
            auto it = records.find(t);
            if (it == records.end() || (!kernel && int(j) < f.params)) {
                if (kernel) return false;
                groups.reject(j);
            } else {
                info.layout[j] = it->second;
                slots += p.classes[it->second].fields.size();
            }
        }
        if (slots > 512) {
            info.layout.clear();
            info.arrays.clear();
            return false;
        }
        for (size_t pc = 0; pc < f.code.size(); ++pc) {
            const auto& i = f.code[pc];
            if (kernel && writes(i.op) && i.a >= 0 && i.a < f.params && info.layout[i.a] >= 0)
                return false;
            bool safe = true;
            switch (i.op) {
            case Op::Array:
                safe = info.array(i.a);
                if (safe && info.arrays[i.a].recordId >= 0)
                    for (int r : i.args)
                        groups.join(i.a, r);
                break;
            case Op::Length:
                safe = info.array(i.b);
                break;
            case Op::Load:
                safe = info.array(i.b);
                if (safe && info.arrays[i.b].recordId >= 0) groups.join(i.b, i.a);
                break;
            case Op::Push:
            case Op::Store:
                safe = info.array(i.a);
                if (safe && info.arrays[i.a].recordId >= 0)
                    groups.join(i.a, i.op == Op::Push ? i.b : i.c);
                break;
            case Op::New:
                safe = info.layout[i.a] >= 0;
                break;
            case Op::Get:
                safe = scalar(f.regs[i.a].type);
                break;
            case Op::Set:
                safe = scalar(f.regs[i.b].type);
                break;
            case Op::Equal:
                safe = scalar(f.regs[i.b].type) && scalar(f.regs[i.c].type);
                break;
            case Op::Move:
                if (scalar(f.regs[i.a].type)) break;
                if (arrayType(f.regs[i.a].type)) {
                    safe = info.array(i.a) && info.array(i.b);
                    if (safe) groups.join(i.a, i.b);
                    break;
                }
                // A single immediately consumed fresh result can change
                // ownership. A general reference alias must retain identity.
                safe = f.regs[i.a].type == f.regs[i.b].type && uses.transfer(i.b, pc) &&
                       i.a >= f.params;
                if (safe) groups.join(i.a, i.b);
                break;
            case Op::Return:
                if (i.a >= 0 && !scalar(f.regs[i.a].type))
                    safe = kernel && i.a >= f.params && f.result == f.regs[i.a].type;
                break;
            case Op::Call:
            case Op::Dispatch:
            case Op::Virtual: {
                int id = info.targets[pc];
                safe = id >= 0 && plan.functions[id].kernel;
                if (!safe) break;
                const auto& callee = p.functions[id];
                int first = -1;
                if (i.a >= 0 && !scalar(callee.result)) first = i.a;
                for (size_t j = 0; j < i.args.size(); ++j) {
                    int r = i.args[j];
                    if (scalar(f.regs[r].type)) continue;
                    if (callee.regs[j].type != f.regs[r].type) safe = false;
                    if (first >= 0) groups.join(first, r);
                    first = r;
                }
                break;
            }
            case Op::ModI:
            case Op::DivI:
            case Op::DivF:
            case Op::DivF32:
                if (kernel) {
                    int d = uses.def[i.c];
                    if (d < 0) return false;
                    const auto& denom = f.code[d];
                    if (denom.op == Op::Float)
                        safe = (uint64_t(denom.imm) << 1) != 0;
                    else if (denom.op == Op::Float32)
                        safe = (uint32_t(denom.imm) << 1) != 0;
                    else
                        safe = denom.op == Op::Int && denom.imm != 0;
                }
                break;
            case Op::ShlI:
            case Op::ShrI:
                if (kernel) {
                    int d = uses.def[i.c];
                    safe = d >= 0 && f.code[d].op == Op::Int && uint64_t(f.code[d].imm) <= 63;
                }
                break;
            case Op::Builtin:
                safe = simpleBuiltin(i.imm);
                break;
            case Op::Int:
            case Op::Float:
            case Op::Float32:
            case Op::Bool:
            case Op::Widen:
            case Op::WidenF32:
            case Op::NegI:
            case Op::NegF:
            case Op::NegF32:
            case Op::AddI:
            case Op::SubI:
            case Op::MulI:
            case Op::AndI:
            case Op::OrI:
            case Op::XorI:
            case Op::AddF:
            case Op::SubF:
            case Op::MulF:
            case Op::AddF32:
            case Op::SubF32:
            case Op::MulF32:
            case Op::LessI:
            case Op::LeI:
            case Op::LessF:
            case Op::LeF:
            case Op::LessF32:
            case Op::LeF32:
            case Op::Not:
            case Op::Jump:
            case Op::Unless:
                break;
            default:
                safe = false;
                break;
            }
            if (safe) continue;
            if (kernel) return false;
            auto reject = [&](int j) {
                if (size_t(j) < f.regs.size() && !scalar(f.regs[j].type)) groups.reject(j);
            };
            reject(i.a);
            reject(i.b);
            reject(i.c);
            for (int j : i.args)
                reject(j);
        }
        for (size_t j = 0; j < f.regs.size(); ++j)
            if (groups.find(j) < 0) {
                info.layout[j] = -1;
                if (info.array(j)) info.arrays[j].root = -1;
            }
        proveRanges(f, uses, info);
        return true;
    }
};
} // namespace

bool scalar(const std::string& type) {
    return type == "Int" || type == "Float" || type == "Float32" || type == "Bool";
}

// An innermost loop with an exit runs unchecked, so that it can still be vectorized.
bool Plan::stopPoint(const Function& f, size_t pc) const {
    const auto back = [&](size_t at) {
        return f.code[at].op == Op::Jump && size_t(f.code[at].imm) <= at;
    };
    if (!threaded || !back(pc)) return false;
    bool exits = false;
    for (size_t at = size_t(f.code[pc].imm); at < pc; ++at) {
        const auto& ins = f.code[at];
        if (back(at) || ins.op == Op::Call || ins.op == Op::Virtual || ins.op == Op::Dispatch)
            return true;
        if (ins.op == Op::Return ||
            ((ins.op == Op::Jump || ins.op == Op::Unless) && size_t(ins.imm) > pc))
            exits = true;
    }
    return !exits;
}

Plan::Plan(const Program& p, bool isolate)
    : functions(p.functions.size()), managed(p.functions.size()) {
    Dispatch dispatch(p);
    std::vector<bool> base(p.classes.size());
    for (auto& cls : p.classes)
        if (cls.base >= 0) base[cls.base] = true;
    for (size_t i = 0; i < p.classes.size(); ++i) {
        const auto& c = p.classes[i];
        if (!c.abstract && c.base < 0 && !base[i] && !c.fields.empty() && c.fields.size() <= 16 &&
            std::ranges::all_of(c.fields, [](const Slot& f) { return scalar(f.type); }))
            layouts.push_back(i);
    }
    Analysis analysis(p, *this);
    bool callsEntry = false;
    for (size_t id = 0; id < functions.size(); ++id) {
        auto& info = functions[id];
        auto& f = p.functions[id];
        for (auto& i : f.code) {
            if (i.op == Op::Builtin && i.imm == CV_StdThreadStart) threaded = true;
            if (i.op == Op::Call && i.imm == p.entry) callsEntry = true;
            info.targets.push_back(isolate && i.op != Op::Call ? -1 : dispatch.resolve(p, f, i));
        }
    }
    // Bounded bottom-up discovery. Cycles and deep chains stay on the normal
    // calling convention, with stack and trace bookkeeping intact.
    auto headroom = [&](size_t id) {
        auto& info = functions[id];
        size_t nested = 0;
        for (int target : info.targets) {
            if (target < 0 || !functions[target].kernel) continue;
            info.frames = std::max(info.frames, 1 + functions[target].frames);
            nested = std::max(nested, functions[target].slots);
        }
        info.slots = p.functions[id].regs.size() + nested;
    };
    for (int pass = 0; pass < 8 && !isolate; ++pass) {
        std::vector<int> ready;
        for (size_t id = 0; id < functions.size(); ++id) {
            auto& info = functions[id];
            auto& f = p.functions[id];
            if (info.kernel || f.code.empty() || f.params > 16 || f.regs.size() > 128 ||
                f.code.size() > 128 ||
                (f.result != "Void" && !scalar(f.result) && !analysis.records.contains(f.result)))
                continue;
            if (analysis.analyze(f, info, true)) ready.push_back(id);
        }
        if (ready.empty()) break;
        for (int id : ready) {
            auto& info = functions[id];
            auto& f = p.functions[id];
            info.kernel = true;
            info.copy = p.recordCopy(f) >= 0;
            headroom(id);
            kernels.push_back(id);
        }
    }
    for (size_t id = 0; id < functions.size(); ++id) {
        auto& f = p.functions[id];
        auto& info = functions[id];
        if (f.regs.size() <= 512 && !f.code.empty() && !info.kernel) {
            analysis.analyze(f, info, false, int(id) == p.entry && !callsEntry ? 128 * 1024 : 4096);
            headroom(id);
        }
        bool records = f.result != "Void" && !scalar(f.result);
        for (int j = 0; j < f.params; ++j)
            if (!scalar(f.regs[j].type)) records = true;
        if (!info.kernel || !records) continue;
        managed[id].targets = info.targets;
        analysis.analyze(f, managed[id], false, 4096);
    }
}
} // namespace rook::native
