#include "allocate.hpp"
#include <algorithm>
#include <climits>
#include <map>
#include <memory>
#include <queue>

#ifdef CASTLE_JIT
// Linear scan on SSA form with interval splitting, after Wimmer and Franz.
// An instruction i reads at 4i, overwrites registers at 4i+1 and has its result at 4i+2.
namespace rook::jit {
namespace {
struct Span {
    int from, to;
};
struct Use {
    int at;
    bool reg;
    int hint;
};
struct Interval {
    int value;
    std::vector<Span> spans; // In order.
    std::vector<Use> uses;   // In order.
    int reg = -1;
    int hint = -1;
    int start() const { return spans.front().from; }
    int end() const { return spans.back().to; }
    bool covers(int at) const {
        for (auto& s : spans)
            if (at < s.to) return at >= s.from;
        return false;
    }
    int nextUse(int from) const {
        for (auto& u : uses)
            if (u.reg && u.at >= from) return u.at;
        return INT_MAX;
    }
    int meets(const Interval& other) const {
        size_t i = 0, j = 0;
        while (i < spans.size() && j < other.spans.size()) {
            const int from = std::max(spans[i].from, other.spans[j].from);
            if (from < spans[i].to && from < other.spans[j].to) return from;
            if (spans[i].to <= other.spans[j].to)
                ++i;
            else
                ++j;
        }
        return INT_MAX;
    }
};
struct Allocator {
    Graph& g;
    const Target& target;
    Allocation out{};
    std::vector<int> code{};                   // Node by index, -1 for the start of a block.
    std::vector<std::pair<int, int>> bounds{}; // First and last index of each block.
    std::vector<int> depthAt{};
    std::vector<Needs> needs{};
    std::vector<std::vector<uint64_t>> live{};
    std::vector<std::vector<std::unique_ptr<Interval>>> parts{}; // Of each value, in order.
    std::vector<std::pair<int, Mask>> clobbers{};
    Mask wiped = 0;                          // By any instruction.
    std::vector<std::vector<int>> related{}; // Values that would like to share a register.

