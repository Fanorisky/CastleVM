#include "network.hpp"
#include "rook/host.hpp"
#include "threads.hpp"
#include "values.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace rook {
struct ProcessState {
    HeapObject* owner = nullptr;
    pid_t child = -1;
    int stdoutRead = -1, stderrRead = -1;
    bool reaped = false;
    int status = 0;
    std::vector<uint8_t> output, diagnostics;

    ~ProcessState() {
        if (stdoutRead >= 0) (void)::close(stdoutRead);
        if (stderrRead >= 0) (void)::close(stderrRead);
        if (child < 0 || reaped) return;
        (void)::kill(child, SIGKILL);
        int ignored;
        while (::waitpid(child, &ignored, 0) < 0 && errno == EINTR) {
        }
    }
};

struct ProcessRegistry {
    std::unordered_map<std::string, std::unique_ptr<ProcessState>> running;
};
} // namespace rook

namespace rook::detail {
void releaseProcesses(CvContext* ctx, HeapObject* task) {
    if (ctx->processes)
        std::erase_if(ctx->processes->running, [&](const auto& entry) {
            const auto* owner = entry.second->owner;
            return task ? owner == task : owner && !owner->marked;
        });
}

namespace {
// Unique across threads, so a copied handle never names another process.
std::string nextProcess() {
    static std::atomic<uint64_t> next = 0;
    return std::to_string(++next);
}
std::string rawString(const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return {};
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

class FileDescriptor {
    int value_ = -1;

  public:
    FileDescriptor() = default;
    explicit FileDescriptor(int value) : value_(value) {}
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    ~FileDescriptor() { close(); }
    int get() const { return value_; }
    int release() { return std::exchange(value_, -1); }
    void close() {
        if (value_ >= 0) {
            (void)::close(value_);
            value_ = -1;
        }
    }
};

bool setNonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool drainPipe(FileDescriptor& fd, std::vector<uint8_t>& output) {
    uint8_t block[8192];
    for (;;) {
        ssize_t count = ::read(fd.get(), block, sizeof block);
        if (count > 0) {
            output.insert(output.end(), block, block + count);
            continue;
        }
        if (count == 0) {
            fd.close();
            return true;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
        return false;
    }
}

CvValue runProcess(CvContext* ctx, const CvValue* args) {
    const auto& executable = object(args[0]).text;
    if (executable.empty() || executable.find('\0') != executable.npos)
        return resultArray(ctx, false, "invalid executable path");

    const auto& arguments = object(args[1]).values;
    std::vector<std::string> storage;
    storage.reserve(arguments.size() + 1);
    storage.push_back(executable);
    for (auto argument : arguments) {
        if (argument.tag != CV_STRING)
            return resultArray(ctx, false, "process arguments must be strings");
        const auto& value = object(argument).text;
        if (value.find('\0') != value.npos)
            return resultArray(ctx, false, "process arguments cannot contain NUL");
        storage.push_back(value);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& argument : storage)
        argv.push_back(argument.data());
    argv.push_back(nullptr);

    std::unique_lock launching(processLaunch());
    int stdoutPipe[2], stderrPipe[2];
    if (::pipe(stdoutPipe) != 0)
        return resultArray(ctx, false,
                           "cannot create stdout pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stdoutRead(stdoutPipe[0]), stdoutWrite(stdoutPipe[1]);
    if (::pipe(stderrPipe) != 0)
        return resultArray(ctx, false,
                           "cannot create stderr pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stderrRead(stderrPipe[0]), stderrWrite(stderrPipe[1]);

    posix_spawn_file_actions_t actions;
    int error = ::posix_spawn_file_actions_init(&actions);
    if (error)
        return resultArray(ctx, false,
                           "cannot prepare process: " + std::string(std::strerror(error)));
    struct DestroyActions {
        posix_spawn_file_actions_t* actions;
        ~DestroyActions() { (void)::posix_spawn_file_actions_destroy(actions); }
    } destroy{&actions};
    error = ::posix_spawn_file_actions_adddup2(&actions, stdoutWrite.get(), STDOUT_FILENO);
    if (!error)
        error = ::posix_spawn_file_actions_adddup2(&actions, stderrWrite.get(), STDERR_FILENO);
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutWrite.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrWrite.get());
    if (error)
        return resultArray(ctx, false,
                           "cannot prepare process: " + std::string(std::strerror(error)));

    pid_t child;
    error = ::posix_spawnp(&child, executable.c_str(), &actions, nullptr, argv.data(),
                           host::environment());
    if (error)
        return resultArray(ctx, false, "cannot launch " + executable + ": " + std::strerror(error));
    stdoutWrite.close();
    stderrWrite.close();
    launching.unlock();
    if (!setNonblocking(stdoutRead.get()) || !setNonblocking(stderrRead.get())) {
        (void)::kill(child, SIGKILL);
        int ignored;
        (void)::waitpid(child, &ignored, 0);
        return resultArray(ctx, false, "cannot capture process output");
    }

    std::vector<uint8_t> output, diagnostics;
    while (stdoutRead.get() >= 0 || stderrRead.get() >= 0) {
        pollfd descriptors[2] = {{stdoutRead.get(), POLLIN | POLLHUP, 0},
                                 {stderrRead.get(), POLLIN | POLLHUP, 0}};
        int ready;
        do {
            ready = ::poll(descriptors, 2, -1);
        } while (ready < 0 && errno == EINTR);
        if (ready < 0 ||
            (stdoutRead.get() >= 0 && descriptors[0].revents && !drainPipe(stdoutRead, output)) ||
            (stderrRead.get() >= 0 && descriptors[1].revents &&
             !drainPipe(stderrRead, diagnostics))) {
            (void)::kill(child, SIGKILL);
            int ignored;
            (void)::waitpid(child, &ignored, 0);
            return resultArray(ctx, false, "failed while capturing process output");
        }
    }

    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return resultArray(ctx, false,
                           "cannot wait for process: " + std::string(std::strerror(errno)));
    }
    int64_t exitCode;
    if (WIFEXITED(status))
        exitCode = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        exitCode = 128 + WTERMSIG(status);
    else
        exitCode = 255;
    const std::string response[] = {"ok", std::to_string(exitCode), rawString(output),
                                    rawString(diagnostics)};
    return stringArray(ctx, response);
}

CvValue startProcess(CvContext* ctx, const CvValue* args) {
    const auto& executable = object(args[0]).text;
    if (executable.empty() || executable.find('\0') != executable.npos)
        return resultArray(ctx, false, "invalid executable path");

    const auto& arguments = object(args[1]).values;
    std::vector<std::string> storage;
    storage.reserve(arguments.size() + 1);
    storage.push_back(executable);
    for (auto argument : arguments) {
        if (argument.tag != CV_STRING)
            return resultArray(ctx, false, "process arguments must be strings");
        const auto& value = object(argument).text;
        if (value.find('\0') != value.npos)
            return resultArray(ctx, false, "process arguments cannot contain NUL");
        storage.push_back(value);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& argument : storage)
        argv.push_back(argument.data());
    argv.push_back(nullptr);

    if (!ctx->processes) ctx->processes = std::make_shared<ProcessRegistry>();
    auto& registry = *ctx->processes;
    auto handle = nextProcess();
    auto process = std::make_unique<ProcessState>();
    registry.running.reserve(registry.running.size() + 1);

    std::unique_lock launching(processLaunch());
    int stdoutPipe[2], stderrPipe[2];
    if (::pipe(stdoutPipe) != 0)
        return resultArray(ctx, false,
                           "cannot create stdout pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stdoutRead(stdoutPipe[0]), stdoutWrite(stdoutPipe[1]);
    if (::pipe(stderrPipe) != 0)
        return resultArray(ctx, false,
                           "cannot create stderr pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stderrRead(stderrPipe[0]), stderrWrite(stderrPipe[1]);

    posix_spawn_file_actions_t actions;
    int error = ::posix_spawn_file_actions_init(&actions);
    if (error)
        return resultArray(ctx, false,
                           "cannot prepare process: " + std::string(std::strerror(error)));
    struct DestroyActions {
        posix_spawn_file_actions_t* actions;
        ~DestroyActions() { (void)::posix_spawn_file_actions_destroy(actions); }
    } destroy{&actions};
    error = ::posix_spawn_file_actions_adddup2(&actions, stdoutWrite.get(), STDOUT_FILENO);
    if (!error)
        error = ::posix_spawn_file_actions_adddup2(&actions, stderrWrite.get(), STDERR_FILENO);
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutWrite.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrWrite.get());
    if (error)
        return resultArray(ctx, false,
                           "cannot prepare process: " + std::string(std::strerror(error)));

    pid_t child;
    error = ::posix_spawnp(&child, executable.c_str(), &actions, nullptr, argv.data(),
                           host::environment());
    if (error)
        return resultArray(ctx, false, "cannot launch " + executable + ": " + std::strerror(error));
    stdoutWrite.close();
    stderrWrite.close();
    launching.unlock();
    if (!setNonblocking(stdoutRead.get()) || !setNonblocking(stderrRead.get())) {
        (void)::kill(child, SIGKILL);
        int ignored;
        while (::waitpid(child, &ignored, 0) < 0 && errno == EINTR) {
        }
        return resultArray(ctx, false, "cannot capture process output");
    }

    process->owner = activeTask(ctx);
    process->child = child;
    process->stdoutRead = stdoutRead.release();
    process->stderrRead = stderrRead.release();
    const std::string response[] = {"ok", handle};
    // Until the caller can receive the handle, let the local owner reap the
    // child on failure (including managed string allocation limits).
    auto reply = stringArray(ctx, response);
    registry.running.emplace(handle, std::move(process));
    return reply;
}

bool drainNonblocking(int& fd, std::vector<uint8_t>& output) {
    // Limit work per stream per scheduler turn even with a continuous producer.
    uint8_t block[8192];
    for (int reads = 0; reads < 8; ++reads) {
        ssize_t count = ::read(fd, block, sizeof block);
        if (count > 0) {
            output.insert(output.end(), block, block + count);
            continue;
        }
        if (count == 0) {
            (void)::close(fd);
            fd = -1;
            return true;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
        return false;
    }
    return true;
}

CvValue pollProcess(CvContext* ctx, const CvValue* args) {
    const auto& handle = object(args[0]).text;
    if (!ctx->processes) return resultArray(ctx, false, "unknown process handle");
    auto& registry = *ctx->processes;
    auto found = registry.running.find(handle);
    if (found == registry.running.end()) return resultArray(ctx, false, "unknown process handle");
    auto& process = *found->second;

    pollfd descriptors[2] = {{process.stdoutRead, POLLIN | POLLHUP, 0},
                             {process.stderrRead, POLLIN | POLLHUP, 0}};
    int ready;
    do {
        ready = ::poll(descriptors, 2, process.owner ? 0 : 1);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) {
        const auto message = "cannot poll process: " + std::string(std::strerror(errno));
        registry.running.erase(found);
        return resultArray(ctx, false, message);
    }
    if ((process.stdoutRead >= 0 && descriptors[0].revents &&
         !drainNonblocking(process.stdoutRead, process.output)) ||
        (process.stderrRead >= 0 && descriptors[1].revents &&
         !drainNonblocking(process.stderrRead, process.diagnostics))) {
        const auto message =
            "failed while capturing process output: " + std::string(std::strerror(errno));
        registry.running.erase(found);
        return resultArray(ctx, false, message);
    }

    if (!process.reaped) {
        pid_t waited;
        do {
            waited = ::waitpid(process.child, &process.status, WNOHANG);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0) {
            const auto message = "cannot wait for process: " + std::string(std::strerror(errno));
            registry.running.erase(found);
            return resultArray(ctx, false, message);
        }
        process.reaped = waited == process.child;
    }
    if (!process.reaped || process.stdoutRead >= 0 || process.stderrRead >= 0) {
        ctx->waitingForIO = true;
        return stringArray(ctx, std::array<std::string, 1>{"pending"});
    }

    int64_t exitCode;
    if (WIFEXITED(process.status))
        exitCode = WEXITSTATUS(process.status);
    else if (WIFSIGNALED(process.status))
        exitCode = 128 + WTERMSIG(process.status);
    else
        exitCode = 255;
    const std::string response[] = {"done", std::to_string(exitCode), rawString(process.output),
                                    rawString(process.diagnostics)};
    registry.running.erase(found);
    return stringArray(ctx, response);
}

} // namespace

CvValue processBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    if (op == CV_StdProcessRun) return runProcess(ctx, args);
    if (op == CV_StdProcessStart) return startProcess(ctx, args);
    return pollProcess(ctx, args);
}
} // namespace rook::detail
