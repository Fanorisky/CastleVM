#include "threads.hpp"
#include "network.hpp"
#include "values.hpp"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <thread>
#include <utility>
#ifdef __EMSCRIPTEN__
#include "browser.hpp"
#endif
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
#define CASTLE_THREADS 1
#include <pthread.h>
#else
#define CASTLE_THREADS 0
#endif

// Contexts never share managed values. A value crosses threads as a detached copy of
// everything it reaches, which the receiving context then adopts into its own heap.
namespace rook {
namespace {
struct Channel;
struct Parcel {
    // References between copies are indices, stored one higher so that zero is null.
    struct Item {
        CvHeader head{};
        std::string text;
        std::vector<uint8_t> bytes; // Byte data, or the elements of a numeric array.
        std::vector<CvSlot> slots;
    };
    CvTag tag = CV_VOID;
    std::vector<Item> items;
    std::vector<std::pair<size_t, std::shared_ptr<Channel>>> channels;
};
struct Channel {
    std::deque<Parcel> items;
    bool closed = false;
};
// Shared by a program and all of its workers. The mutex guards channels and job results.
struct Hub {
    std::mutex mutex;
    std::condition_variable changed;
    uint64_t events = 0;
    size_t active = 0, prune = 64;
    std::vector<std::weak_ptr<Channel>> channels;
    void notify() {
        ++events;
        changed.notify_all();
    }
};
constexpr size_t maxWorkers = 256;
#if CASTLE_THREADS
constexpr size_t stackSize = 8 * 1024 * 1024;
#endif

struct Job {
    std::shared_ptr<Hub> hub;
    std::unique_ptr<Worker> worker;
    int function = -1;
    Parcel input;
    std::atomic<int> stop = 0;
    // Guarded by the hub until finished is set.
    bool finished = false, failed = false;
    std::string error;
    Parcel outcome;
#if CASTLE_THREADS
    pthread_t thread{};
#endif
    void run() noexcept;
    void join() {
#if CASTLE_THREADS
        pthread_join(thread, nullptr);
#endif
    }
};
} // namespace

struct Threads {
    std::shared_ptr<Hub> hub = std::make_shared<Hub>();
    bool root = true;
    std::unordered_map<HeapObject*, std::unique_ptr<Job>> jobs;
    std::unordered_map<HeapObject*, std::shared_ptr<Channel>> channels;
    // Workers whose handle was collected still run until this context ends.
    std::vector<std::unique_ptr<Job>> detached;
    uint64_t seen = 0, started = 0;
    bool armed = false;

