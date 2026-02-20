#include "plugin.hpp"
#include "json.hpp"
#include "rook/plugin_contract.hpp"
#include "values.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <set>
#include <thread>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
#include <dlfcn.h>
#endif

namespace rook {
namespace {
using namespace std::string_literals;

std::string text(const char* value, const char* field, size_t limit = 96) {
    if (!value || !*value) throw std::runtime_error("missing plugin "s + field);
    size_t size = 0;
    while (size <= limit && value[size])
        ++size;
    if (size > limit) throw std::runtime_error("oversized plugin "s + field);
    return {value, size};
}
std::string id(const char* value) {
    auto name = text(value, "identifier");
    if (!plugin::identifier(name)) throw std::runtime_error("invalid plugin identifier: " + name);
    return name;
}
std::string version(const char* s) {
    auto value = text(s, "version");
    auto rest = std::string_view(value);
    for (int i = 0; i < 3; ++i) {
        auto end = rest.find('.');
        auto part = rest.substr(0, end);
        if ((end == rest.npos) != (i == 2) || part.empty() || part.size() > 10 ||
            (part.size() > 1 && part.front() == '0') ||
            part.find_first_not_of("0123456789") != part.npos)
            throw std::runtime_error("invalid plugin version: " + value);
        if (end != rest.npos) rest.remove_prefix(end + 1);
    }
    return value;
}
std::string errorMessage(const RookPluginErrorV1& e, int32_t status) {
    const auto end = std::find(std::begin(e.message), std::end(e.message), '\0');
    std::string message(e.message, end);
    if (e.struct_size != sizeof(e) || end == std::end(e.message) || message.empty() ||
        !detail::validUtf8(message))
        return "status " + std::to_string(status);
    return message;
}
void dispose(RookPluginDestroyV1 fn, void* data) noexcept {
    if (fn) {
        try {
            fn(data);
        } catch (...) {
            std::fputs("plugin cleanup threw across the C ABI\n", stderr);
        }
    }
}
struct Library {
    void* handle = nullptr;
    ~Library() {
#if defined(_WIN32)
        if (handle) FreeLibrary(static_cast<HMODULE>(handle));
#elif !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
        if (handle) dlclose(handle);
#endif
    }
    static void validate(const fs::path& path) {
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
        (void)path;
        throw std::runtime_error("this target requires statically linked plugins");
#else
        if (!path.is_absolute() || !fs::is_regular_file(fs::symlink_status(path)) ||
            path.string().find('\0') != std::string::npos)
            throw std::runtime_error("expected an absolute regular plugin file: " + path.string());
#endif
    }
    RookPluginEntryV1 load(const fs::path& path) {
        validate(path);
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
        return nullptr;
#else
#if defined(_WIN32)
        auto absolute = fs::canonical(fs::absolute(path));
        handle = LoadLibraryExW(absolute.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!handle)
            throw std::runtime_error("cannot load plugin " + path.string() + ": Windows error " +
                                     std::to_string(GetLastError()));
        auto entry = GetProcAddress(static_cast<HMODULE>(handle), ROOK_PLUGIN_ENTRY_SYMBOL_V1);
        if (!entry)
            throw std::runtime_error("missing " ROOK_PLUGIN_ENTRY_SYMBOL_V1 " in " + path.string());
        return reinterpret_cast<RookPluginEntryV1>(reinterpret_cast<void*>(entry));
#else
        handle = dlopen(fs::canonical(path).c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle)
            throw std::runtime_error("cannot load plugin " + path.string() + ": " + dlerror());
        auto entry = dlsym(handle, ROOK_PLUGIN_ENTRY_SYMBOL_V1);
        if (!entry)
            throw std::runtime_error("missing " ROOK_PLUGIN_ENTRY_SYMBOL_V1 " in " + path.string());
        return reinterpret_cast<RookPluginEntryV1>(entry);
#endif
#endif
    }
};

struct Instance;
struct Export {
    Instance* owner;
    std::string name, signature, result;
    std::vector<std::string> params;
    RookPluginCallV1 call;
    Export(Instance* instance, const std::string& component, const RookPluginFunctionV1& fn)
        : owner(instance), name(std::string(plugin::prefix) + component + "." + id(fn.name)),
          signature(text(fn.signature, "signature", 16384)), call(fn.call) {
        std::string_view s = signature;
        auto open = s.find('(');
        result = s.substr(0, open);
        auto bad = [&] {
            throw std::runtime_error("invalid plugin signature " + name + ": " + signature);
        };
        if (!call || open == s.npos || !s.ends_with(')') ||
            (result != "Void" && !plugin::type(result, component)))
            bad();
        s.remove_prefix(open + 1);
        s.remove_suffix(1);
        if (s.ends_with(',')) bad();
        while (!s.empty()) {
            auto end = s.find(',');
            auto t = s.substr(0, end);
            if (!plugin::type(t, component) || params.size() >= ROOK_PLUGIN_MAX_ARGS) bad();
            params.emplace_back(t);
            if (end == s.npos) break;
            s.remove_prefix(end + 1);
        }
    }
    static CvValue invoke(CvContext*, const CvValue*, int, void*);
};

struct Resource {
    HeapObject* object;
    std::string type;
    void* data;
    RookPluginDestroyV1 release;
    uint64_t parent;
    size_t children = 0;
};
// Serial numbers are never reused, including when a GC cell or VM address is reused.
std::atomic<uint64_t> nextHandle{1};
struct Instance {
    CvContext& ctx;
    Library library;
    const RookPluginDescriptorV1* desc = nullptr;
    std::string name, revision;
    std::map<std::string, std::string> dependencies;
    void* state = nullptr;
    bool initialized = false, calling = false;
    const std::thread::id thread = std::this_thread::get_id();
    std::map<uint64_t, Resource> resources;
    std::unordered_map<HeapObject*, uint64_t> byObject;
    uint64_t pending = 0;
    RookPluginHostV1 host{sizeof(RookPluginHostV1),
                          ROOK_PLUGIN_ABI_MAJOR,
                          ROOK_PLUGIN_ABI_MINOR,
                          this,
                          own,
                          get,
                          close,
                          capability};