    // Edges between a branch and a join get a block for their moves.
    void splitEdges() {
        std::vector<int> order;
        for (int b : std::vector<int>(g.order)) {
            order.push_back(b);
            if (g.blocks[b].succs.size() < 2) continue;
            for (size_t i = 0; i < 2; ++i) {
                const int to = g.blocks[b].succs[i];
                if (g.blocks[to].preds.size() < 2) continue;
                const int mid = int(g.blocks.size());
                g.blocks.emplace_back();
                auto& block = g.blocks.back();
                block.preds = {b};
                block.succs = {to};
                const int depth = std::min(g.blocks[b].depth, g.blocks[to].depth);
                block.depth = depth;
                Node n;
                n.code = Code::Jump;
                n.block = mid;
                block.nodes = {g.add(std::move(n))};
                g.blocks[b].succs[i] = mid;
                auto& preds = g.blocks[to].preds;
                *std::ranges::find(preds, b) = mid;
                order.push_back(mid);
            }
        }
        g.order = std::move(order);
    }
    void fuse() {
        out.fused.assign(g.nodes.size(), false);
        std::vector<int> other(g.nodes.size());
        for (int b : g.order) {
            for (int v : g.blocks[b].phis)
                for (int arg : g[v].args)
                    ++other[arg];
            for (int v : g.blocks[b].nodes) {
                const auto& n = g[v];
                Graph::operands(g[v], [&](int& x) {
                    // A test far from its branch would keep both operands alive.
                    if (n.code != Code::Branch || g[x].block != n.block) ++other[x];
                });
            }
        }
        for (size_t v = 0; v < g.nodes.size(); ++v)
            out.fused[v] = g[int(v)].code == Code::Compare && !other[v];
    }
    void number() {
        needs.resize(g.nodes.size());
        bounds.resize(g.blocks.size());
        for (int b : g.order) {
            const int first = int(code.size());
            code.push_back(-1);
            depthAt.push_back(g.blocks[b].depth);
            for (int v : g.blocks[b].nodes) {
                if (placeless(g[v]) || out.fused[v] || g[v].code == Code::Param) continue;
                auto& need = needs[v];
                target.needs(g, g[v], need);
                if (g[v].code == Code::Branch && out.fused[g[v].a]) {
                    need.uses.clear();
                    const auto& test = g[g[v].a];
                    need.uses.push_back({test.a, true, false, -1});
                    need.uses.push_back({test.b, true, false, -1});
                }
                if (need.clobbers) clobbers.push_back({int(code.size()) * 4 + 1, need.clobbers});
                wiped |= need.clobbers;
                out.used |= need.clobbers;
                code.push_back(v);
                depthAt.push_back(g.blocks[b].depth);
            }
            bounds[b] = {first, int(code.size()) - 1};
        }
    }
    bool wants(int v) const { return v >= 0 && !placeless(g[v]) && !out.fused[v]; }
    void liveness() {
        const size_t words = g.nodes.size() / 64 + 1;
        live.assign(g.blocks.size(), std::vector<uint64_t>(words));
        std::vector<std::vector<uint64_t>> gen(g.blocks.size(), std::vector<uint64_t>(words)),
            kill = gen;
        auto set = [](std::vector<uint64_t>& s, int v) {
            s[size_t(v) / 64] |= uint64_t(1) << v % 64;
        };
        auto has = [](const std::vector<uint64_t>& s, int v) {
            return s[size_t(v) / 64] >> v % 64 & 1;
        };
        for (int b : g.order) {
            for (int v : g.blocks[b].phis)
                set(kill[b], v);
            for (int v : g.blocks[b].nodes)
                if (g[v].code == Code::Param) set(kill[b], v);
            for (int i = bounds[b].first + 1; i <= bounds[b].second; ++i) {
                for (auto& use : needs[code[i]].uses)
                    if (wants(use.value) && !has(kill[b], use.value)) set(gen[b], use.value);
                set(kill[b], code[i]);
            }
        }
        std::vector<uint64_t> after(words);
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = g.order.size(); i-- > 0;) {
                const int b = g.order[i];
                leaving(b, after);
                for (size_t w = 0; w < words; ++w) {
                    const uint64_t in = gen[b][w] | (after[w] & ~kill[b][w]);
                    if (in != live[b][w]) {
                        live[b][w] = in;
                        changed = true;
                    }
                }
            }
        }
    }
    void leaving(int b, std::vector<uint64_t>& after) {
        std::ranges::fill(after, 0);
        for (int s : g.blocks[b].succs) {
            for (size_t w = 0; w < after.size(); ++w)
                after[w] |= live[s][w];
            const auto& preds = g.blocks[s].preds;
            const auto at = size_t(std::ranges::find(preds, b) - preds.begin());
            for (int phi : g.blocks[s].phis)
                if (const int arg = g[phi].args[at]; wants(arg))
                    after[size_t(arg) / 64] |= uint64_t(1) << arg % 64;
        }
    }
    void build() {
        parts.resize(g.nodes.size());
        related.resize(g.nodes.size());
        std::vector<std::vector<Span>> spans(g.nodes.size()); // From the back.
        std::vector<std::vector<Use>> uses(g.nodes.size());
        auto extend = [&](int v, int from, int to) {
            auto& list = spans[v];
            if (!list.empty() && list.back().from <= to) {
                list.back().from = std::min(list.back().from, from);
                list.back().to = std::max(list.back().to, to);
            } else {
                list.push_back({from, to});
            }
        };
        std::vector<uint64_t> after(g.nodes.size() / 64 + 1);
        for (size_t k = g.order.size(); k-- > 0;) {
            const int b = g.order[k];
            const int from = bounds[b].first * 4, to = (bounds[b].second + 1) * 4;
            leaving(b, after);
            for (size_t w = 0; w < after.size(); ++w)
                for (uint64_t rest = after[w]; rest; rest &= rest - 1)
                    extend(int(w * 64) + std::countr_zero(rest), from, to);
            for (int i = bounds[b].second; i > bounds[b].first; --i) {
                const int v = code[i];
                if (g[v].type != Type::None) {
                    if (spans[v].empty())
                        extend(v, 4 * i + 2, 4 * i + 3);
                    else
                        spans[v].back().from = 4 * i + 2;
                    uses[v].push_back({4 * i + 2, true, needs[v].hint});
                }
                for (auto& use : needs[v].uses) {
                    if (!wants(use.value)) continue;
                    extend(use.value, from, 4 * i + (use.late ? 3 : 1));
                    uses[use.value].push_back({4 * i, use.reg, use.hint});
                }
            }
            auto define = [&](int v) {
                if (spans[v].empty())
                    extend(v, from, from + 1);
                else
                    spans[v].back().from = from;
            };
            for (int v : g.blocks[b].phis)
                define(v);
            for (int v : g.blocks[b].nodes)
                if (g[v].code == Code::Param) define(v);
        }
        for (int b : g.order)
            for (int phi : g.blocks[b].phis)
                for (int arg : g[phi].args)
                    if (wants(arg)) {
                        related[phi].push_back(arg);
                        related[arg].push_back(phi);
                    }
        for (int v = 0; v < int(g.nodes.size()); ++v) {
            if (spans[v].empty()) continue;
            auto interval = std::make_unique<Interval>();
            interval->value = v;
            std::ranges::reverse(spans[v]);
            interval->spans = std::move(spans[v]);
            std::ranges::sort(uses[v], {}, &Use::at);
            interval->uses = std::move(uses[v]);
            for (auto& use : interval->uses)
                if (use.hint >= 0) interval->hint = use.hint;
            if (g[v].code != Code::Phi && g[v].code != Code::Param) {
                if (!needs[v].uses.empty() && wants(needs[v].uses[0].value) &&
                    isFloat(needs[v].uses[0].value) == isFloat(v))
                    related[v].push_back(needs[v].uses[0].value);
            }
            parts[v].push_back(std::move(interval));
        }
    }
    bool isFloat(int v) const { return g[v].type == Type::D || g[v].type == Type::S; }

