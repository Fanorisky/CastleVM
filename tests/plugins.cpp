#include "../src/runtime/plugin.hpp"
#include "../src/runtime/values.hpp"
#include "rook/embed.h"
#include "rook/vm.hpp"
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <thread>
using namespace rook;
extern "C" const RookPluginDescriptorV1* ROOK_PLUGIN_CALL rook_plugin_probe_v1(void);
namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template <class F> void reject(F f, const std::string& message) {
    try {
        f();
    } catch (const std::exception& e) {
        if (std::string(e.what()).find(message) != std::string::npos) return;
        throw;
    }
    throw std::runtime_error("expected rejection: " + message);
}
Program program() {
    Program p;
    p.files = {"plugins.rook"};
    p.entry = 0;
    p.externals.push_back({"$plugin.probe.answer", "Int", 1, {{"Int", "x"}}, {}, {}});
    p.functions.push_back({"main",
                           "Int",
                           0,
                           {{"Int", "x"}},
                           {{Op::Int, {}, 0, -1, -1, 41, {}},
                            {Op::External, {}, 0, -1, -1, 0, {0}},
                            {Op::Return, {}, 0, -1, -1, 0, {}}},
                           {}});
    return p;
}
void linkage(const char* path) {
    auto p = program();
    std::stringstream bytes;
    save(p, bytes);
    auto roundtrip = load(bytes);
    check(roundtrip.inputVersion == bytecodeVersion, "RBC version");
    reject([&] { VM(p).run(); }, "missing plugin export");
    Options linked;
    linked.plugins.push_back({"probe", "1.0.0", {}, rook_plugin_probe_v1});
    Options dynamic;
    dynamic.plugins.push_back({"probe", "1.0.0", fs::absolute(path)});
    reject([&] { VM(roundtrip, dynamic).run(); }, "--trust-plugins");
    dynamic.trustPlugins = true;
    for (auto options : {linked, dynamic}) {
        for (int i = 0; i < 8; ++i) {
            VM a(roundtrip, options), b(roundtrip, options);
            check(a.run() == 42 && b.run() == 42 && a.run() == 42, "state leaked across runs");
        }
        options.plugins.front().version = "1.2.0";
        reject([&] { VM(p, options).run(); }, "identity mismatch");
    }
    p.externals[0].result = "Float";
    p.functions[0].regs.push_back({"Float", "y"});
    p.functions[0].code[1].a = 1;
    reject([&] { VM(p, linked).run(); }, "signature mismatch");
    p = program();
    p.externals.push_back(p.externals.front());
    reject([&] { verify(p); }, "duplicate");
    p = program();
    p.externals[0].regs[0].type = "[Int]";
    reject([&] { verify(p); }, "unsupported plugin parameter");
    p = program();
    p.externals[0].name = "$plugin.x.#";
    reject([&] { verify(p); }, "invalid plugin name");
}
void embedding(const char* path, const char* bytecode) {
    std::ostringstream output;
    save(program(), output);
    auto bytes = output.str();
    {
        std::ofstream out(bytecode, std::ios::binary);
        out << bytes;
        check(bool(out), "failed to write embedding test input");
    }
    CvPluginSourceV1 source{"probe", "1.0.0", nullptr, rook_plugin_probe_v1};
    CvPluginsV1 plugins{sizeof(CvPluginsV1), 0, 1, &source};
    CvHost host{};
    int status = -1;
    char error[256];
    auto run = [&] {
        return cv_run_bytes_with_plugins(bytes.data(), bytes.size(), &host, &plugins, &status,
                                         error, sizeof(error));
    };
    check(!run() && status == 42 && !*error, "C host static registration");
    --plugins.struct_size;
    check(run() && !status && std::strstr(error, "host plugin table"), "short C host table");
    ++plugins.struct_size;
    source.entry = nullptr;
    // Wine exposes the cross-build path as /tmp/..., which MinGW does not treat
    // as absolute. The host API requires an absolute library path.
    auto library = fs::absolute(path).string();
    source.library = library.c_str();
    check(run() && !status && std::strstr(error, "--trust-plugins"), "C host trust");
    plugins.trust_libraries = 1;
    check(!run() && status == 42 && !*error, "C host dynamic registration");
    check(!cv_run_file_with_plugins(bytecode, &host, &plugins, &status, error, sizeof(error)) &&
              status == 42 && !*error,
          "C host file registration");
    source.name = nullptr;
    check(run() && !status && std::strstr(error, "identity"), "C host missing identity");
    source.name = "probe";
    source.library = "relative";
    check(run() && !status && std::strstr(error, "absolute"), "C host implicit library search");
    source.library = library.c_str();
    source.entry = rook_plugin_probe_v1;
    check(run() && !status && std::strstr(error, "one static or dynamic"), "ambiguous source");
    fs::remove(bytecode);
}
std::string history;
uint64_t last = 0;
int freed = 0;
bool wrongThreadRejected = false;
using Value = RookPluginValueV1;
using Error = RookPluginErrorV1;
using Host = RookPluginHostV1;
int32_t create(const Host* host, void** state, Error*) {
    *state = const_cast<Host*>(host);
    history += "A";
    return 0;
}
void destroy(void*) {
    history += "a";
}
int32_t fail(const Host* host, void** state, Error* error) {
    *state = const_cast<Host*>(host);
    history += "B";
    std::strcpy(error->message, "create failed");
    return 1;
}
void rollback(void*) {
    history += "b";
}
void release(void* data) {
    delete static_cast<int*>(data);
    ++freed;
}
int32_t allocate(void* state, const Value* args, uint32_t n, Value* out, Error*) {
    auto& host = *static_cast<Host*>(state);
    out->tag = ROOK_PLUGIN_HANDLE;
    auto* resource = new int(42);
    last = host.own(host.context, n ? "Child" : "Thing", resource, release,
                    n ? args[0].value.handle : 0);
    if (!last) {
        delete resource;
        return 2;
    }
    out->value.handle = last;
    return 0;
}
int32_t stale(void*, const Value*, uint32_t, Value* out, Error*) {
    out->tag = ROOK_PLUGIN_HANDLE;
    out->value.handle = last;
    return 0;
}
int32_t closeResource(void* state, const Value* args, uint32_t, Value* out, Error*) {
    auto& h = *static_cast<Host*>(state);
    auto key = args[0].value.handle;
    check(!h.get(h.context, key, "Wrong"), "bad get accepted");
    std::thread t([&] {
        wrongThreadRejected = !h.get(h.context, key, "Thing") && h.close(h.context, key) == -1;
    });
    t.join();
    out->tag = ROOK_PLUGIN_INT;
    out->value.integer = h.close(h.context, key);
    return 0;
}
int32_t orphan(void* state, const Value* args, uint32_t n, Value* out, Error*) {
    allocate(state, args, n, out, nullptr);
    return -3;
}
int32_t throws(void*, const Value*, uint32_t, Value*, Error*) {
    throw 1;
}
int32_t badString(void*, const Value*, uint32_t, Value* out, Error*) {
    out->tag = ROOK_PLUGIN_STRING;
    out->value.slice = {nullptr, 1};
    return 0;
}
int32_t echo(void*, const Value* args, uint32_t, Value* out, Error*) {
    *out = args[0];
    return 0;
}
RookPluginFunctionV1 functions[] = {
    ROOK_PLUGIN_FUNCTION("make", "Handle<life.Thing>()", allocate),
    ROOK_PLUGIN_FUNCTION("child", "Handle<life.Child>(Handle<life.Thing>)", allocate),
    ROOK_PLUGIN_FUNCTION("close", "Int(Handle<life.Thing>)", closeResource),
    ROOK_PLUGIN_FUNCTION("stale", "Handle<life.Thing>()", stale),
    ROOK_PLUGIN_FUNCTION("orphan", "Handle<life.Thing>()", orphan),
    ROOK_PLUGIN_FUNCTION("throws", "Void()", throws),
    ROOK_PLUGIN_FUNCTION("bad", "String()", badString),
    ROOK_PLUGIN_FUNCTION("echo", "String(String)", echo)};