    explicit Instance(CvContext& ctx, const PluginSource& source) : ctx(ctx) {
        auto entry = source.entry ? source.entry : library.load(source.library);
        try {
            desc = entry();
        } catch (...) {
            throw std::runtime_error("plugin entry threw across the C ABI");
        }
        if (!desc || desc->struct_size < sizeof(*desc))
            throw std::runtime_error("invalid plugin descriptor size");
        if (desc->abi_major != ROOK_PLUGIN_ABI_MAJOR || desc->abi_minor > ROOK_PLUGIN_ABI_MINOR)
            throw std::runtime_error("unsupported plugin ABI (expected 1.0)");
        name = id(desc->name);
        revision = version(desc->version);
        if ((!source.name.empty() && source.name != name) ||
            (!source.version.empty() && source.version != revision))
            throw std::runtime_error("plugin identity mismatch: expected " + source.name + "@" +
                                     source.version + ", got " + name + "@" + revision);
        if (!desc->functions || !desc->function_count || desc->function_count > 1024 ||
            (desc->dependency_count && !desc->dependencies) || desc->dependency_count > 256 ||
            bool(desc->create) != bool(desc->destroy))
            throw std::runtime_error("invalid plugin table or lifecycle pair: " + name);
        for (uint32_t i = 0; i < desc->dependency_count; ++i) {
            auto& dependency = desc->dependencies[i];
            if (!dependencies.emplace(id(dependency.name), version(dependency.version)).second)
                throw std::runtime_error("duplicate plugin dependency in " + name);
        }
    }

    void start() {
        if (desc->create) {
            RookPluginErrorV1 error{};
            error.struct_size = sizeof(error);
            int32_t status;
            try {
                status = desc->create(&host, &state, &error);
            } catch (...) {
                throw std::runtime_error("plugin create threw across the C ABI: " + name);
            }
            if (status)
                throw std::runtime_error("plugin initialization failed for " + name + ": " +
                                         errorMessage(error, status));
        }
        initialized = true;
    }
    void stop() noexcept {
        while (!resources.empty())
            drop(resources.rbegin()->first);
        if (initialized || state) dispose(desc->destroy, state);
        initialized = false;
        state = nullptr;
    }
    ~Instance() { stop(); }

