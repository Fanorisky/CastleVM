#include "network.hpp"
#include "rook/host.hpp"
#include "threads.hpp"
#include "values.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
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
    int stdinWrite = -1, stdoutRead = -1, stderrRead = -1;
    bool reaped = false;
    // The child leads a group with every process it starts.
    bool group = false;
    bool finishing = false;
    int status = 0;
    std::vector<uint8_t> input, output, diagnostics;

    ~ProcessState() {
        if (stdinWrite >= 0) (void)::close(stdinWrite);
        if (stdoutRead >= 0) (void)::close(stdoutRead);
        if (stderrRead >= 0) (void)::close(stderrRead);
        if (child < 0 || reaped) return;
        (void)::kill(group ? -child : child, SIGKILL);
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
            return task ? owner == task : owner && !ctx->heap.marked(owner);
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

int exitCode(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 255;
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
    void reset(int value) {
        close();
        value_ = value;
    }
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
    const auto& executable = textOf(args[0]);
    if (executable.empty() || executable.find('\0') != executable.npos)
        return resultArray(ctx, false, "invalid executable path");

    const auto& arguments = valuesOf(args[1]);
    std::vector<std::string> storage;
    storage.reserve(arguments.size() + 1);
    storage.push_back(executable);
    for (auto argument : arguments) {
        if (argument.tag != CV_STRING)
            return resultArray(ctx, false, "process arguments must be strings");
        const auto& value = textOf(argument);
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
    const std::string response[] = {"ok", std::to_string(exitCode(status)), rawString(output),
                                    rawString(diagnostics)};
    return stringArray(ctx, response);
}

CvValue startProcess(CvContext* ctx, const CvValue* args) {
    const auto& executable = textOf(args[0]);
    if (executable.empty() || executable.find('\0') != executable.npos)
        return resultArray(ctx, false, "invalid executable path");

    const auto& arguments = valuesOf(args[1]);
    std::vector<std::string> storage;
    storage.reserve(arguments.size() + 1);
    storage.push_back(executable);
    for (auto argument : arguments) {
        if (argument.tag != CV_STRING)
            return resultArray(ctx, false, "process arguments must be strings");
        const auto& value = textOf(argument);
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

bool drainNonblocking(int& fd, std::vector<uint8_t>& output, int limit = 8) {
    // Limit work per stream per scheduler turn even with a continuous producer.
    uint8_t block[8192];
    for (int reads = 0; reads < limit; ++reads) {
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
    const auto& handle = textOf(args[0]);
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

    const std::string response[] = {"done", std::to_string(exitCode(process.status)), rawString(process.output),
                                    rawString(process.diagnostics)};
    registry.running.erase(found);
    return stringArray(ctx, response);
}

// Writes to a pipe without a reader raise SIGPIPE, which must not end this program.
class NoPipeSignal {
    sigset_t before_;
    bool pending_ = false;

  public:
    NoPipeSignal() {
        sigset_t signals, waiting;
        sigemptyset(&signals);
        sigaddset(&signals, SIGPIPE);
        sigpending(&waiting);
        pending_ = sigismember(&waiting, SIGPIPE) == 1;
        pthread_sigmask(SIG_BLOCK, &signals, &before_);
    }
    NoPipeSignal(const NoPipeSignal&) = delete;
    NoPipeSignal& operator=(const NoPipeSignal&) = delete;
    ~NoPipeSignal() {
        const int error = errno;
        sigset_t signals, waiting;
        sigpending(&waiting);
        if (!pending_ && sigismember(&waiting, SIGPIPE) == 1) {
            sigemptyset(&signals);
            sigaddset(&signals, SIGPIPE);
            int received;
            sigwait(&signals, &received);
        }
        pthread_sigmask(SIG_SETMASK, &before_, nullptr);
        errno = error;
    }
};

void flushInput(ProcessState& process) {
    size_t sent = 0;
    bool open = process.stdinWrite >= 0;
    if (open && !process.input.empty()) {
        NoPipeSignal quiet;
        while (sent < process.input.size()) {
            const ssize_t count = ::write(process.stdinWrite, process.input.data() + sent,
                                          process.input.size() - sent);
            if (count >= 0) {
                sent += size_t(count);
                continue;
            }
            if (errno == EINTR) continue;
            open = errno == EAGAIN || errno == EWOULDBLOCK;
            break;
        }
    }
    if (open) process.input.erase(process.input.begin(), process.input.begin() + ptrdiff_t(sent));
    if (process.stdinWrite >= 0 && (!open || (process.finishing && process.input.empty()))) {
        (void)::close(process.stdinWrite);
        process.stdinWrite = -1;
    }
    if (process.stdinWrite < 0) process.input.clear();
}

int enterDirectory([[maybe_unused]] posix_spawn_file_actions_t* actions,
                   [[maybe_unused]] const char* directory) {
#if defined(__ANDROID_API__) && __ANDROID_API__ < 34
    return ENOTSUP;
#else
    return ::posix_spawn_file_actions_addchdir_np(actions, directory);
#endif
}

CvValue openProcess(CvContext* ctx, const CvValue* args) {
    std::vector<std::string> storage{textOf(args[0])};
    for (auto argument : valuesOf(args[1])) storage.push_back(textOf(argument));
    const auto& directory = textOf(args[2]);
    if (storage[0].empty() || directory.find('\0') != directory.npos)
        return resultArray(ctx, false, "invalid executable path");
    for (const auto& text : storage)
        if (text.find('\0') != text.npos)
            return resultArray(ctx, false, "process arguments cannot contain NUL");
    const auto name = storage[0];
    if (!directory.empty() && name.find('/') != name.npos) {
        std::error_code error;
        storage[0] = std::filesystem::absolute(name, error).string();
        if (error) return resultArray(ctx, false, "cannot launch " + name + ": " + error.message());
    }
    std::vector<char*> argv;
    for (auto& argument : storage) argv.push_back(argument.data());
    argv.push_back(nullptr);

    if (!ctx->processes) ctx->processes = std::make_shared<ProcessRegistry>();
    auto process = std::make_unique<ProcessState>();
    FileDescriptor reads[3], writes[3];
    {
        std::lock_guard launching(processLaunch());
        int error = 0;
        for (int i = 0; i < 3 && !error; ++i) {
            int ends[2];
            if (::pipe(ends) != 0) {
                error = errno;
                break;
            }
            reads[i].reset(ends[0]);
            writes[i].reset(ends[1]);
            const int kept = i ? ends[0] : ends[1];
            // Other children must not hold these pipes open.
            if (::fcntl(ends[0], F_SETFD, FD_CLOEXEC) != 0 ||
                ::fcntl(ends[1], F_SETFD, FD_CLOEXEC) != 0 || !setNonblocking(kept))
                error = errno;
        }
        if (error)
            return resultArray(ctx, false, std::string("cannot create pipe: ") + std::strerror(error));

        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attributes;
        error = ::posix_spawn_file_actions_init(&actions);
        if (!error) {
            error = ::posix_spawnattr_init(&attributes);
            if (!error) {
                error = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
                if (!error) error = ::posix_spawnattr_setpgroup(&attributes, 0);
                const int ends[] = {reads[0].get(), writes[1].get(), writes[2].get()};
                for (int i = 0; i < 3 && !error; ++i)
                    error = ::posix_spawn_file_actions_adddup2(&actions, ends[i], i);
                if (!error && !directory.empty()) error = enterDirectory(&actions, directory.c_str());
                if (!error)
                    error = ::posix_spawnp(&process->child, storage[0].c_str(), &actions,
                                           &attributes, argv.data(), host::environment());
                (void)::posix_spawnattr_destroy(&attributes);
            }
            (void)::posix_spawn_file_actions_destroy(&actions);
        }
        if (error) {
            process->child = -1;
            return resultArray(ctx, false, "cannot launch " + name + ": " + std::strerror(error));
        }
    }
    process->group = true;
    process->stdinWrite = writes[0].release();
    process->stdoutRead = reads[1].release();
    process->stderrRead = reads[2].release();
    const std::string response[] = {"ok", nextProcess()};
    auto reply = stringArray(ctx, response);
    process->owner = &object(field(reply, 1));
    ctx->processes->running.emplace(response[1], std::move(process));
    return reply;
}

ProcessState* findProcess(CvContext* ctx, const std::string& handle) {
    if (!ctx->processes) return nullptr;
    auto found = ctx->processes->running.find(handle);
    return found == ctx->processes->running.end() ? nullptr : found->second.get();
}

CvValue writeProcess(CvContext* ctx, const CvValue* args) {
    auto* process = findProcess(ctx, textOf(args[0]));
    if (!process) return resultArray(ctx, false, "the process has ended");
    const auto& data = bytesOf(args[1]);
    if (process->finishing || (process->stdinWrite < 0 && !data.empty()))
        return resultArray(ctx, false, "the input of the process is closed");
    process->input.insert(process->input.end(), data.begin(), data.end());
    process->finishing = args[2].i != 0;
    flushInput(*process);
    return resultArray(ctx, true, "");
}

CvValue readProcess(CvContext* ctx, const CvValue* args) {
    const auto& handle = textOf(args[0]);
    auto* process = findProcess(ctx, handle);
    if (!process) return resultArray(ctx, false, "the process has ended");
    flushInput(*process);
    if ((process->stdoutRead >= 0 && !drainNonblocking(process->stdoutRead, process->output, 64)) ||
        (process->stderrRead >= 0 && !drainNonblocking(process->stderrRead, process->diagnostics, 64))) {
        const auto message = "cannot read from the process: " + std::string(std::strerror(errno));
        ctx->processes->running.erase(handle);
        return resultArray(ctx, false, message);
    }
    // Until its pipes close, the unreaped child keeps the id of the group for stop().
    if (process->stdoutRead < 0 && process->stderrRead < 0) {
        pid_t waited;
        do {
            waited = ::waitpid(process->child, &process->status, WNOHANG);
        } while (waited < 0 && errno == EINTR);
        process->reaped = waited != 0;
        if (waited < 0) process->status = 255 << 8;
    }
    const std::string response[] = {process->reaped ? "done" : "running",
                                    std::to_string(process->reaped ? exitCode(process->status) : 0),
                                    rawString(process->output), rawString(process->diagnostics)};
    if (!process->reaped && process->output.empty() && process->diagnostics.empty())
        ctx->waitingForIO = true;
    process->output.clear();
    process->diagnostics.clear();
    if (process->reaped) ctx->processes->running.erase(handle);
    return stringArray(ctx, response);
}

} // namespace

CvValue processBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    if (op == CV_StdProcessRun) return runProcess(ctx, args);
    if (op == CV_StdProcessStart) return startProcess(ctx, args);
    if (op == CV_StdProcessPoll) return pollProcess(ctx, args);
    if (op == CV_StdProcessOpen) return openProcess(ctx, args);
    if (op == CV_StdProcessWrite) return writeProcess(ctx, args);
    if (op == CV_StdProcessRead) return readProcess(ctx, args);
    if (ctx->processes) ctx->processes->running.erase(textOf(args[0]));
    return cv_void();
}
} // namespace rook::detail