RookPluginDescriptorV1 desc{ROOK_PLUGIN_HEADER,
                            "life",
                            "1.0.0",
                            uint32_t(std::size(functions)),
                            functions,
                            create,
                            destroy,
                            0,
                            nullptr};
RookPluginDependencyV1 dep{"life", "1.0.0"};
RookPluginDescriptorV1 other{ROOK_PLUGIN_HEADER, "before", "1.0.0", 1, functions + 5, fail,
                             rollback,           1,        &dep};
const RookPluginDescriptorV1* primary() {
    return &desc;
}
const RookPluginDescriptorV1* secondary() {
    return &other;
}
void lifecycle() {
    CvContext ctx;
    cv_plugin_static(&ctx, "life", "1.0.0", primary);
    auto start = [&] { detail::startPlugins(ctx); };
    desc.abi_major++;
    reject(start, "unsupported plugin ABI");
    desc.abi_major--;
    desc.abi_minor++;
    reject(start, "unsupported plugin ABI");
    desc.abi_minor--;
    --desc.struct_size;
    reject(start, "descriptor size");
    ++desc.struct_size;
    functions[1].name = "make";
    reject(start, "duplicate plugin export");
    functions[1].name = "child";
    functions[1].signature = "Void(Int,)";
    reject(start, "invalid plugin signature");
    functions[1].signature = "Handle<life.Child>(Handle<life.Thing>)";
    ctx.options.plugins.push_back(ctx.options.plugins.front());
    reject(start, "duplicate plugin identity");
    ctx.options.plugins.pop_back();
    cv_plugin_static(&ctx, "before", "1.0.0", secondary);
    RookPluginDependencyV1 loop{"before", "1.0.0"};
    desc.dependencies = &loop;
    desc.dependency_count = 1;
    reject(start, "cycle");
    desc.dependency_count = 0;
    dep.version = "2.0.0";
    reject(start, "requires plugin");
    dep.version = "1.0.0";
    check(history.empty(), "initialization before validation");
    reject(start, "create failed");
    check(history == "ABba" && !ctx.plugins && ctx.bindings.empty(), "partial rollback order");
    ctx.options.plugins.pop_back();
    for (auto& f : functions)
        cv_plugin_require(&ctx, ("$plugin.life." + std::string(f.name)).c_str(), f.signature);
    start();
    // The runtime keeps the binding of each index.
    std::map<std::string, int> names;
    auto slot = [&](const std::string& name) {
        return names.emplace(name, int(names.size())).first->second;
    };
    auto call = [&](const char* name, CvTag type, const CvValue* value = nullptr) {
        return cv_external(&ctx, slot(name), ("$plugin.life." + std::string(name)).c_str(), type, value,
                           value ? 1 : 0);
    };
    reject([&] { call("throws", CV_VOID); }, "threw across");
    reject([&] { call("bad", CV_STRING); }, "invalid or oversized");
    ctx.inNative = true;
    reject([&] { call("make", CV_HANDLE); }, "cannot reenter");
    ctx.inNative = false;
    reject([&] { call("orphan", CV_HANDLE); }, "status -3");
    check(freed == 1 && !ctx.inNative, "callback rollback");
    auto text = detail::stringValue(&ctx, std::string("A\0B", 3));
    ctx.heap.threshold = 0;
    check(display(ctx, call("echo", CV_STRING, &text)) == std::string("A\0B", 3), "embedded NUL");
    auto first = call("make", CV_HANDLE);
    ctx.heap.threshold = 0;
    check(call("close", CV_INT, &first).i == 0 && wrongThreadRejected,
          "resource close/thread affinity");
    reject([&] { call("close", CV_INT, &first); }, "closed");
    reject([&] { call("stale", CV_HANDLE); }, "stale");
    auto parent = call("make", CV_HANDLE);
    CvContext foreign;
    foreign.options = ctx.options;
    foreign.pluginRequirements = ctx.pluginRequirements;
    detail::startPlugins(foreign);
    reject([&] { cv_external(&foreign, slot("stale"), "$plugin.life.stale", CV_HANDLE, nullptr, 0); }, "foreign");
    reject([&] { cv_external(&foreign, slot("close"), "$plugin.life.close", CV_INT, &parent, 1); }, "foreign");
    detail::stopPlugins(foreign);
    auto child = call("child", CV_HANDLE, &parent);
    reject([&] { call("close", CV_INT, &child); }, "wrong-type");
    check(call("close", CV_INT, &parent).i == -2, "parent with live child");
    ctx.collect(&child, 1);
    check(freed == 2, "child keeps parent alive");
    ctx.collect();
    ctx.collect();
    check(freed == 4, "GC release exactly once");
    call("make", CV_HANDLE);
    detail::stopPlugins(ctx);
    check(freed == 5 && ctx.bindings.empty(), "shutdown release");
    start();
    for (int i = 0; i < 1024; ++i)
        call("make", CV_HANDLE);
    check(freed > 750 && ctx.heap.size() <= 256, "plugin-only loop must still trigger GC");
    detail::stopPlugins(ctx);
    check(freed == 1029, "collection with repeated heap cell reuse");
    auto p = program();
    p.externals = {{"$plugin.life.make", "Handle<life.Thing>", 0, {}, {}, {}},
                   {"$plugin.life.throws", "Void", 0, {}, {}, {}}};
    p.functions.front().regs.push_back({"Handle<life.Thing>", "live"});
    p.functions.front().code = {{Op::External, {}, 1, -1, -1, 0, {}},
                                {Op::External, {}, -1, -1, -1, 1, {}},
                                {Op::Int, {}, 0, -1, -1, 0, {}},
                                {Op::Return, {}, 0, -1, -1, 0, {}}};
    VM failed(p, ctx.options);
    reject([&] { failed.run(); }, "threw across");
    check(freed == 1030 && !failed.context().plugins, "runtime failure must release before return");
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc != 3) return 2;
        linkage(argv[1]);
        embedding(argv[1], argv[2]);
        lifecycle();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