    bool active() const { return thread == std::this_thread::get_id() && calling; }
    static uint64_t ROOK_PLUGIN_CALL own(void* context, const char* type, void* data,
                                         RookPluginDestroyV1 release, uint64_t parent) noexcept {
        auto& self = *static_cast<Instance*>(context);
        try {
            if (!self.active() || self.pending || !release || !data ||
                self.resources.size() >= 65536)
                return 0;
            auto label = "Handle<" + self.name + "." + id(type) + ">";
            auto it = self.resources.find(parent);
            if (parent && it == self.resources.end()) return 0;
            uint64_t token = nextHandle.load();
            do {
                if (token == UINT64_MAX) return 0;
            } while (!nextHandle.compare_exchange_weak(token, token + 1));
            auto value = self.ctx.allocate(CV_HANDLE);
            auto* obj = static_cast<HeapObject*>(value.obj);
            if (parent) {
                CvValue ref{};
                ref.tag = CV_HANDLE;
                ref.obj = it->second.object;
                obj->values.push_back(ref);
            }
            self.resources.emplace(token, Resource{obj, std::move(label), data, release, parent});
            try {
                self.byObject.emplace(obj, token);
            } catch (...) {
                self.resources.erase(token);
                throw;
            }
            self.pending = token;
            if (parent) ++it->second.children;
            return token;
        } catch (...) {
            return 0;
        }
    }
    static void* ROOK_PLUGIN_CALL get(void* context, uint64_t token, const char* type) noexcept {
        auto& self = *static_cast<Instance*>(context);
        if (!self.active()) return nullptr;
        try {
            auto it = self.resources.find(token);
            if (it != self.resources.end() &&
                it->second.type == "Handle<" + self.name + "." + id(type) + ">")
                return it->second.data;
        } catch (...) {
        }
        return nullptr;
    }
    void drop(uint64_t token) noexcept {
        auto it = resources.find(token);
        if (it == resources.end()) return;
        auto& r = it->second;
        byObject.erase(r.object);
        r.object->values.clear();
        auto release = r.release;
        auto data = r.data;
        if (r.parent) --resources.find(r.parent)->second.children;
        resources.erase(it);
        bool previous = calling;
        calling = false;
        dispose(release, data);
        calling = previous;
    }
    static int32_t ROOK_PLUGIN_CALL close(void* context, uint64_t token) noexcept {
        auto& self = *static_cast<Instance*>(context);
        if (!self.active()) return -1;
        auto it = self.resources.find(token);
        if (it == self.resources.end()) return -1;
        if (it->second.children) return -2;
        self.drop(token);
        return 0;
    }
    static const void* ROOK_PLUGIN_CALL capability(void* context, const char* key,
                                                   uint32_t v) noexcept {
        auto& self = *static_cast<Instance*>(context);
        if (!self.active() || !self.ctx.platform || !key) return nullptr;
        try {
            return self.ctx.platform->capability(text(key, "capability"), v);
        } catch (...) {
            return nullptr;
        }
    }
};

RookPluginValueV1 encode(Instance& instance, CvValue v, const std::string& type) {
    RookPluginValueV1 out{};
    out.struct_size = sizeof(out);
    if (v.tag != tagFor(type)) throw std::runtime_error("plugin argument must be " + type);
    out.tag = uint32_t(v.tag);
    switch (v.tag) {
    case CV_INT:
        out.value.integer = v.i;
        break;
    case CV_FLOAT:
        out.value.floating = v.f;
        break;
    case CV_FLOAT32:
        out.value.floating32 = v.f32;
        break;
    case CV_BOOL:
        out.value.boolean = v.i != 0;
        break;
    case CV_STRING: {
        const auto& s = detail::object(v).text;
        if (s.size() > ROOK_PLUGIN_MAX_VALUE_BYTES || !detail::validUtf8(s))
            throw std::runtime_error("invalid or oversized UTF-8 plugin argument");
        out.value.slice = {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
        break;
    }
    case CV_BYTES: {
        const auto& bytes = detail::object(v).bytes;
        if (bytes.size() > ROOK_PLUGIN_MAX_VALUE_BYTES)
            throw std::runtime_error("oversized plugin argument");
        out.value.slice = {bytes.data(), bytes.size()};
        break;
    }
    case CV_HANDLE: {
        auto it = instance.byObject.find(static_cast<HeapObject*>(v.obj));
        if (it == instance.byObject.end() || instance.resources.at(it->second).type != type)
            throw std::runtime_error("closed, foreign or wrong-type plugin handle: " + type);
        out.value.handle = it->second;
        break;
    }
    default:
        throw std::runtime_error("invalid plugin argument");
    }
    return out;
}
CvValue decode(Instance& instance, const RookPluginValueV1& v, const std::string& type) {
    if (v.struct_size != sizeof(v) || v.tag != uint32_t(tagFor(type)))
        throw std::runtime_error("invalid plugin return type, expected " + type);
    switch (v.tag) {
    case ROOK_PLUGIN_VOID:
        return cv_void();
    case ROOK_PLUGIN_INT:
        return cv_int(v.value.integer);
    case ROOK_PLUGIN_FLOAT:
        return cv_float(v.value.floating);
    case ROOK_PLUGIN_FLOAT32:
        return cv_float32(v.value.floating32);
    case ROOK_PLUGIN_BOOL:
        if (v.value.boolean > 1) throw std::runtime_error("noncanonical plugin Bool");
        return cv_bool(int(v.value.boolean));
    case ROOK_PLUGIN_STRING:
    case ROOK_PLUGIN_BYTES: {
        auto [data, n] = v.value.slice;
        if (n > ROOK_PLUGIN_MAX_VALUE_BYTES || (n && !data))
            throw std::runtime_error("invalid or oversized plugin slice");
        if (v.tag == ROOK_PLUGIN_BYTES) return cv_bytes(&instance.ctx, size_t(n), data);
        std::string s;
        if (n) s.assign(reinterpret_cast<const char*>(data), size_t(n));
        if (!detail::validUtf8(s)) throw std::runtime_error("plugin returned invalid UTF-8");
        return detail::stringValue(&instance.ctx, std::move(s));
    }
    case ROOK_PLUGIN_HANDLE: {
        auto it = instance.resources.find(v.value.handle);
        if (it == instance.resources.end() || it->second.type != type)
            throw std::runtime_error("stale, foreign or wrong-type plugin result: " + type);
        CvValue handle{};
        handle.tag = CV_HANDLE;
        handle.obj = it->second.object;
        if (instance.pending == it->first) instance.pending = 0;
        return handle;
    }
    default:
        throw std::runtime_error("invalid plugin value");
    }
}
CvValue Export::invoke(CvContext* ctx, const CvValue* args, int count, void* user) {
    auto& fn = *static_cast<Export*>(user);
    auto& instance = *fn.owner;
    if (&instance.ctx != ctx || instance.thread != std::this_thread::get_id() ||
        !instance.initialized || instance.calling || size_t(count) != fn.params.size() ||
        (count && !args))
        throw std::runtime_error("invalid plugin call: " + fn.name);
    std::array<RookPluginValueV1, ROOK_PLUGIN_MAX_ARGS> values;
    for (int i = 0; i < count; ++i)
        values[i] = encode(instance, args[i], fn.params[i]);
    // A C host may pass a temporary outside the VM register file. Trace it
    // only after checking handle ownership and before calling the plugin.
    if (ctx->heap.size() >= ctx->threshold) ctx->collect(args, size_t(count));
    RookPluginValueV1 result{};
    result.struct_size = sizeof(result);
    RookPluginErrorV1 error{};
    error.struct_size = sizeof(error);
    struct Scope {
        Instance& plugin;
        ~Scope() {
            plugin.calling = false;
            if (plugin.pending) {
                plugin.drop(plugin.pending);
                plugin.pending = 0;
            }
        }
    } scope{instance};
    instance.calling = true;
    int32_t status;
    try {
        status = fn.call(instance.state, values.data(), uint32_t(count), &result, &error);
    } catch (...) {
        throw std::runtime_error("plugin callback threw across the C ABI: " + fn.name);
    }
    instance.calling = false;
    if (status) throw std::runtime_error(fn.name + ": " + errorMessage(error, status));
    return decode(instance, result, fn.result);
}
} // namespace

struct PluginRegistry {
    std::map<std::string, std::unique_ptr<Instance>> instances;
    std::map<std::string, Export> functions;
    std::vector<Instance*> order;

