#include "debugger.hpp"
#include "../runtime/json.hpp"
#include "../runtime/values.hpp"
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <cerrno>
#include <poll.h>
#include <unistd.h>
#endif

namespace rook {
namespace {
constexpr int64_t page = 100;
std::string spelled(const std::string& text) {
    return detail::quoteJson(text).value_or("\"\"");
}
std::string clean(const std::string& path) {
    std::error_code error;
    auto full = fs::weakly_canonical(fs::path(path), error);
    return (error ? fs::path(path) : full).generic_string();
}
// The start of a text without a cut character.
std::string shortened(const std::string& text, size_t limit) {
    if (text.size() <= limit) return text;
    while (limit && (static_cast<unsigned char>(text[limit]) & 0xc0) == 0x80)
        --limit;
    return text.substr(0, limit) + "…";
}
std::string rest(std::istringstream& in) {
    std::string text;
    std::getline(in >> std::ws, text);
    while (!text.empty() && (text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    return text;
}
// A type the way source spells it, without modules.
std::string typeName(std::string_view type) {
    if (type.starts_with("[") && type.ends_with("]"))
        return "[" + typeName(type.substr(1, type.size() - 2)) + "]";
    const auto open = type.find('<');
    auto name = std::string(type.substr(0, open));
    if (const auto at = name.rfind("::"); at != name.npos) name.erase(0, at + 2);
    if (open == type.npos || !type.ends_with(">")) return name;
    std::vector<std::string> args;
    int nested = 0;
    size_t from = open + 1;
    for (size_t i = from; i < type.size(); ++i) {
        const char c = type[i];
        if (!nested && (c == ',' || i + 1 == type.size())) {
            args.push_back(typeName(type.substr(from, i - from)));
            from = i + 1;
        }
        if (c == '<' || c == '[') ++nested;
        if (c == '>' || c == ']') --nested;
    }
    std::string result;
    const bool function = name == "$Fn";
    if (function) {
        result = args.front();
        args.erase(args.begin());
    }
    std::string list;
    for (auto& arg : args)
        list += (list.empty() ? "" : ", ") + arg;
    if (function) return "fn(" + list + ") -> " + result;
    return name == "$Tuple" ? "(" + list + ")" : name + "<" + list + ">";
}
// Collections of the standard library show what they hold.
enum class Holder { None, Map, Set };
Holder holderOf(const Class& cls) {
    const auto name = displayName(cls.name);
    return name.starts_with("collections::Map<")   ? Holder::Map
           : name.starts_with("collections::Set<") ? Holder::Set
                                                   : Holder::None;
}
bool functionOf(const std::string& cls) {
    return cls.starts_with("$lambda") || cls.starts_with("$Fn<");
}
int fieldOf(const Class& cls, std::string_view name) {
    for (size_t i = 0; i < cls.fields.size(); ++i)
        if (cls.fields[i].name == name) return int(i);
    return -1;
}
// The names of the variants follow the tag of an enum.
std::vector<std::string> variantsOf(const Class& cls) {
    std::vector<std::string> names;
    if (cls.fields.empty() || !cls.fields[0].name.starts_with("$tag")) return names;
    std::istringstream in(cls.fields[0].name.substr(4));
    for (std::string name; in >> name;)
        names.push_back(name);
    return names;
}
std::string functionName(const Program& p, int index) {
    const auto& name = p.functions[size_t(index)].name;
    if (functionOf(name)) return "fn";
    if (name == "$rook_async_main") return "start";
    if (const auto async = detail::taskName(name, ".resume"); !async.empty())
        return displayName(async);
    return displayName(name);
}
} // namespace

void VM::Debugger::send(const std::string& event) const {
    std::cerr << "\x1e" + event + "\n" << std::flush;
}
bool VM::Debugger::read(bool wait) {
    if (closed) return false;
    char bytes[4096];
#ifdef _WIN32
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!wait) {
        DWORD ready = 0;
        if (!PeekNamedPipe(in, nullptr, 0, nullptr, &ready, nullptr))
            return GetLastError() == ERROR_BROKEN_PIPE ? (closed = true) : false;
        if (!ready) return false;
    }
    DWORD count = 0;
    if (!ReadFile(in, bytes, sizeof bytes, &count, nullptr) || !count) return closed = true;
#elif defined(__EMSCRIPTEN__)
    size_t count = 0;
    if (wait) closed = true;
#else
    ssize_t count;
    pollfd in{STDIN_FILENO, POLLIN, 0};
    if (!wait && poll(&in, 1, 0) <= 0) return false;
    do
        count = ::read(STDIN_FILENO, bytes, sizeof bytes);
    while (count < 0 && errno == EINTR);
    if (count <= 0) return closed = true;
#endif
    buffer.append(bytes, size_t(count));
    return true;
}
bool VM::Debugger::next(std::string& line) {
    const auto end = buffer.find('\n');
    if (end == buffer.npos) return false;
    line = buffer.substr(0, end);
    buffer.erase(0, end + 1);
    return true;
}
void VM::Debugger::listen(const Program& p) {
    if (!json || closed) return;
    const auto now = Clock::now();
    if (now - heard < std::chrono::milliseconds(15)) return;
    heard = now;
    while (read(false) && !closed) {
    }
    for (std::string line; next(line);)
        obey(p, nullptr, {}, line);
    if (closed) throw std::runtime_error("debugger quit");
}
int VM::Debugger::fileOf(const Program& p, const std::string& path) {
    while (paths.size() < p.files.size())
        paths.push_back(clean(p.files[paths.size()]));
    const auto wanted = clean(path);
    for (size_t i = 0; i < paths.size(); ++i)
        if (paths[i] == wanted) return int(i);
    const auto end = "/" + fs::path(path).generic_string();
    for (size_t i = 0; i < paths.size(); ++i)
        if (("/" + paths[i]).ends_with(end)) return int(i);
    return -1;
}
// The line itself or the next one with code in the same function, zero without one.
int VM::Debugger::codeLine(const Program& p, int file, int line) {
    int best = 0;
    for (auto& fn : p.functions) {
        if (fn.loc.file != file || fn.loc.line > line) continue;
        for (auto& ins : fn.code)
            if (ins.loc.file == file && ins.loc.line >= line && (!best || ins.loc.line < best))
                best = ins.loc.line;
    }
    return best;
}
std::vector<int> VM::Debugger::place(const Program& p, int file, const std::vector<int>& lines) {
    std::vector<int> found;
    for (int line : lines) {
        found.push_back(codeLine(p, file, line));
        asked[file].push_back(line);
        if (found.back()) breaks.emplace(file, found.back());
    }
    return found;
}
bool VM::Debugger::resumes(const Program& p, int index) {
    while (coroutines.size() < p.functions.size())
        coroutines.push_back(
            !detail::taskName(p.functions[coroutines.size()].name, ".resume").empty());
    return coroutines[size_t(index)];
}
void VM::Debugger::reloaded(const Program& p) {
    breaks.clear();
    for (auto& [file, lines] : asked)
        for (int line : lines)
            if (const int found = codeLine(p, file, line)) breaks.emplace(file, found);
}
void VM::Debugger::enter(const Program& p, const CvContext& ctx, Loc here) {
    if (!--moves) {
        moves = 8;
        listen(p);
    }
    last = here;
    stack = ctx.stack.size();
    seen.resize(stack, Loc{-1, 0, 0});
    // Coming back from a call to the line that made it.
    auto& line = seen.back();
    bool same = line.file == here.file && line.line == here.line;
    const auto& frame = ctx.stack.back();
    const auto& name = p.functions[size_t(frame.fn)].name;
    if (resumes(p, frame.fn)) {
        const auto& start = p.functions[size_t(frame.fn)].loc;
        // Finding the place where the task goes on.
        if (here.file == start.file && here.line == start.line) return;
        if (tasks.size() > 4096) tasks.clear();
        auto& left = tasks[frame.regs[0].obj];
        if (line.line == 0 && left.file == here.file && left.line == here.line) same = true;
        left = here;
    } else if (name.starts_with("$frame")) {
        return; // Written by the compiler.
    }
    line = here;
    const bool own = size_t(here.file) >= foreign.size() || !foreign[size_t(here.file)];
    if (wanted && own) return stop(p, ctx, here, "pause");
    // Leaving a function stops at its call, which may have more to do.
    if (step && leaving && own && stack <= depth) return stop(p, ctx, here, "step");
    if (same) return;
    if (breaks.contains({here.file, here.line})) return stop(p, ctx, here, "breakpoint");
    if (!step) return;
    if (own && (!depth || stack <= depth)) {
        const bool first = !started;
        started = true;
        return stop(p, ctx, here, first ? "start" : "step");
    }
    // The function where the step began returned to code of others.
    if (!own && stack < depth) depth = 0;
}
void VM::Debugger::fail(const Program& p, const CvContext& ctx, const std::string& message) {
    if (failed || closed || ctx.stack.empty() || message == "debugger quit") return;
    failed = true;
    const auto& site = ctx.site(ctx.depth() - 1);
    stop(p, ctx, {site.file, site.line, site.column}, "error", message);
}
void VM::Debugger::stop(const Program& p, const CvContext& ctx, Loc here, const std::string& reason,
                        const std::string& message) {
    std::cout << std::flush;
    std::fflush(stdout);
    wanted = false;
    opened.clear();
    if (json) {
        std::string event = "{\"event\":\"paused\",\"reason\":" + spelled(reason) +
                            ",\"message\":" + spelled(message) + ",\"stack\":[";
        // The newest frame first. A runaway recursion has thousands.
        constexpr size_t most = 200;
        for (size_t i = 0; i < std::min(ctx.stack.size(), most); ++i) {
            const size_t frame = ctx.stack.size() - 1 - i;
            Loc at = here;
            if (i && int(frame) < ctx.depth()) {
                const auto& site = ctx.site(int(frame));
                at = {site.file, site.line, site.column};
            }
            event += std::string(i ? "," : "") +
                     "{\"name\":" + spelled(functionName(p, ctx.stack[frame].fn)) +
                     ",\"file\":" + spelled(p.files[size_t(at.file)]) +
                     ",\"line\":" + std::to_string(at.line) +
                     ",\"column\":" + std::to_string(at.column) + "}";
        }
        send(event + "]}");
    } else {
        if (!message.empty()) std::cerr << "error: " << message << "\n";
        std::cerr << p.files[size_t(here.file)] << ":" << here.line << " in "
                  << functionName(p, ctx.stack.back().fn) << "\n";
    }
    for (;;) {
        std::string line;
        if (json) {
            while (!next(line) && read(true) && !closed) {
            }
        } else {
            std::cerr << "(castle) ";
            if (!std::getline(std::cin, line)) closed = true;
        }
        if (closed && line.empty()) {
            // Without an editor, nobody could stop the program.
            if (json) throw std::runtime_error("debugger quit");
            step = false;
            forget();
            return;
        }
        if (obey(p, &ctx, here, line)) break;
    }
    heard = Clock::now();
    opened.clear();
    if (json) send("{\"event\":\"running\"}");
}
// Returns whether the program goes on. Without a context it is running.
bool VM::Debugger::obey(const Program& p, const CvContext* ctx, Loc here, const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd == "q" || cmd == "quit") throw std::runtime_error("debugger quit");
    if (cmd == "lines") {
        // All breakpoints of a file: numbers with commas or "-", then the path.
        std::string list;
        in >> list;
        const auto path = rest(in);
        const int file = fileOf(p, path);
        std::vector<int> wanted;
        std::istringstream numbers(list);
        for (std::string number; std::getline(numbers, number, ',');)
            if (const int value = std::atoi(number.c_str()); value > 0) wanted.push_back(value);
        asked.erase(file);
        std::erase_if(breaks, [&](auto& spot) { return spot.first == file; });
        const auto found = file < 0 ? std::vector<int>(wanted.size()) : place(p, file, wanted);
        std::string event = "{\"event\":\"lines\",\"file\":" + spelled(path) + ",\"lines\":[";
        for (size_t i = 0; i < found.size(); ++i)
            event += (i ? "," : "") + std::to_string(found[i]);
        send(event + "]}");
        return false;
    }
    if (cmd == "only") {
        // Steps stay in the files of this folder.
        fileOf(p, "");
        const auto root = clean(rest(in)) + "/";
        foreign.assign(paths.size(), 0);
        for (size_t i = 0; i < paths.size(); ++i)
            foreign[i] = !paths[i].starts_with(root);
        return false;
    }
    if (cmd == "pause") {
        wanted = !ctx;
        return false;
    }
    if (!ctx) return false;
    if (cmd == "c" || cmd == "continue") {
        step = false;
        return true;
    }
    if (cmd == "s" || cmd == "step" || cmd == "n" || cmd == "next" || cmd == "o" || cmd == "out") {
        step = true;
        leaving = cmd[0] == 'o';
        depth = cmd[0] == 's' ? 0 : stack - (cmd[0] == 'o');
        // Leaving the first function ends the program.
        if (cmd[0] == 'o' && !depth) step = false;
        return true;
    }
    if (cmd == "clear") {
        forget();
        return false;
    }
    if (cmd == "vars" || cmd == "open") {
        int64_t which = -1, from = 0, total = 0;
        in >> which >> from;
        std::vector<Item> found;
        if (cmd == "vars") {
            if (which >= 0 && size_t(which) < ctx->stack.size())
                found = locals(p, *ctx, ctx->stack.size() - 1 - size_t(which));
            total = int64_t(found.size());
        } else if (which > 0 && size_t(which) <= opened.size())
            found = children(p, *ctx, opened[size_t(which) - 1], std::max<int64_t>(0, from), total);
        send("{\"event\":" + spelled(cmd) + ",\"id\":" + std::to_string(which) +
             ",\"from\":" + std::to_string(from) + ",\"total\":" + std::to_string(total) +
             ",\"items\":" + items(p, *ctx, found) + "}");
        return false;
    }
    if (json) return false;
    if (cmd == "bt") {
        std::cerr << ctx->trace() << "\n";
    } else if (cmd == "p" || cmd == "print" || cmd == "locals") {
        std::string name;
        in >> name;
        for (auto& item : locals(p, *ctx, ctx->stack.size() - 1)) {
            if (!name.empty() && item.name != name) continue;
            const bool text = item.value.tag == CV_STRING;
            std::cerr << item.name << " = "
                      << (text ? display(*ctx, item.value) : describe(p, *ctx, item.value, 0))
                      << "\n";
        }
    } else if (cmd == "b" || cmd == "break") {
        const auto where = rest(in);
        const auto colon = where.rfind(':');
        const int line = std::atoi(where.substr(colon == where.npos ? 0 : colon + 1).c_str());
        const int file = colon == where.npos ? here.file : fileOf(p, where.substr(0, colon));
        if (line <= 0)
            std::cerr << "usage: break LINE or break FILE:LINE\n";
        else if (file < 0)
            std::cerr << "the program has no such file\n";
        else if (const int found = place(p, file, {line})[0])
            std::cerr << "breakpoint at " << found << "\n";
        else
            std::cerr << "no code at " << line << "\n";
    } else {
        std::cerr << "step, next, out, break [FILE:]LINE, clear, continue, print NAME, locals, bt, "
                     "quit\n";
    }
    return false;
}
std::vector<VM::Debugger::Item> VM::Debugger::locals(const Program& p, const CvContext& ctx,
                                                     size_t index) const {
    const auto& frame = ctx.stack[index];
    const auto& fn = p.functions[size_t(frame.fn)];
    std::vector<std::pair<std::string, size_t>> found;
    for (size_t i = 0; i < fn.regs.size() && i < frame.written.size(); ++i) {
        auto name = fn.regs[i].name;
        // Functions share the variables they capture through an array with one value.
        if (name.ends_with('&')) name.pop_back();
        if (name.empty() || name[0] == '$' || !frame.written[i]) continue;
        auto old = std::ranges::find(found, name, &std::pair<std::string, size_t>::first);
        if (old == found.end())
            found.emplace_back(name, i);
        else if (frame.written[i] >= frame.written[old->second])
            old->second = i;
    }
    std::vector<Item> result;
    for (auto& [name, i] : found) {
        auto type = fn.regs[i].type;
        auto value = boxed(frame.regs[i], tagFor(type));
        if (fn.regs[i].name.ends_with('&') && value.obj) {
            type = element(type);
            if (cv_length(value).i != 1) continue;
            value = detail::field(value, 0);
        }
        if (name == "this" && (functionOf(type) || type.starts_with("$frame"))) continue;
        result.push_back({name, typeName(type), value});
    }
    if (!fn.params || !fn.regs[0].type.starts_with("$lambda")) return result;
    // The first line of a closure stops before it loads what it captured.
    const auto self = boxed(frame.regs[0], CV_OBJECT);
    const auto& fields = p.classes[size_t(detail::object(self).head.cls)].fields;
    for (size_t i = 0; i < fields.size(); ++i) {
        constexpr std::string_view prefix = "$capture.";
        if (!fields[i].name.starts_with(prefix)) continue;
        const auto name = fields[i].name.substr(prefix.size());
        if (std::ranges::find(found, name, &std::pair<std::string, size_t>::first) != found.end())
            continue;
        auto type = fields[i].type;
        auto value = detail::field(self, int64_t(i));
        if (std::ranges::find(fn.regs, name + "&", &Slot::name) != fn.regs.end()) {
            type = element(type);
            value = detail::field(value, 0);
        }
        result.push_back({name, typeName(type), value});
    }
    return result;
}
std::vector<VM::Debugger::Item> VM::Debugger::children(const Program& p, const CvContext& ctx,
                                                       CvValue value, int64_t from,
                                                       int64_t& total) const {
    std::vector<Item> result;
    total = 0;
    if (!value.obj) return result;
    if (value.tag == CV_ARRAY) {
        total = cv_length(value).i;
        for (int64_t i = from; i < std::min(total, from + page); ++i)
            result.push_back({std::to_string(i), "", detail::field(value, i)});
    } else if (value.tag == CV_OBJECT) {
        const auto& cls = p.classes[size_t(detail::object(value).head.cls)];
        if (functionOf(cls.name)) return result;
        if (const auto holder = holderOf(cls); holder != Holder::None) {
            if (holder == Holder::Set) value = detail::field(value, fieldOf(cls, "members"));
            const auto& map = p.classes[size_t(detail::object(value).head.cls)];
            const auto entries = detail::field(value, fieldOf(map, "entries"));
            total = cv_length(entries).i;
            for (int64_t i = from; i < std::min(total, from + page); ++i) {
                const auto entry = detail::field(entries, i);
                const auto& kind = p.classes[size_t(detail::object(entry).head.cls)];
                const auto key = detail::field(entry, fieldOf(kind, "key"));
                if (holder == Holder::Set)
                    result.push_back({std::to_string(i), "", key});
                else
                    result.push_back({describe(p, ctx, key, 1), "",
                                      detail::field(entry, fieldOf(kind, "value"))});
            }
            return result;
        }
        for (size_t i = 0; i < cls.fields.size(); ++i) {
            auto name = cls.fields[i].name;
            auto type = cls.fields[i].type;
            if (name.starts_with("$tag")) continue;
            auto child = detail::field(value, int64_t(i));
            if (name.starts_with("$capture.")) {
                name.erase(0, 9);
            } else if (name.starts_with("$")) {
                // Payloads of the other variants are empty arrays.
                if (child.tag != CV_ARRAY || !child.obj || !cv_length(child).i) continue;
                name.erase(0, name.find('.') + 1);
                type = element(type);
                child = detail::field(child, 0);
            }
            result.push_back({name, typeName(type), child});
        }
        total = int64_t(result.size());
    }
    return result;
}
std::string VM::Debugger::describe(const Program& p, const CvContext& ctx, CvValue value,
                                   int nested) const {
    if (value.tag == CV_STRING)
        return value.obj ? spelled(shortened(detail::textOf(value), nested ? 40 : 400)) : "\"\"";
    if (value.tag == CV_BYTES)
        return value.obj ? std::to_string(detail::bytesOf(value).size()) + " bytes" : "nothing";
    if (value.tag != CV_OBJECT && value.tag != CV_ARRAY) return display(ctx, value);
    if (!value.obj) return "nothing";
    std::string text, end;
    bool tuple = false;
    if (value.tag == CV_OBJECT) {
        const auto& cls = p.classes[size_t(detail::object(value).head.cls)];
        const auto names = variantsOf(cls);
        if (functionOf(cls.name)) return "fn";
        text = typeName(cls.name);
        if (!names.empty()) {
            const auto tag = detail::field(value, 0).i;
            text = tag >= 0 && size_t(tag) < names.size() ? names[size_t(tag)] : text;
        }
        text = text.substr(0, text.find('<'));
        tuple = cls.name.starts_with("$Tuple<");
        if (tuple) text.clear();
    }
    int64_t total = 0;
    const auto found = children(p, ctx, value, 0, total);
    const bool array = value.tag == CV_ARRAY;
    if (array && !total) return "[]";
    if (!array && !total) return text;
    if (nested > 1) return array ? "[" + std::to_string(total) + "]" : text;
    text += array ? "[" : "(";
    const size_t most = nested ? 3 : 6;
    for (size_t i = 0; i < std::min(found.size(), most) && text.size() < 160; ++i) {
        if (i) text += ", ";
        if (!array && !tuple &&
            variantsOf(p.classes[size_t(detail::object(value).head.cls)]).empty() &&
            holderOf(p.classes[size_t(detail::object(value).head.cls)]) != Holder::Set)
            text += found[i].name + ": ";
        text += describe(p, ctx, found[i].value, nested + 1);
        end = i + 1 < size_t(total) ? ", …" : "";
    }
    text += end + (array ? "]" : ")");
    if (array && total > int64_t(most)) text = std::to_string(total) + " " + text;
    return text;
}
std::string VM::Debugger::items(const Program& p, const CvContext& ctx,
                                const std::vector<Item>& found) {
    std::string out = "[";
    for (auto& item : found) {
        size_t id = 0;
        int64_t total = 0;
        if (item.value.tag == CV_ARRAY || item.value.tag == CV_OBJECT)
            children(p, ctx, item.value, 0, total);
        if (total) {
            opened.push_back(item.value);
            id = opened.size();
        }
        out += std::string(out.size() > 1 ? "," : "") + "{\"name\":" + spelled(item.name) +
               ",\"type\":" + spelled(item.type) +
               ",\"value\":" + spelled(describe(p, ctx, item.value, 0)) +
               ",\"id\":" + std::to_string(id) + "}";
    }
    return out + "]";
}
} // namespace rook