    void reap() {
        std::erase_if(detached, [&](auto& job) {
            {
                std::lock_guard lock(hub->mutex);
                if (!job->finished) return false;
            }
            job->join();
            return true;
        });
    }
    ~Threads() {
        {
            std::lock_guard lock(hub->mutex);
            for (auto& [handle, job] : jobs) job->stop = 1;
            for (auto& job : detached) job->stop = 1;
            hub->notify();
        }
        for (auto& [handle, job] : jobs) job->join();
        for (auto& job : detached) job->join();
        if (!root) return;
        // Queued messages can refer to their own channel.
        std::deque<Parcel> garbage;
        for (auto& weak : hub->channels)
            if (auto channel = weak.lock())
                for (auto& item : std::exchange(channel->items, {}))
                    garbage.push_back(std::move(item));
    }
};

namespace detail {
namespace {
Threads& threads(CvContext& ctx) {
    if (!ctx.threads) ctx.threads = std::make_shared<Threads>();
    return *ctx.threads;
}
HeapObject* instance(CvValue v) {
    if (v.tag != CV_OBJECT) throw std::runtime_error("expected an object");
    return &object(v);
}
Parcel pack(CvContext& ctx, CvValue root) {
    Parcel parcel;
    std::unordered_map<const HeapObject*, size_t> copies;
    std::vector<std::pair<HeapObject*, size_t>> work;
    auto copy = [&](CvSlot value, int tag) {
        if (!managed(tag) || !value.obj) return value;
        if (tag == CV_HANDLE)
            throw std::runtime_error("a native plugin handle cannot move to another thread");
        auto* source = static_cast<HeapObject*>(value.obj);
        auto [entry, added] = copies.try_emplace(source, parcel.items.size());
        if (added) {
            if (ctx.threads) {
                if (ctx.threads->jobs.contains(source))
                    throw std::runtime_error("a worker handle cannot move to another thread");
                if (auto it = ctx.threads->channels.find(source);
                    it != ctx.threads->channels.end())
                    parcel.channels.emplace_back(entry->second, it->second);
            }
            if (tag == CV_OBJECT) {
                const auto& cls = ctx.module.classes[source->head.cls];
                if (cls.count && cls.fields[0] == CV_INT && fields(source)[0].i > 0 &&
                    std::string_view(cls.name).starts_with("$frame"))
                    throw std::runtime_error(
                        "a suspended task or coroutine cannot move to another thread");
            }
            parcel.items.emplace_back();
            work.emplace_back(source, entry->second);
        }
        CvSlot reference;
        reference.i = int64_t(entry->second) + 1;
        return reference;
    };
    parcel.tag = root.tag;
    copy(slot(root), root.tag);
    while (!work.empty()) {
        auto [source, index] = work.back();
        work.pop_back();
        Parcel::Item item;
        item.head = source->head;
        switch (source->head.kind) {
        case CV_TEXT_CELL:
            item.text = static_cast<TextCell*>(source)->text;
            break;
        case CV_BYTES_CELL:
            item.bytes = static_cast<BytesCell*>(source)->bytes;
            break;
        case CV_ARRAY_CELL: {
            const auto& array = *reinterpret_cast<CvArray*>(source);
            const size_t count = size_t(array.length);
            if (managed(array.head.elem)) {
                item.slots.reserve(count);
                for (size_t i = 0; i < count; ++i)
                    item.slots.push_back(
                        copy(static_cast<CvSlot*>(array.data)[i], array.head.elem));
            } else if (count) {
                auto* data = static_cast<uint8_t*>(array.data);
                item.bytes.assign(data, data + count * elementSize(array.head.elem));
            }
            break;
        }
        default: {
            const auto& cls = ctx.module.classes[source->head.cls];
            item.slots.reserve(size_t(cls.count));
            for (int i = 0; i < cls.count; ++i)
                item.slots.push_back(copy(fields(source)[i], cls.fields[i]));
        }
        }
        parcel.items[index] = std::move(item);
    }
    return parcel;
}
// The caller must store the result in a reachable place before the next allocation.
CvValue adopt(CvContext& ctx, Parcel parcel) {
    auto& channels = threads(ctx).channels;
    std::vector<HeapObject*> cells;
    cells.reserve(parcel.items.size());
    // Taking cells from the heap directly never collects.
    for (auto& item : parcel.items) {
        void* memory;
        switch (item.head.kind) {
        case CV_TEXT_CELL:
            ctx.heap.charge(item.text.size());
            memory = new (ctx.heap.take(sizeof(TextCell), true))
                TextCell{{{CV_TEXT_CELL, 0, 0, 0, 0}}, std::move(item.text)};
            break;
        case CV_BYTES_CELL:
            ctx.heap.charge(item.bytes.size());
            memory = new (ctx.heap.take(sizeof(BytesCell), true))
                BytesCell{{{CV_BYTES_CELL, 0, 0, 0, 0}}, std::move(item.bytes)};
            break;
        case CV_ARRAY_CELL: {
            const int tag = item.head.elem;
            const size_t bytes =
                managed(tag) ? item.slots.size() * sizeof(CvSlot) : item.bytes.size();
            void* data = bytes ? ctx.heap.takeBuffer(bytes, tag) : nullptr;
            if (bytes && !managed(tag)) std::copy_n(item.bytes.data(), bytes, static_cast<uint8_t*>(data));
            const auto count = CvLength(bytes / elementSize(tag));
            memory = ctx.heap.take(sizeof(CvArray));
            *static_cast<CvArray*>(memory) = {
                {CV_ARRAY_CELL, 0, uint8_t(tag), 0, 0}, count, data, count};
            break;
        }
        default: {
            const auto& cls = ctx.module.classes[item.head.cls];
            memory = ctx.heap.take(sizeof(CvHeader) +
                                   size_t(std::max(cls.reserve, 1)) * sizeof(CvSlot));
            static_cast<HeapObject*>(memory)->head = {CV_OBJECT_CELL, 0, 0, 0, item.head.cls};
        }
        }
        cells.push_back(static_cast<HeapObject*>(memory));
    }
    auto fix = [&](CvSlot value, int tag) {
        if (managed(tag) && value.i) value.obj = cells[size_t(value.i - 1)];
        return value;
    };
    for (size_t i = 0; i < cells.size(); ++i) {
        const auto& slots = parcel.items[i].slots;
        if (cells[i]->head.kind == CV_ARRAY_CELL) {
            const auto& array = *reinterpret_cast<CvArray*>(cells[i]);
            for (size_t j = 0; j < slots.size(); ++j)
                static_cast<CvSlot*>(array.data)[j] = fix(slots[j], array.head.elem);
        } else if (cells[i]->head.kind == CV_OBJECT_CELL) {
            const auto* tags = ctx.module.classes[cells[i]->head.cls].fields;
            for (size_t j = 0; j < slots.size(); ++j) fields(cells[i])[j] = fix(slots[j], tags[j]);
        }
    }
    for (auto& [index, channel] : parcel.channels)
        channels.emplace(cells[index], std::move(channel));
    CvValue root;
    root.tag = parcel.tag;
    root.obj = cells.at(0);
    return root;
}
static_assert(sizeof(std::atomic<int>) == sizeof(int) && std::atomic<int>::is_always_lock_free);
struct NativeWorker final : Worker {
    CvContext ctx;
    const CvModule module;
    const CvEntry* code;
    std::vector<CvText> strings;
    NativeWorker(const CvModule& module, std::vector<CvText> strings, const CvEntry* table,
                 const Options& options)
        : module(module), code(table), strings(std::move(strings)) {
        ctx.options = options;
        ctx.load(this->module, this->strings.data(), this->strings.size());
    }
    CvContext& context() override { return ctx; }
    void call(int function, CvValue self) override {
        ctx.enterThread();
        code[function](&ctx, ctx.calls.get(), self.obj);
    }
};
void execute(Job& job, Parcel& outcome) {
    auto worker = std::move(job.worker);
    auto& ctx = worker->context();
    try {
        ctx.pinned = adopt(ctx, std::move(job.input));
        worker->call(job.function, ctx.pinned);
        outcome = pack(ctx, field(ctx.pinned, 0));
    } catch (const std::exception& error) {
        throw std::runtime_error(error.what() + ctx.trace());
    }
}
void wait(CvContext& ctx, Threads& own, std::unique_lock<std::mutex>& lock) {
    checkStopped(ctx);
    if (own.root && !own.hub->active)
        throw std::runtime_error("waiting forever: no worker is running to continue this thread");
#if CASTLE_THREADS
    own.hub->changed.wait(lock);
    checkStopped(ctx);
#else
    (void)lock;
    throw std::runtime_error("a worker cannot block on this platform, which has no threads");
#endif
}
void pending(CvContext& ctx, Threads& own) {
    if (!own.armed) own.seen = own.hub->events;
    own.armed = ctx.waitingForIO = true;
}
CvValue start(CvContext* ctx, CvValue handle) {
    auto* self = instance(handle);
    auto& own = threads(*ctx);
    auto& hub = *own.hub;
    if (own.jobs.contains(self)) throw std::runtime_error("worker already started");
    if (!ctx->makeWorker) throw std::runtime_error("this host does not support worker threads");
    own.reap();
    auto job = std::make_unique<Job>();
    job->hub = own.hub;
    job->function = ctx->module.classes[self->head.cls].methods[0];
    job->input = pack(*ctx, handle);
    Options options = ctx->options;
    options.debug = options.profile = false;
    options.screenshot.clear();
    options.plugins.clear();
    job->worker = ctx->makeWorker(options);
    auto& child = job->worker->context();
    child.threads = std::make_shared<Threads>();
    child.threads->hub = own.hub;
    child.threads->root = false;
    child.makeWorker = ctx->makeWorker;
    child.stopping = &job->stop;
    child.stop = reinterpret_cast<const int*>(&job->stop);
    // Give each worker its own reproducible random sequence.
    child.rng = ctx->rng ^ (0x9e3779b97f4a7c15ULL * ++own.started);
    {
        std::lock_guard lock(hub.mutex);
        if (hub.active >= maxWorkers)
            return resultArray(ctx, false, "more than " + std::to_string(maxWorkers) +
                                               " workers are running");
        ++hub.active;
    }
    auto* active = job.get();
    own.jobs.emplace(self, std::move(job));
#if CASTLE_THREADS
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if (!error) {
        pthread_attr_setstacksize(&attributes, stackSize);
        error = pthread_create(
            &active->thread, &attributes,
            [](void* job) -> void* {
                static_cast<Job*>(job)->run();
                return nullptr;
            },
            active);
        pthread_attr_destroy(&attributes);
    }
    if (error) {
        own.jobs.erase(self);
        std::lock_guard lock(hub.mutex);
        --hub.active;
        return resultArray(ctx, false, "cannot start a worker thread");
    }
#else
    active->run();
#endif
    ++ctx->metrics.workers;
    return resultArray(ctx, true, "");
}
CvValue poll(CvContext* ctx, CvValue handle, bool block) {
    auto* self = instance(handle);
    auto& own = threads(*ctx);
    auto found = own.jobs.find(self);
    if (found == own.jobs.end()) throw std::runtime_error("unknown worker");
    {
        std::unique_lock lock(own.hub->mutex);
        while (!found->second->finished) {
            if (!block) {
                pending(*ctx, own);
                lock.unlock();
                return stringArray(ctx, std::array<std::string, 1>{"pending"});
            }
            wait(*ctx, own, lock);
        }
    }
    auto job = std::move(found->second);
    own.jobs.erase(found);
    job->join();
    if (job->failed) return resultArray(ctx, false, std::move(job->error));
    const auto outcome = adopt(*ctx, std::move(job->outcome));
    setField(handle, 0, outcome);
    return resultArray(ctx, true, "");
}
std::shared_ptr<Channel> channel(CvContext* ctx, CvValue handle) {
    auto& channels = threads(*ctx).channels;
    auto found = channels.find(instance(handle));
    if (found == channels.end()) throw std::runtime_error("unknown channel");
    return found->second;
}
void open(CvContext* ctx, CvValue handle) {
    auto* self = instance(handle);
    auto& own = threads(*ctx);
    auto created = std::make_shared<Channel>();
    if (!own.channels.emplace(self, created).second)
        throw std::runtime_error("channel already open");
    auto& hub = *own.hub;
    std::lock_guard lock(hub.mutex);
    if (hub.channels.size() >= hub.prune) {
        std::erase_if(hub.channels, [](auto& weak) { return weak.expired(); });
        hub.prune = std::max(size_t(64), hub.channels.size() * 2);
    }
    hub.channels.push_back(created);
}
bool send(CvContext* ctx, CvValue handle, CvValue envelope) {
    instance(envelope);
    auto target = channel(ctx, handle);
    auto& hub = *threads(*ctx).hub;
    auto message = pack(*ctx, envelope);
    std::lock_guard lock(hub.mutex);
    if (target->closed) return false;
    target->items.push_back(std::move(message));
    hub.notify();
    ++ctx->metrics.messages;
    return true;
}
// Returns 1 with a message, 0 when nothing has arrived and -1 once closed and empty.
int receive(CvContext* ctx, CvValue handle, CvValue envelope, bool block) {
    auto* target = instance(envelope);
    auto source = channel(ctx, handle);
    auto& own = threads(*ctx);
    Parcel message;
    {
        std::unique_lock lock(own.hub->mutex);
        while (source->items.empty()) {
            if (source->closed) return -1;
            if (!block) {
                pending(*ctx, own);
                return 0;
            }
            wait(*ctx, own, lock);
        }
        message = std::move(source->items.front());
        source->items.pop_front();
    }
    // Equal classes guarantee equal field types.
    if (message.items.at(0).head.cls != target->head.cls)
        throw std::runtime_error("unexpected message type");
    auto* received = instance(adopt(*ctx, std::move(message)));
    std::copy_n(fields(received), ctx->module.classes[target->head.cls].count, fields(target));
    return 1;
}
} // namespace

void throwStopped() {
    throw std::runtime_error("worker stopped");
}
std::mutex& processLaunch() {
    static std::mutex mutex;
    return mutex;
}
void releaseThreads(CvContext* ctx) {
    auto& own = *ctx->threads;
    std::erase_if(own.channels, [&](const auto& entry) { return !ctx->heap.marked(entry.first); });
    std::erase_if(own.jobs, [&](auto& entry) {
        if (ctx->heap.marked(entry.first)) return false;
        own.detached.push_back(std::move(entry.second));
        return true;
    });
}
void stopThreads(CvContext& ctx) {
    ctx.threads.reset();
}
void waitForEvent(CvContext& ctx) {
    constexpr auto limit = std::chrono::milliseconds(1);
    if (!ctx.threads) {
#ifdef __EMSCRIPTEN__
        if (net::pausePage(1)) return;
#endif
        std::this_thread::sleep_for(limit);
        return;
    }
#if CASTLE_THREADS
    auto& own = *ctx.threads;
    std::unique_lock lock(own.hub->mutex);
    if (!own.armed) own.seen = own.hub->events;
    own.armed = false;
    own.hub->changed.wait_for(lock, limit, [&] {
        return own.hub->events != own.seen || (ctx.stopping && ctx.stopping->load());
    });
#endif
    checkStopped(ctx);
}
void sleepFor([[maybe_unused]] CvContext& ctx, int64_t milliseconds) {
#if CASTLE_THREADS
    if (ctx.stopping) {
        // Longer sleeps would overflow the clock.
        const auto duration =
            std::chrono::milliseconds(std::min<int64_t>(milliseconds, 1000LL * 3600 * 24 * 365));
        auto& hub = *ctx.threads->hub;
        std::unique_lock lock(hub.mutex);
        hub.changed.wait_for(lock, duration, [&] { return ctx.stopping->load() != 0; });
        checkStopped(ctx);
        return;
    }
#endif
#ifdef __EMSCRIPTEN__
    if (net::pausePage(int(std::clamp<int64_t>(milliseconds, 0, INT32_MAX)))) return;
#endif
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}
CvValue threadBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    switch (op) {
    case CV_StdThreadCores:
        return cv_int(CASTLE_THREADS ? std::max(1u, std::thread::hardware_concurrency()) : 1);
    case CV_StdThreadStart:
        return start(ctx, args[0]);
    case CV_StdThreadPoll:
        return poll(ctx, args[0], args[1].i != 0);
    case CV_StdThreadStop: {
        auto& own = threads(*ctx);
        if (auto job = own.jobs.find(instance(args[0])); job != own.jobs.end()) {
            std::lock_guard lock(own.hub->mutex);
            job->second->stop = 1;
            own.hub->notify();
        }
        return cv_void();
    }
    case CV_StdChannelOpen:
        open(ctx, args[0]);
        return cv_void();
    case CV_StdChannelSend:
        return cv_bool(send(ctx, args[0], args[1]));
    case CV_StdChannelReceive:
        return cv_int(receive(ctx, args[0], args[1], args[2].i != 0));
    case CV_StdChannelClose: {
        auto target = channel(ctx, args[0]);
        auto& hub = *threads(*ctx).hub;
        std::lock_guard lock(hub.mutex);
        target->closed = true;
        hub.notify();
        return cv_void();
    }
    default:
        throw std::logic_error("unknown thread builtin");
    }
}
} // namespace detail
void Job::run() noexcept {
    Parcel result;
    std::string message;
    bool broken = true;
    try {
        detail::execute(*this, result);
        broken = false;
    } catch (const std::exception& e) {
        message = e.what();
    } catch (...) {
    }
    std::lock_guard lock(hub->mutex);
    outcome = std::move(result);
    error = std::move(message);
    failed = broken;
    finished = true;
    --hub->active;
    hub->notify();
}
} // namespace rook

void cv_stop() {
    rook::detail::throwStopped();
}
void cv_threads(CvContext* ctx, const CvEntry* checked, const CvEntry* optimized) {
    // The checked code counts instructions for a limit.
    const auto* code = ctx->options.limit ? checked : optimized;
    std::vector<CvText> strings;
    for (auto* cell : ctx->constantTable) {
        const auto& text = static_cast<rook::TextCell*>(cell)->text;
        strings.push_back({text.data(), text.size()});
    }
    ctx->makeWorker = [module = ctx->module, strings, code](const rook::Options& options) {
        return std::make_unique<rook::detail::NativeWorker>(module, strings, code, options);
    };
}