    void visit(Instance& item, std::set<Instance*>& visiting, std::set<Instance*>& done) {
        if (done.contains(&item)) return;
        if (!visiting.emplace(&item).second)
            throw std::runtime_error("plugin dependency cycle at " + item.name);
        for (const auto& [id, version] : item.dependencies) {
            auto it = instances.find(id);
            if (it == instances.end() || it->second->revision != version)
                throw std::runtime_error(item.name + " requires plugin " + id + "@" + version);
            visit(*it->second, visiting, done);
        }
        visiting.erase(&item);
        order.push_back(&item);
        done.emplace(&item);
    }
    ~PluginRegistry() {
        for (auto it = order.rbegin(); it != order.rend(); ++it)
            (*it)->stop();
    }
};

void detail::startPlugins(CvContext& ctx) {
    if (ctx.plugins) throw std::runtime_error("plugins already active");
    auto& sources = ctx.options.plugins;
    if (sources.empty() && ctx.pluginRequirements.empty()) return;
    if (sources.size() > 256) throw std::runtime_error("too many native plugins");
    for (auto& src : sources) {
        if (!src.entry && !ctx.options.trustPlugins)
            throw std::runtime_error("native library loading requires --trust-plugins");
        if (bool(src.entry) == !src.library.empty())
            throw std::runtime_error("expected one static or dynamic plugin source");
        if (!src.name.empty() && !plugin::identifier(src.name))
            throw std::runtime_error("invalid host plugin name");
        if (!src.version.empty() && version(src.version.c_str()) != src.version)
            throw std::runtime_error("invalid host plugin version");
        if (!src.entry) Library::validate(src.library);
    }
    auto plugins = std::make_shared<PluginRegistry>();
    for (auto& src : sources) {
        auto instance = std::make_unique<Instance>(ctx, src);
        auto& item = *instance;
        if (!plugins->instances.emplace(item.name, std::move(instance)).second)
            throw std::runtime_error("duplicate plugin identity");
        for (uint32_t i = 0; i < item.desc->function_count; ++i) {
            const auto& fn = item.desc->functions[i];
            if (fn.struct_size != sizeof(fn)) throw std::runtime_error("bad plugin function size");
            Export entry(&item, item.name, fn);
            if (!plugins->functions.emplace(entry.name, std::move(entry)).second)
                throw std::runtime_error("duplicate plugin export in " + item.name);
        }
    }
    std::set<Instance*> visiting, done;
    for (auto& [_, item] : plugins->instances)
        plugins->visit(*item, visiting, done);
    auto bindings = ctx.bindings;
    for (auto& [name, signature] : ctx.pluginRequirements) {
        auto it = plugins->functions.find(name);
        if (it == plugins->functions.end())
            throw std::runtime_error("missing plugin export " + name + " " + signature);
        if (it->second.signature != signature)
            throw std::runtime_error("plugin signature mismatch for " + name + ": expected " +
                                     signature + ", got " + it->second.signature);
        if (!bindings.emplace(name, Binding{Export::invoke, &it->second}).second)
            throw std::runtime_error("plugin binding already registered: " + name);
    }
    for (auto* item : plugins->order)
        item->start();
    ctx.bindings.swap(bindings);
    ctx.plugins = std::move(plugins);
}
void detail::collectPlugins(CvContext& ctx) {
    for (auto* item : ctx.plugins->order) {
        auto it = item->resources.end();
        while (it != item->resources.begin()) {
            --it;
            if (!it->second.object->marked) {
                auto key = it->first;
                ++it;
                item->drop(key);
            }
        }
    }
}
void detail::stopPlugins(CvContext& ctx) noexcept {
    if (!ctx.plugins) return;
    for (auto& [name, _] : ctx.pluginRequirements)
        ctx.bindings.erase(name);
    ctx.plugins.reset();
}
} // namespace rook

void cv_plugin_require(CvContext* ctx, const char* name, const char* signature) {
    if (!ctx->pluginRequirements.emplace(name, signature).second)
        throw std::runtime_error("duplicate plugin declaration: " + std::string(name));
}
void cv_plugin_static(CvContext* ctx, const char* name, const char* version,
                      RookPluginEntryV1 entry) {
    ctx->options.plugins.push_back({name, version, {}, entry});
}