    struct Later {
        bool operator()(const Interval* a, const Interval* b) const {
            return a->start() != b->start() ? a->start() > b->start() : a->value > b->value;
        }
    };
    std::priority_queue<Interval*, std::vector<Interval*>, Later> waiting{};
    std::vector<Interval*> active{}, inactive{};

    // Cut an interval in front of the instruction at a position. The rest keeps waiting.
    Interval* split(Interval* it, int at) {
        auto rest = std::make_unique<Interval>();
        rest->value = it->value;
        rest->hint = it->reg >= 0 ? it->reg : it->hint;
        for (size_t i = 0; i < it->spans.size(); ++i) {
            if (it->spans[i].to <= at) continue;
            rest->spans.assign(it->spans.begin() + ptrdiff_t(i), it->spans.end());
            it->spans.resize(i);
            if (rest->spans[0].from < at) {
                it->spans.push_back({rest->spans[0].from, at});
                rest->spans[0].from = at;
            }
            break;
        }
        const auto cut = std::ranges::find_if(it->uses, [&](auto& u) { return u.at >= at; });
        rest->uses.assign(cut, it->uses.end());
        it->uses.erase(cut, it->uses.end());
        auto* result = rest.get();
        auto& list = parts[it->value];
        const auto place = std::ranges::find_if(list, [&](auto& p) { return p.get() == it; });
        list.insert(place + 1, std::move(rest));
        return result;
    }
    // The cheapest place to move a value, between two positions.
    int cutPoint(int low, int high) const {
        const int first = (low + 3) / 4, last = high / 4;
        if (last <= first) return last * 4;
        int best = last, depth = depthAt[last];
        for (int i = last; i >= first; --i) {
            if (code[i] >= 0) continue;
            if (depthAt[i] < depth) {
                best = i;
                depth = depthAt[i];
            }
        }
        return best * 4;
    }
    const std::vector<int>& registers(int v) const {
        return isFloat(v) ? target.floats : target.ints;
    }
    void clobbered(const Interval& it, std::vector<int>& until) const {
        Mask open = 0;
        for (int r : registers(it.value))
            if (wiped & bit(r)) open |= bit(r);
        auto c = std::ranges::lower_bound(clobbers, it.start(), {}, &std::pair<int, Mask>::first);
        for (; c != clobbers.end() && c->first < it.end() && open; ++c) {
            if (!(c->second & open) || !it.covers(c->first)) continue;
            for (Mask m = c->second & open; m; m &= m - 1) {
                const int r = std::countr_zero(m);
                until[r] = std::min(until[r], c->first);
            }
            open &= ~c->second;
        }
    }
    int assigned(int v) const {
        for (size_t i = parts[v].size(); i-- > 0;)
            if (parts[v][i]->reg >= 0) return parts[v][i]->reg;
        return -1;
    }
    bool tryFree(Interval* it) {
        std::vector<int> until(64, 0);
        for (int r : registers(it->value))
            until[r] = INT_MAX;
        for (auto* other : active)
            until[other->reg] = 0;
        for (auto* other : inactive)
            if (until[other->reg] > 0)
                until[other->reg] = std::min(until[other->reg], other->meets(*it));
        clobbered(*it, until);
        int best = -1;
        for (int r : registers(it->value))
            if (best < 0 || until[r] > until[best]) {
                if (best >= 0 && until[best] >= it->end()) break;
                best = r;
            }
        auto prefer = [&](int r) {
            if (r < 0 || (r >= firstFloat) != isFloat(it->value)) return false;
            if (until[r] < std::min(it->end(), until[best])) return false;
            best = r;
            return true;
        };
        bool chosen = false;
        for (int v : related[it->value])
            if ((chosen = prefer(assigned(v)))) break;
        if (!chosen && !prefer(it->hint))
            // Follow the values that this one flows into to a fixed register.
            for (int v : related[it->value])
                if (!parts[v].empty() && prefer(parts[v][0]->hint)) break;
        if (until[best] < it->end()) {
            const int limit = until[best] / 4 * 4;
            if (limit <= it->start()) return false;
            int at = cutPoint(it->start() + 1, limit);
            if (at <= it->start()) return false;
            it->reg = best;
            waiting.push(split(it, at));
        }
        it->reg = best;
        return true;
    }
    void spillLater(Interval* it, int from) {
        // Stay in memory until a register is needed again.
        const int next = it->nextUse(from);
        if (next == INT_MAX) return;
        const int at = cutPoint(from + 1, next / 4 * 4);
        if (at > it->start()) waiting.push(split(it, at));
    }
    void takeOver(Interval* it) {
        std::vector<int> next(64, -1), blocked(64, -1);
        for (int r : registers(it->value))
            next[r] = blocked[r] = INT_MAX;
        for (auto* other : active)
            next[other->reg] = std::min(next[other->reg], other->nextUse(it->start()));
        for (auto* other : inactive)
            if (other->meets(*it) != INT_MAX)
                next[other->reg] = std::min(next[other->reg], other->nextUse(it->start()));
        clobbered(*it, blocked);
        int best = -1;
        for (int r : registers(it->value)) {
            const int limit = std::min(next[r], blocked[r]);
            if (best < 0 || limit > std::min(next[best], blocked[best])) best = r;
        }
        const int first = it->nextUse(it->start());
        if (first > std::min(next[best], blocked[best]) || first == INT_MAX) {
            it->reg = -1;
            spillLater(it, it->start());
            return;
        }
        if (blocked[best] < it->end()) {
            const int at = cutPoint(it->start() + 1, blocked[best] / 4 * 4);
            if (at <= it->start()) throw Unsupported{"no register left"};
            waiting.push(split(it, at));
        }
        it->reg = best;
        for (auto* list : {&active, &inactive})
            for (size_t i = list->size(); i-- > 0;) {
                auto* other = (*list)[i];
                if (other->reg != best || other->meets(*it) == INT_MAX) continue;
                list->erase(list->begin() + ptrdiff_t(i));
                if (list == &inactive) {
                    // It comes back on another path, which can use another register.
                    waiting.push(split(other, it->start()));
                    continue;
                }
                if (it->start() <= other->start()) {
                    other->reg = -1;
                    spillLater(other, other->start());
                    continue;
                }
                // An operand can stay until the result replaces it, because it is stored in
                // front of the instruction.
                auto* rest = split(other, it->start());
                rest->reg = -1;
                if (rest->nextUse(0) / 4 * 4 <= rest->start() && rest->nextUse(0) != INT_MAX)
                    throw Unsupported{"no register left"};
                spillLater(rest, rest->start());
            }
    }
    void scan() {
        for (auto& list : parts)
            for (auto& it : list)
                waiting.push(it.get());
        while (!waiting.empty()) {
            auto* it = waiting.top();
            waiting.pop();
            const int at = it->start();
            std::vector<Interval*> stillActive, stillInactive;
            for (auto* list : {&active, &inactive})
                for (auto* other : *list) {
                    if (other->end() <= at) continue;
                    (other->covers(at) ? stillActive : stillInactive).push_back(other);
                }
            active = std::move(stillActive);
            inactive = std::move(stillInactive);
            if (it->uses.empty() && g[it->value].code == Code::Phi && it->nextUse(at) == INT_MAX &&
                parts[it->value].size() == 1 && crowded(it)) {
                it->reg = -1; // Only passes through.
                continue;
            }
            if (!tryFree(it)) takeOver(it);
            if (it->reg >= 0) {
                active.push_back(it);
                out.used |= bit(it->reg);
            }
        }
    }
    bool crowded(const Interval* it) const {
        size_t taken = 0;
        for (auto* other : active)
            taken += isFloat(other->value) == isFloat(it->value);
        return taken >= registers(it->value).size() - 1;
    }

