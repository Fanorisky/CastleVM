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
    CvValue root = cv_void();
    std::vector<std::unique_ptr<HeapObject>> objects;
    std::vector<std::pair<HeapObject*, std::shared_ptr<Channel>>> channels;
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
    std::unordered_map<const HeapObject*, HeapObject*> copies;
    std::vector<std::pair<const HeapObject*, HeapObject*>> work;
    auto copy = [&](CvValue v) {
        if (!managed(v.tag)) return v;
        if (v.tag == CV_HANDLE)
            throw std::runtime_error("a native plugin handle cannot move to another thread");
        auto* source = &object(v);
        auto [entry, added] = copies.try_emplace(source);
        if (added) {
            if (ctx.threads) {
                if (ctx.threads->jobs.contains(source))
                    throw std::runtime_error("a worker handle cannot move to another thread");
                if (auto it = ctx.threads->channels.find(source);
                    it != ctx.threads->channels.end())
                    parcel.channels.emplace_back(nullptr, it->second);
            }
            if (v.tag == CV_OBJECT && !source->values.empty() && source->values[0].tag == CV_INT &&
                source->values[0].i > 0 &&
                std::string_view(ctx.module.classes[source->cls].name).starts_with("$frame"))
                throw std::runtime_error("a suspended task or coroutine cannot move to another thread");
            auto& target = parcel.objects.emplace_back(std::make_unique<HeapObject>());
            if (ctx.threads && ctx.threads->channels.contains(source))
                parcel.channels.back().first = target.get();
            entry->second = target.get();
            work.emplace_back(source, target.get());
        }
        v.obj = entry->second;
        return v;
    };
    parcel.root = copy(root);
    while (!work.empty()) {
        auto [source, target] = work.back();
        work.pop_back();
        target->cls = source->cls;
        target->text = source->text;
        target->bytes = source->bytes;
        target->values.reserve(source->values.size());
        for (auto v : source->values) target->values.push_back(copy(v));
    }
    return parcel;
}
// The caller must store the result in a reachable place before the next allocation.
CvValue adopt(CvContext& ctx, Parcel parcel) {
    auto& channels = threads(ctx).channels;
    ctx.heap.reserve(ctx.heap.size() + parcel.objects.size());
    for (auto& [handle, channel] : parcel.channels) channels.emplace(handle, std::move(channel));
    for (auto& object : parcel.objects) ctx.heap.push_back(std::move(object));
    return parcel.root;
}
static_assert(sizeof(std::atomic<int>) == sizeof(int) && std::atomic<int>::is_always_lock_free);
constexpr int running = 0;
thread_local const int* stopFlag = &running;
struct NativeWorker final : Worker {
    CvContext ctx;
    const CvCode* code;
    NativeWorker(const CvModule& module, const CvCode* table, const Options& options)
        : code(table) {
        ctx.module = module;
        ctx.options = options;
    }
    CvContext& context() override { return ctx; }
    void call(int function, const CvValue* args) override {
        const auto previous =
            std::exchange(stopFlag, reinterpret_cast<const int*>(ctx.stopping));
        struct Restore {
            const int* flag;
            ~Restore() { stopFlag = flag; }
        } restore{previous};
        code[function](&ctx, args);
    }
};
void execute(Job& job, Parcel& outcome) {
    auto worker = std::move(job.worker);
    auto& ctx = worker->context();
    try {
        ctx.pinned = adopt(ctx, std::move(job.input));
        worker->call(job.function, &ctx.pinned);
        outcome = pack(ctx, item(ctx.pinned, 0));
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
    job->function = ctx->module.classes[self->cls].methods[0];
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
    item(handle, 0) = adopt(*ctx, std::move(job->outcome));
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
    if (instance(message.root)->cls != target->cls)
        throw std::runtime_error("unexpected message type");
    target->values = object(adopt(*ctx, std::move(message))).values;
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
    std::erase_if(own.channels, [](const auto& entry) { return !entry.first->marked; });
    std::erase_if(own.jobs, [&](auto& entry) {
        if (entry.first->marked) return false;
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

const int* cv_stop_flag() {
    return rook::detail::stopFlag;
}
void cv_stop() {
    rook::detail::throwStopped();
}
void cv_threads(CvContext* ctx, const CvCode* checked, const CvCode* optimized) {
    // The checked code counts instructions for a limit.
    const auto* code = ctx->options.limit ? checked : optimized;
    ctx->makeWorker = [module = ctx->module, code](const rook::Options& options) {
        return std::make_unique<rook::detail::NativeWorker>(module, code, options);
    };
}
