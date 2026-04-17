#include "regex.hpp"
#include "json.hpp"
#include "network.hpp"
#include "values.hpp"
#include <algorithm>
#include <charconv>
#include <limits>

namespace rook::regex {
namespace {
constexpr size_t npos = std::string_view::npos;
constexpr size_t maxCode = 20000, maxVisits = 200000, maxSlots = 1 << 20;
constexpr int maxRepeat = 1000, maxDepth = 200, maxGroups = 100;
constexpr char32_t lastCode = 0x10ffff;

char32_t decode(std::string_view text, size_t& at) {
    auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
    const unsigned char lead = byte(at);
    if (lead < 0x80) {
        ++at;
        return lead;
    }
    const size_t width = detail::utf8Width(text, at);
    if (!width) throw std::runtime_error("invalid UTF-8");
    char32_t code = lead & (0xff >> (width + 1));
    for (size_t i = 1; i < width; ++i)
        code = code << 6 | (byte(at + i) & 0x3f);
    at += width;
    return code;
}
bool word(char32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
char32_t fold(char32_t c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

using Ranges = std::vector<Range>;
void normalize(Ranges& ranges) {
    std::ranges::sort(ranges, {}, &Range::first);
    Ranges merged;
    for (auto r : ranges) {
        if (!merged.empty() && r.first <= merged.back().last + 1)
            merged.back().last = std::max(merged.back().last, r.last);
        else
            merged.push_back(r);
    }
    ranges = std::move(merged);
}
Ranges invert(Ranges ranges) {
    normalize(ranges);
    Ranges result;
    char32_t next = 0;
    for (auto r : ranges) {
        if (r.first > next) result.push_back({next, r.first - 1});
        next = r.last + 1;
    }
    if (next <= lastCode) result.push_back({next, lastCode});
    return result;
}
void addFolded(Ranges& ranges) {
    const auto original = ranges;
    for (auto r : original) {
        auto shift = [&](char32_t low, char32_t high, int delta) {
            const auto a = std::max(r.first, low), b = std::min(r.last, high);
            if (a <= b) ranges.push_back({char32_t(a + delta), char32_t(b + delta)});
        };
        shift('A', 'Z', 32);
        shift('a', 'z', -32);
    }
}
std::optional<Ranges> shorthand(char32_t c) {
    Ranges ranges;
    switch (c) {
    case 'd': case 'D': ranges = {{'0', '9'}}; break;
    case 'w': case 'W': ranges = {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}}; break;
    case 's': case 'S':
        ranges = {{'\t', '\r'}, {' ', ' '}, {0xa0, 0xa0}, {0x1680, 0x1680}, {0x2000, 0x200a},
                  {0x2028, 0x2029}, {0x202f, 0x202f}, {0x205f, 0x205f}, {0x3000, 0x3000},
                  {0xfeff, 0xfeff}};
        break;
    default: return std::nullopt;
    }
    return c < 'a' ? invert(ranges) : ranges;
}

struct Node {
    enum Kind { Empty, Char, Set, Assert, Group, Concat, Choice, Repeat } kind = Empty;
    uint32_t value = 0; // Character, set index, assertion or group number.
    int min = 0, max = 0;
    bool greedy = true;
    std::vector<Node> children = {};
    bool nullable() const {
        switch (kind) {
        case Char: case Set: return false;
        case Group: return children[0].nullable();
        case Concat: return std::ranges::all_of(children, &Node::nullable);
        case Choice: return std::ranges::any_of(children, &Node::nullable);
        case Repeat: return !min || children[0].nullable();
        default: return true;
        }
    }
};

class Parser {
    std::u32string source;
    size_t at = 0;
    int depth = 0;
    Pattern& out;
    bool multiline = false, dotAll = false;

    [[noreturn]] void fail(const std::string& message, size_t where) const {
        throw Error(message + " at character " + std::to_string(where + 1));
    }
    [[noreturn]] void fail(const std::string& message) const { fail(message, at); }
    bool more() const { return at < source.size(); }
    bool peek(char32_t c) const { return more() && source[at] == c; }
    bool take(char32_t c) {
        if (!peek(c)) return false;
        ++at;
        return true;
    }
    bool take(std::u32string_view text) {
        if (!std::u32string_view(source).substr(at).starts_with(text)) return false;
        at += text.size();
        return true;
    }
    Node set(Ranges ranges) {
        normalize(ranges);
        out.sets.push_back(std::move(ranges));
        return {Node::Set, uint32_t(out.sets.size() - 1)};
    }
    Node character(char32_t c) const {
        return {Node::Char, uint32_t(out.ignoreCase ? fold(c) : c)};
    }
    char32_t hex(size_t minimum, size_t maximum) {
        char32_t code = 0;
        size_t count = 0;
        for (; count < maximum && more(); ++count, ++at) {
            const char32_t c = fold(source[at]);
            if (c >= '0' && c <= '9') code = code * 16 + (c - '0');
            else if (c >= 'a' && c <= 'f') code = code * 16 + (c - 'a' + 10);
            else break;
        }
        if (count < minimum || code > lastCode || (code >= 0xd800 && code <= 0xdfff))
            fail("invalid character escape");
        return code;
    }
    // Reads the escape after its backslash. Class shorthands are handled by callers.
    char32_t escape() {
        if (!more()) fail("trailing backslash");
        const char32_t c = source[at++];
        switch (c) {
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case 'f': return '\f';
        case 'v': return '\v';
        case '0': return 0;
        case 'x': return hex(2, 2);
        case 'u': {
            if (!take(U'{')) return hex(4, 4);
            const char32_t code = hex(1, 6);
            if (!take(U'}')) fail("expected } after the character code");
            return code;
        }
        default:
            if (c >= '1' && c <= '9') fail("backreferences are not supported", at - 2);
            if (word(c)) fail("unknown escape", at - 2);
            return c;
        }
    }
    Node bracket() {
        const size_t opened = at - 1;
        const bool negated = take(U'^');
        Ranges ranges;
        while (!take(U']')) {
            if (!more()) fail("missing ]", opened);
            // Returns no character for a shorthand, which cannot bound a range.
            auto member = [&]() -> std::optional<char32_t> {
                if (!take(U'\\')) return source[at++];
                if (more()) {
                    if (auto items = shorthand(source[at])) {
                        ++at;
                        ranges.insert(ranges.end(), items->begin(), items->end());
                        return std::nullopt;
                    }
                    if (take(U'b')) return U'\b';
                }
                return escape();
            };
            const size_t start = at;
            const auto first = member();
            if (at + 1 < source.size() && source[at] == '-' && source[at + 1] != ']') {
                ++at;
                const auto last = member();
                if (!first || !last || *first > *last) fail("invalid character range", start);
                ranges.push_back({*first, *last});
            } else if (first) {
                ranges.push_back({*first, *first});
            }
        }
        if (out.ignoreCase) addFolded(ranges);
        return set(negated ? invert(std::move(ranges)) : std::move(ranges));
    }
    Node group() {
        const size_t opened = at - 1;
        if (++depth > maxDepth) fail("groups are nested too deeply", opened);
        std::string name;
        bool capture = true;
        if (take(U'?')) {
            if (take(U':')) {
                capture = false;
            } else if (peek(U'=') || peek(U'!') || take(U"<=") || take(U"<!")) {
                fail("lookaround is not supported", opened);
            } else if (take(U"P<") || take(U'<')) {
                while (more() && word(source[at])) name += char(source[at++]);
                if (name.empty() || (name[0] >= '0' && name[0] <= '9') || !take(U'>'))
                    fail("invalid group name");
                if (std::ranges::find(out.names, name) != out.names.end())
                    fail("duplicate group name " + name, opened);
            } else {
                fail("unknown group type", opened);
            }
        }
        uint32_t index = 0;
        if (capture) {
            if (out.names.size() > size_t(maxGroups)) fail("too many groups", opened);
            index = uint32_t(out.names.size());
            out.names.push_back(std::move(name));
        }
        auto body = choice();
        if (!take(U')')) fail("missing )", opened);
        --depth;
        if (!capture) return body;
        Node node{Node::Group, index};
        node.children.push_back(std::move(body));
        return node;
    }
    Node atom() {
        const char32_t c = source[at++];
        switch (c) {
        case '(': return group();
        case '[': return bracket();
        case '.': return set(dotAll ? Ranges{{0, lastCode}} : invert({{'\n', '\n'}}));
        case '^': return {Node::Assert, multiline ? LineStart : TextStart};
        case '$': return {Node::Assert, multiline ? LineEnd : TextEnd};
        case '*': case '+': case '?': fail("nothing to repeat", at - 1);
        case '\\':
            if (more()) {
                if (auto items = shorthand(source[at])) {
                    ++at;
                    return set(std::move(*items));
                }
                if (take(U'b')) return {Node::Assert, Boundary};
                if (take(U'B')) return {Node::Assert, NotBoundary};
                if (take(U'A')) return {Node::Assert, TextStart};
                if (take(U'z')) return {Node::Assert, TextEnd};
            }
            return character(escape());
        default: return character(c);
        }
    }
    // A brace that does not form a complete quantifier is a literal character.
    bool bounds(int& min, int& max) {
        const size_t start = at;
        auto number = [&](int& value) {
            const size_t digits = at;
            value = 0;
            for (; more() && source[at] >= '0' && source[at] <= '9'; ++at)
                value = std::min(maxRepeat + 1, value * 10 + int(source[at] - '0'));
            return at > digits;
        };
        if (!take(U'{') || !number(min)) return at = start, false;
        max = min;
        if (take(U',') && !number(max)) max = -1;
        if (!take(U'}')) return at = start, false;
        if (min > maxRepeat || max > maxRepeat) fail("repeat count exceeds 1000", start);
        if (max >= 0 && max < min) fail("repeat bounds are reversed", start);
        return true;
    }
    Node repeated() {
        auto node = atom();
        bool quantified = false;
        while (more()) {
            const size_t start = at;
            int min = 0, max = -1;
            if (take(U'*')) {}
            else if (take(U'+')) min = 1;
            else if (take(U'?')) max = 1;
            else if (!bounds(min, max)) break;
            if (quantified) fail("nothing to repeat", start);
            quantified = true;
            Node repeat{Node::Repeat, 0, min, max, !take(U'?')};
            repeat.children.push_back(std::move(node));
            node = std::move(repeat);
        }
        return node;
    }
    Node choice() {
        std::vector<Node> branches;
        do {
            Node sequence{Node::Concat};
            while (more() && !peek(U'|') && !peek(U')')) sequence.children.push_back(repeated());
            branches.push_back(std::move(sequence));
        } while (take(U'|'));
        if (branches.size() == 1) return std::move(branches[0]);
        Node node{Node::Choice};
        node.children = std::move(branches);
        return node;
    }

  public:
    Parser(std::string_view text, std::string_view flags, Pattern& pattern) : out(pattern) {
        for (size_t i = 0; i < text.size();) source += decode(text, i);
        for (char flag : flags) {
            bool& option = flag == 'i'   ? out.ignoreCase
                           : flag == 'm' ? multiline
                           : flag == 's' ? dotAll
                                         : throw Error("unknown flag, use i, m or s");
            if (option) throw Error("repeated flag");
            option = true;
        }
        out.names.emplace_back();
    }
    Node parse() {
        auto node = choice();
        if (more()) fail("unmatched )");
        return node;
    }
};

class Emitter {
    Pattern& out;
    size_t visits = 0;
    uint32_t emit(Instruction i) {
        if (out.code.size() >= maxCode) throw Error("pattern is too large");
        out.code.push_back(i);
        return uint32_t(out.code.size() - 1);
    }
    uint32_t here() const { return uint32_t(out.code.size()); }
    uint32_t split() { return emit({Instruction::Split}); }
    void aim(uint32_t at, uint32_t inside, uint32_t outside, bool greedy) {
        out.code[at].x = greedy ? inside : outside;
        out.code[at].y = greedy ? outside : inside;
    }

  public:
    explicit Emitter(Pattern& pattern) : out(pattern) {}
    void node(const Node& n) {
        // Repeating an empty group emits nothing, so the code limit misses it.
        if (++visits > maxVisits) throw Error("pattern is too large");
        switch (n.kind) {
        case Node::Empty: break;
        case Node::Char: emit({Instruction::Char, n.value}); break;
        case Node::Set: emit({Instruction::Set, n.value}); break;
        case Node::Assert: emit({Instruction::Assert, n.value}); break;
        case Node::Group:
            emit({Instruction::Save, n.value * 2});
            node(n.children[0]);
            emit({Instruction::Save, n.value * 2 + 1});
            break;
        case Node::Concat:
            for (auto& child : n.children) node(child);
            break;
        case Node::Choice: {
            std::vector<uint32_t> ends;
            for (size_t i = 0; i < n.children.size(); ++i) {
                const bool last = i + 1 == n.children.size();
                const uint32_t fork = last ? 0 : split();
                node(n.children[i]);
                if (last) break;
                ends.push_back(emit({Instruction::Jump}));
                aim(fork, fork + 1, here(), true);
            }
            for (auto end : ends) out.code[end].x = here();
            break;
        }
        case Node::Repeat: {
            const auto& body = n.children[0];
            for (int i = 1; i < n.min; ++i) node(body);
            if (n.max < 0) {
                // An empty body must still record its captures, so test it once
                // before looping instead of skipping it at the loop head.
                const bool optional = !n.min;
                const uint32_t skip = optional ? split() : 0;
                const uint32_t start = here();
                node(body);
                const uint32_t loop = split();
                aim(loop, start, here(), n.greedy);
                if (optional) aim(skip, start, here(), n.greedy);
                break;
            }
            if (n.min) node(body);
            std::vector<uint32_t> skips;
            for (int i = n.min; i < n.max; ++i) {
                skips.push_back(split());
                node(body);
            }
            for (auto at : skips) aim(at, at + 1, here(), n.greedy);
            break;
        }
        }
    }
};

bool contains(const Ranges& ranges, char32_t c) {
    auto after = std::ranges::upper_bound(ranges, c, {}, &Range::first);
    return after != ranges.begin() && c <= std::prev(after)->last;
}
} // namespace

Pattern::Pattern(std::string_view source, std::string_view flags) {
    const auto tree = Parser(source, flags, *this).parse();
    Emitter(*this).node(tree);
    code.push_back({Instruction::Match});
    if (code.size() * names.size() * 2 > maxSlots) throw Error("pattern is too large");
    if (tree.nullable()) return;
    std::array<bool, 128> ascii{};
    std::vector<bool> seen(code.size());
    std::vector<uint32_t> work{0};
    while (!work.empty()) {
        const auto pc = work.back();
        work.pop_back();
        if (seen[pc]) continue;
        seen[pc] = true;
        const auto i = code[pc];
        switch (i.kind) {
        case Instruction::Char:
            if (i.x < 128) ascii[i.x] = true;
            if (ignoreCase && i.x >= 'a' && i.x <= 'z') ascii[i.x - 32] = true;
            break;
        case Instruction::Set:
            for (char32_t c = 0; c < 128; ++c)
                if (contains(sets[i.x], c)) ascii[c] = true;
            break;
        case Instruction::Split: work.push_back(i.y); [[fallthrough]];
        case Instruction::Jump: work.push_back(i.x); break;
        case Instruction::Save: case Instruction::Assert: work.push_back(pc + 1); break;
        case Instruction::Match: return;
        }
    }
    first = ascii;
}

Matcher::Matcher(const Pattern& p, std::string_view input)
    : pattern(p), text(input), slots(p.names.size() * 2), scratch(slots) {
    for (auto* threads : {&current, &next}) {
        threads->sparse.resize(p.code.size());
        threads->dense.reserve(p.code.size());
        threads->captures.resize(p.code.size() * slots);
    }
}
bool Matcher::holds(uint32_t assertion, size_t at) const {
    auto wordAt = [&](size_t i) { return i < text.size() && word(static_cast<unsigned char>(text[i])); };
    switch (assertion) {
    case TextStart: return !at;
    case TextEnd: return at == text.size();
    case LineStart: return !at || text[at - 1] == '\n';
    case LineEnd: return at == text.size() || text[at] == '\n';
    default: return ((at && wordAt(at - 1)) != wordAt(at)) == (assertion == Boundary);
    }
}
// Follows instructions that consume no text, in priority order. scratch holds
// the captures of the current path and is restored when a branch finishes.
void Matcher::add(Threads& threads, uint32_t start, size_t at) {
    constexpr uint32_t restore = std::numeric_limits<uint32_t>::max();
    work.push_back({start, 0, 0});
    while (!work.empty()) {
        const auto item = work.back();
        work.pop_back();
        if (item.pc == restore) {
            scratch[item.slot] = item.previous;
            continue;
        }
        for (uint32_t pc = item.pc; !threads.contains(pc);) {
            const uint32_t index = uint32_t(threads.dense.size());
            threads.sparse[pc] = index;
            threads.dense.push_back(pc);
            const auto& i = pattern.code[pc];
            if (i.kind == Instruction::Jump) {
                pc = i.x;
            } else if (i.kind == Instruction::Split) {
                work.push_back({i.y, 0, 0});
                pc = i.x;
            } else if (i.kind == Instruction::Save) {
                work.push_back({restore, i.x, scratch[i.x]});
                scratch[i.x] = at;
                ++pc;
            } else if (i.kind == Instruction::Assert) {
                if (!holds(i.x, at)) break;
                ++pc;
            } else {
                std::ranges::copy(scratch, threads.captures.begin() + ptrdiff_t(index * slots));
                break;
            }
        }
    }
}
bool Matcher::find(size_t start, Captures& result) {
    bool matched = false;
    current.dense.clear();
    for (size_t at = start;;) {
        if (current.dense.empty()) {
            if (matched) return true;
            if (pattern.first) {
                const auto& starts = *pattern.first;
                while (at < text.size() && static_cast<unsigned char>(text[at]) < 128 &&
                       !starts[size_t(text[at])])
                    ++at;
                if (at == text.size()) return false;
            }
        }
        if (!matched) {
            std::ranges::fill(scratch, npos);
            scratch[0] = at;
            add(current, 0, at);
        }
        const bool end = at == text.size();
        const size_t here = at;
        char32_t c = end ? 0 : decode(text, at);
        const char32_t folded = pattern.ignoreCase ? fold(c) : c;
        next.dense.clear();
        for (size_t t = 0; t < current.dense.size(); ++t) {
            const auto pc = current.dense[t];
            const auto& i = pattern.code[pc];
            const auto captures = current.captures.begin() + ptrdiff_t(t * slots);
            if (i.kind == Instruction::Match) {
                result.assign(captures, captures + ptrdiff_t(slots));
                result[1] = here;
                matched = true;
                break;
            }
            if (end || !((i.kind == Instruction::Char && i.x == folded) ||
                         (i.kind == Instruction::Set && contains(pattern.sets[i.x], c))))
                continue;
            std::copy_n(captures, slots, scratch.begin());
            add(next, pc + 1, at);
        }
        std::swap(current, next);
        if (end) return matched;
    }
}
} // namespace rook::regex

namespace rook::detail {
namespace {
using regex::Captures;
using regex::Pattern;

std::shared_ptr<const Pattern> pattern(CvContext* ctx, const std::string& source,
                                       const std::string& flags) {
    if (!ctx->regexes) ctx->regexes = std::make_shared<RegexCache>();
    auto& cache = ctx->regexes->patterns;
    const auto key = std::to_string(flags.size()) + ":" + flags + source;
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    auto compiled = std::make_shared<const Pattern>(source, flags);
    if (cache.size() >= 64) cache.clear();
    cache.emplace(key, compiled);
    return compiled;
}
// Calls visit for each match from left to right. An empty match advances one character.
template <class Visit>
void each(const Pattern& pattern, const std::string& text, int64_t limit, Visit visit) {
    if (!validUtf8(text)) throw std::runtime_error("invalid UTF-8");
    regex::Matcher matcher(pattern, text);
    Captures match;
    for (size_t at = 0; at <= text.size() && matcher.find(at, match);) {
        visit(match);
        if (limit > 0 && !--limit) break;
        at = match[1];
        if (match[0] == match[1]) at += at < text.size() ? utf8Width(text, at) : 1;
    }
}
struct Piece {
    std::string literal;
    int group = -1;
};
std::vector<Piece> replacement(const Pattern& pattern, const std::string& source) {
    std::vector<Piece> pieces;
    std::string literal;
    for (size_t i = 0; i < source.size();) {
        if (source[i] != '$') {
            literal += source[i++];
            continue;
        }
        if (++i < source.size() && source[i] == '$') {
            literal += source[i++];
            continue;
        }
        const bool braced = i < source.size() && source[i] == '<';
        size_t end;
        if (braced) {
            end = source.find('>', ++i);
        } else {
            end = i;
            while (end < source.size() && source[end] >= '0' && source[end] <= '9') ++end;
        }
        if (end == source.npos || end == i)
            throw regex::Error("invalid replacement, write $$ for a dollar sign");
        const auto name = source.substr(i, end - i);
        i = end + braced;
        int group = -1;
        const auto parsed = std::from_chars(name.data(), name.data() + name.size(), group);
        if (parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size()) {
            const auto it = std::ranges::find(pattern.names, name);
            group = it == pattern.names.end() ? -1 : int(it - pattern.names.begin());
        }
        if (group < 0 || size_t(group) >= pattern.names.size())
            throw regex::Error("replacement names unknown group " + name);
        pieces.push_back({std::move(literal), group});
        literal.clear();
    }
    pieces.push_back({std::move(literal), -1});
    return pieces;
}
} // namespace

CvValue regexBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    std::vector<std::string> reply{"ok"};
    try {
        const auto compiled = pattern(ctx, object(args[0]).text, object(args[1]).text);
        if (op == CV_StdRegexCompile) {
            reply.insert(reply.end(), compiled->names.begin(), compiled->names.end());
            return stringArray(ctx, reply);
        }
        const auto& text = object(args[2]).text;
        if (op == CV_StdRegexFind) {
            size_t offset = 0;
            int64_t index = 0;
            auto position = [&](size_t target) {
                index += utf8Count(std::string_view(text).substr(offset, target - offset));
                offset = target;
                return std::to_string(index);
            };
            each(*compiled, text, args[3].i, [&](const Captures& match) {
                reply.push_back(position(match[0]));
                reply.push_back(position(match[1]));
                for (size_t i = 0; i < match.size(); i += 2) {
                    const bool used = match[i + 1] != std::string::npos;
                    reply.push_back(used ? "1" : "");
                    reply.push_back(used ? text.substr(match[i], match[i + 1] - match[i]) : "");
                }
            });
            return stringArray(ctx, reply);
        }
        size_t copied = 0;
        if (op == CV_StdRegexSplit) {
            each(*compiled, text, args[3].i, [&](const Captures& match) {
                reply.push_back(text.substr(copied, match[0] - copied));
                copied = match[1];
            });
            reply.push_back(text.substr(copied));
            return stringArray(ctx, reply);
        }
        const auto pieces = replacement(*compiled, object(args[3]).text);
        std::string output;
        each(*compiled, text, args[4].i, [&](const Captures& match) {
            output.append(text, copied, match[0] - copied);
            for (const auto& piece : pieces) {
                output += piece.literal;
                if (piece.group < 0) continue;
                const size_t from = match[size_t(piece.group) * 2], to = match[size_t(piece.group) * 2 + 1];
                if (to != std::string::npos) output.append(text, from, to - from);
            }
            copied = match[1];
        });
        output.append(text, copied);
        reply.push_back(std::move(output));
        return stringArray(ctx, reply);
    } catch (const regex::Error& e) {
        return resultArray(ctx, false, e.what());
    }
}
} // namespace rook::detail