    // Moves between the parts of a value.
    std::vector<int> slot{};
    std::vector<bool> storeAtDefinition{};
    const Interval* partAt(int v, int at) const {
        const Interval* found = nullptr;
        for (auto& p : parts[v]) {
            if (p->start() > at) break;
            if (p->covers(at)) return p.get();
            found = p.get();
        }
        return found;
    }
    Place place(int v, const Interval* part) const {
        if (part->reg >= 0) return {Place::Register, part->reg};
        return {Place::Slot, slot[v]};
    }
    Place placeAt(int v, int at) const {
        const auto& n = g[v];
        if (n.code == Code::Const) return {Place::Constant, n.imm};
        if (n.code == Code::StackAddress) return {Place::Address, n.imm};
        return place(v, partAt(v, at));
    }
    static double weight(int depth) {
        double w = 1;
        while (depth-- > 0)
            w *= 10;
        return w;
    }
    void resolve() {
        std::vector<int> order;
        for (int b : g.order)
            order.push_back(b);
        slot.assign(g.nodes.size(), -1);
        storeAtDefinition.assign(g.nodes.size(), false);
        std::vector<double> moving(g.nodes.size());
        std::vector<bool> spilled(g.nodes.size());
        for (int v = 0; v < int(g.nodes.size()); ++v)
            for (auto& p : parts[v])
                spilled[v] = spilled[v] || p->reg < 0;
        auto starts = [&](int at) { return at % 4 == 0 && code[size_t(at / 4)] < 0; };
        struct Shift {
            int value;
            const Interval *from, *to;
        };
        std::vector<std::vector<Shift>> inside(code.size());
        std::map<std::pair<int, int>, std::vector<Shift>> edges;
        for (int v = 0; v < int(g.nodes.size()); ++v)
            for (size_t i = 1; i < parts[v].size(); ++i) {
                const auto *from = parts[v][i - 1].get(), *to = parts[v][i].get();
                if (from->end() != to->start() || starts(to->start())) continue;
                if (from->reg == to->reg) continue;
                inside[size_t(to->start() / 4)].push_back({v, from, to});
                if (from->reg >= 0 && to->reg < 0)
                    moving[v] += weight(depthAt[size_t(to->start() / 4)]);
            }
        for (int b : order)
            for (int s : g.blocks[b].succs) {
                const int end = bounds[b].second * 4 + 3, begin = bounds[s].first * 4;
                auto& list = edges[{b, s}];
                for (size_t w = 0; w < live[s].size(); ++w)
                    for (uint64_t rest = live[s][w]; rest; rest &= rest - 1) {
                        const int v = int(w * 64) + std::countr_zero(rest);
                        if (parts[v].size() < 2) continue;
                        const auto *from = partAt(v, end), *to = partAt(v, begin);
                        if (from == to || from->reg == to->reg) continue;
                        list.push_back({v, from, to});
                        if (from->reg >= 0 && to->reg < 0)
                            moving[v] += weight(std::min(g.blocks[b].depth, g.blocks[s].depth));
                    }
            }
        // A spilled value is stored once where it is defined, or where it leaves its register.
        std::vector<std::pair<int, int>> free; // End and slot.
        std::vector<int> values;
        for (int v = 0; v < int(g.nodes.size()); ++v)
            if (spilled[v]) values.push_back(v);
        std::ranges::sort(values, {}, [&](int v) { return parts[v][0]->start(); });
        for (int v : values) {
            const int start = parts[v][0]->start(), end = parts[v].back()->end();
            storeAtDefinition[v] =
                parts[v][0]->reg >= 0 && moving[v] >= weight(depthAt[size_t(start / 4)]);
            const auto it = std::ranges::find_if(free, [&](auto& f) { return f.first <= start; });
            if (it != free.end()) {
                slot[v] = it->second;
                it->first = end;
            } else {
                slot[v] = int(out.slots++);
                free.push_back({end, slot[v]});
            }
        }
        auto add = [&](std::vector<Move>& list, const Shift& s) {
            if (s.to->reg < 0 && storeAtDefinition[s.value]) return;
            list.push_back({place(s.value, s.from), place(s.value, s.to), g[s.value].type});
        };
        out.places.assign(g.nodes.size(), {});
        out.operands.resize(g.nodes.size());
        std::vector<Mask> across(code.size());
        for (auto& list : parts)
            for (auto& p : list) {
                if (p->reg < 0) continue;
                for (auto& s : p->spans)
                    for (int i = (s.from + 2) / 4; 4 * i + 1 < s.to; ++i)
                        if (code[size_t(i)] >= 0 && needs[code[size_t(i)]].slow &&
                            s.from <= 4 * i + 1)
                            across[size_t(i)] |= bit(p->reg);
            }
        auto idle = [&](int i) {
            std::vector<bool> taken(out.slots);
            for (int v : values)
                if (parts[v][0]->start() <= 4 * i && parts[v].back()->end() > 4 * i + 1)
                    taken[size_t(slot[v])] = true;
            std::vector<int> list;
            for (int s = 0; s < int(out.slots); ++s)
                if (!taken[size_t(s)]) list.push_back(s);
            return list;
        };
        std::map<int, size_t> index;
        for (int b : order) {
            index[b] = out.parts.size();
            Allocation::Part part{b, {}, {}, {}};
            auto definition = [&](int v) {
                if (parts[v].empty()) return;
                out.places[v] = place(v, parts[v][0].get());
                if (storeAtDefinition[v])
                    part.stores.push_back({out.places[v], {Place::Slot, slot[v]}, g[v].type});
            };
            for (int v : g.blocks[b].phis)
                definition(v);
            for (int v : g.blocks[b].nodes)
                if (g[v].code == Code::Param) {
                    definition(v);
                    if (!parts[v].empty())
                        part.entry.push_back(
                            {{Place::Incoming, g[v].imm}, out.places[v], g[v].type});
                }
            for (int i = bounds[b].first + 1; i <= bounds[b].second; ++i) {
                const int v = code[size_t(i)];
                Allocation::Step step{v, {}, {}, across[size_t(i)]};
                if (needs[v].exact) step.idle = idle(i);
                for (auto& s : inside[size_t(i)])
                    add(step.before, s);
                for (auto& use : needs[v].uses)
                    out.operands[v].push_back(placeAt(use.value, 4 * i));
                if (g[v].type != Type::None && !parts[v].empty()) {
                    out.places[v] = place(v, parts[v][0].get());
                    if (storeAtDefinition[v])
                        step.after.push_back({out.places[v], {Place::Slot, slot[v]}, g[v].type});
                }
                part.steps.push_back(std::move(step));
            }
            out.parts.push_back(std::move(part));
        }
        for (int b : order)
            for (int s : g.blocks[b].succs) {
                std::vector<Move> moves;
                for (auto& shift : edges[{b, s}])
                    add(moves, shift);
                const auto& preds = g.blocks[s].preds;
                const auto at = size_t(std::ranges::find(preds, b) - preds.begin());
                for (int phi : g.blocks[s].phis) {
                    if (parts[phi].empty()) continue;
                    const auto from = placeAt(g[phi].args[at], bounds[b].second * 4 + 3);
                    const auto to = place(phi, parts[phi][0].get());
                    if (from != to) moves.push_back({from, to, g[phi].type});
                }
                if (moves.empty()) continue;
                if (g.blocks[b].succs.size() == 1) {
                    auto& last = out.parts[index[b]].steps.back();
                    last.after = std::move(moves);
                } else {
                    auto& entry = out.parts[index[s]].entry;
                    entry.insert(entry.end(), moves.begin(), moves.end());
                }
            }
    }
};
} // namespace
Allocation allocate(Graph& g, const Target& target) {
    Allocator a{g, target};
    a.splitEdges();
    a.fuse();
    a.number();
    a.liveness();
    a.build();
    a.scan();
    a.resolve();
    return std::move(a.out);
}
} // namespace rook::jit
#endif
