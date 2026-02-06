#include "json.hpp"
#include "values.hpp"
#include "network.hpp"
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <spawn.h>
#include <span>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>

extern char** environ;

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
        while (::waitpid(child, &ignored, 0) < 0 && errno == EINTR) {}
    }
};

struct ProcessRegistry {
    std::unordered_map<std::string, std::unique_ptr<ProcessState>> running;
    uint64_t nextId = 1;
};
} // namespace rook

namespace rook::detail {
namespace {
std::string rawString(const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return {};
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

} // namespace
void releaseProcesses(CvContext* ctx, HeapObject* task) {
    if (ctx->processes)
        std::erase_if(ctx->processes->running,
                      [&](auto& entry) { return entry.second->owner == task; });
}

CvValue stringArray(CvContext* ctx, std::span<const std::string> values) {
    if (values.size() > size_t(std::numeric_limits<int>::max()))
        throw std::runtime_error("too many string values");
    // The strings must survive allocations until the entire array reaches a VM register.
    struct Restore {
        CvContext* ctx;
        bool previous;
        ~Restore() { ctx->inNative = previous; }
    } restore{ctx, ctx->inNative};
    if (!ctx->inNative && ctx->heap.size() >= ctx->threshold) ctx->collect();
    ctx->inNative = true;
    std::vector<CvValue> items;
    items.reserve(values.size());
    for (const auto& text : values) items.push_back(stringValue(ctx, text));
    return cv_array(ctx, int(items.size()), items.data());
}

CvValue resultArray(CvContext* ctx, bool ok, std::string payload) {
    const std::string values[] = {ok ? "ok" : "error", std::move(payload)};
    return stringArray(ctx, values);
}

namespace {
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
    for (auto& argument : storage) argv.push_back(argument.data());
    argv.push_back(nullptr);

    int stdoutPipe[2], stderrPipe[2];
    if (::pipe(stdoutPipe) != 0)
        return resultArray(ctx, false, "cannot create stdout pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stdoutRead(stdoutPipe[0]), stdoutWrite(stdoutPipe[1]);
    if (::pipe(stderrPipe) != 0)
        return resultArray(ctx, false, "cannot create stderr pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stderrRead(stderrPipe[0]), stderrWrite(stderrPipe[1]);

    posix_spawn_file_actions_t actions;
    int error = ::posix_spawn_file_actions_init(&actions);
    if (error) return resultArray(ctx, false, "cannot prepare process: " + std::string(std::strerror(error)));
    struct DestroyActions {
        posix_spawn_file_actions_t* actions;
        ~DestroyActions() { (void)::posix_spawn_file_actions_destroy(actions); }
    } destroy{&actions};
    error = ::posix_spawn_file_actions_adddup2(&actions, stdoutWrite.get(), STDOUT_FILENO);
    if (!error) error = ::posix_spawn_file_actions_adddup2(&actions, stderrWrite.get(), STDERR_FILENO);
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutWrite.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrWrite.get());
    if (error) return resultArray(ctx, false, "cannot prepare process: " + std::string(std::strerror(error)));

    pid_t child;
    error = ::posix_spawnp(&child, executable.c_str(), &actions, nullptr, argv.data(), environ);
    if (error)
        return resultArray(ctx, false, "cannot launch " + executable + ": " + std::strerror(error));
    stdoutWrite.close();
    stderrWrite.close();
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
            (stderrRead.get() >= 0 && descriptors[1].revents && !drainPipe(stderrRead, diagnostics))) {
            (void)::kill(child, SIGKILL);
            int ignored;
            (void)::waitpid(child, &ignored, 0);
            return resultArray(ctx, false, "failed while capturing process output");
        }
    }

    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return resultArray(ctx, false, "cannot wait for process: " + std::string(std::strerror(errno)));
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
    for (auto& argument : storage) argv.push_back(argument.data());
    argv.push_back(nullptr);

    if (!ctx->processes) ctx->processes = std::make_shared<ProcessRegistry>();
    auto& registry = *ctx->processes;
    auto handle = std::to_string(registry.nextId++);
    auto process = std::make_unique<ProcessState>();
    registry.running.reserve(registry.running.size() + 1);

    int stdoutPipe[2], stderrPipe[2];
    if (::pipe(stdoutPipe) != 0)
        return resultArray(ctx, false, "cannot create stdout pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stdoutRead(stdoutPipe[0]), stdoutWrite(stdoutPipe[1]);
    if (::pipe(stderrPipe) != 0)
        return resultArray(ctx, false, "cannot create stderr pipe: " + std::string(std::strerror(errno)));
    FileDescriptor stderrRead(stderrPipe[0]), stderrWrite(stderrPipe[1]);

    posix_spawn_file_actions_t actions;
    int error = ::posix_spawn_file_actions_init(&actions);
    if (error)
        return resultArray(ctx, false, "cannot prepare process: " + std::string(std::strerror(error)));
    struct DestroyActions {
        posix_spawn_file_actions_t* actions;
        ~DestroyActions() { (void)::posix_spawn_file_actions_destroy(actions); }
    } destroy{&actions};
    error = ::posix_spawn_file_actions_adddup2(&actions, stdoutWrite.get(), STDOUT_FILENO);
    if (!error) error = ::posix_spawn_file_actions_adddup2(&actions, stderrWrite.get(), STDERR_FILENO);
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrRead.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stdoutWrite.get());
    if (!error) error = ::posix_spawn_file_actions_addclose(&actions, stderrWrite.get());
    if (error)
        return resultArray(ctx, false, "cannot prepare process: " + std::string(std::strerror(error)));

    pid_t child;
    error = ::posix_spawnp(&child, executable.c_str(), &actions, nullptr, argv.data(), environ);
    if (error)
        return resultArray(ctx, false, "cannot launch " + executable + ": " + std::strerror(error));
    stdoutWrite.close();
    stderrWrite.close();
    if (!setNonblocking(stdoutRead.get()) || !setNonblocking(stderrRead.get())) {
        (void)::kill(child, SIGKILL);
        int ignored;
        while (::waitpid(child, &ignored, 0) < 0 && errno == EINTR) {}
        return resultArray(ctx, false, "cannot capture process output");
    }

    process->owner = activeTask(ctx);
    process->child = child;
    process->stdoutRead = stdoutRead.release();
    process->stderrRead = stderrRead.release();
    registry.running.emplace(handle, std::move(process));
    const std::string response[] = {"ok", handle};
    return stringArray(ctx, response);
}

bool drainNonblocking(int& fd, std::vector<uint8_t>& output) {
    uint8_t block[8192];
    for (;;) {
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
        const auto message = "failed while capturing process output: " +
                             std::string(std::strerror(errno));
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

CvValue readText(CvContext* ctx, const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::string contents;
    char block[8192];
    while (input.read(block, sizeof block) || input.gcount() > 0)
        contents.append(block, size_t(input.gcount()));
    if (input.bad() || !input.eof())
        return resultArray(ctx, false, "cannot read " + path.string());
    if (!validUtf8(contents))
        return resultArray(ctx, false, "invalid UTF-8 in " + path.string());
    return resultArray(ctx, true, std::move(contents));
}

CvValue writeText(CvContext* ctx, const fs::path& path, const std::string& contents) {
    if (!validUtf8(contents))
        return resultArray(ctx, false, "invalid UTF-8 text");
    if (contents.size() > size_t(std::numeric_limits<std::streamsize>::max()))
        return resultArray(ctx, false, "text is too large to write");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return resultArray(ctx, false, "cannot write " + path.string());
    output.write(contents.data(), std::streamsize(contents.size()));
    output.close();
    if (!output) return resultArray(ctx, false, "failed writing " + path.string());
    return resultArray(ctx, true, std::to_string(contents.size()));
}

CvValue readBytes(CvContext* ctx, const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return resultArray(ctx, false, "cannot read " + path.string());
    std::vector<uint8_t> contents;
    char block[8192];
    while (input.read(block, sizeof block) || input.gcount() > 0)
        contents.insert(contents.end(), block, block + input.gcount());
    if (input.bad() || !input.eof())
        return resultArray(ctx, false, "failed reading " + path.string());
    return resultArray(ctx, true, rawString(contents));
}

CvValue writeBytes(CvContext* ctx, const fs::path& path, CvValue value) {
    const auto& bytes = object(value).bytes;
    if (bytes.size() > size_t(std::numeric_limits<std::streamsize>::max()))
        return resultArray(ctx, false, "byte sequence is too large to write");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return resultArray(ctx, false, "cannot write " + path.string());
    if (!bytes.empty()) output.write(reinterpret_cast<const char*>(bytes.data()),
                                     std::streamsize(bytes.size()));
    output.close();
    if (!output) return resultArray(ctx, false, "failed writing " + path.string());
    return resultArray(ctx, true, std::to_string(bytes.size()));
}

CvValue fileOperation(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    const auto& name = object(args[0]).text;
    if (name.empty() || name.find('\0') != name.npos)
        return resultArray(ctx, false, "invalid filesystem path");
    const fs::path path(name);
    if (op == CV_StdFsReadText) return readText(ctx, path);
    if (op == CV_StdFsWriteText) return writeText(ctx, path, object(args[1]).text);
    if (op == CV_StdFsReadBytes) return readBytes(ctx, path);
    if (op == CV_StdFsWriteBytes) return writeBytes(ctx, path, args[1]);

    std::error_code error;
    bool result;
    if (op == CV_StdFsExists)
        result = fs::exists(path, error);
    else if (op == CV_StdFsCreateDirs)
        result = fs::create_directories(path, error);
    else
        result = fs::remove(path, error);
    if (error) return resultArray(ctx, false, path.string() + ": " + error.message());
    return resultArray(ctx, true, result ? "true" : "false");
}

template <typename T, typename FromChars, typename Box>
CvValue parseNumber(CvContext* ctx, std::string_view text, FromChars parse, Box box) {
    T value{};
    auto end = text.data() + text.size();
    auto parsed = parse(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        return cv_array(ctx, 0, nullptr);
    CvValue result = box(value);
    return cv_array(ctx, 1, &result);
}
} // namespace

CvValue applicationBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    switch (op) {
    case CV_StdArgs:
        return stringArray(ctx, ctx->options.applicationArgs);
    case CV_StdFsReadText:
    case CV_StdFsWriteText:
    case CV_StdFsExists:
    case CV_StdFsCreateDirs:
    case CV_StdFsRemove:
    case CV_StdFsReadBytes:
    case CV_StdFsWriteBytes:
        return fileOperation(ctx, op, args);
    case CV_StdProcessRun:
        return runProcess(ctx, args);
    case CV_StdProcessStart:
        return startProcess(ctx, args);
    case CV_StdProcessPoll:
        return pollProcess(ctx, args);
    case CV_StdEnvGet: {
        const auto& name = object(args[0]).text;
        if (name.empty() || name.find('\0') != name.npos || name.find('=') != name.npos)
            return cv_array(ctx, 0, nullptr);
        if (auto value = std::getenv(name.c_str())) {
            const std::string values[] = {value};
            return stringArray(ctx, values);
        }
        return cv_array(ctx, 0, nullptr);
    }
    case CV_StdCurrentDir: {
        std::error_code error;
        auto path = fs::current_path(error);
        if (error) return resultArray(ctx, false, error.message());
        return resultArray(ctx, true, path.string());
    }
    case CV_StdPathJoin: {
        auto path = fs::path(object(args[0]).text) / object(args[1]).text;
        return stringValue(ctx, path.lexically_normal().string());
    }
    case CV_StdPathParent:
        return stringValue(ctx, fs::path(object(args[0]).text).parent_path().string());
    case CV_StdPathName:
        return stringValue(ctx, fs::path(object(args[0]).text).filename().string());
    case CV_StdPathExtension:
        return stringValue(ctx, fs::path(object(args[0]).text).extension().string());
    case CV_StdUnixMillis:
        return cv_int(std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count());
    case CV_StdMonotonicMillis:
        return cv_int(std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count());
    case CV_StdSleepMillis:
        if (args[0].i < 0) throw std::runtime_error("sleep duration must not be negative");
        std::this_thread::sleep_for(std::chrono::milliseconds(args[0].i));
        return cv_void();
    case CV_StdJsonTokens:
        return stringArray(ctx, jsonTokens(object(args[0]).text));
    case CV_StdJsonQuote: {
        auto quoted = quoteJson(object(args[0]).text);
        if (!quoted) return cv_array(ctx, 0, nullptr);
        return stringArray(ctx, std::span<const std::string>(&*quoted, 1));
    }
    case CV_StdJsonNumber:
        return cv_bool(jsonNumber(object(args[0]).text));
    case CV_StdParseInt:
        return parseNumber<int64_t>(
            ctx, object(args[0]).text,
            [](const char* first, const char* end, int64_t& value) {
                return std::from_chars(first, end, value);
            }, cv_int);
    case CV_StdJsonFloat:
        return parseNumber<double>(
            ctx, object(args[0]).text,
            [](const char* first, const char* end, double& value) {
                auto result = std::from_chars(first, end, value, std::chars_format::general);
                if (!std::isfinite(value)) result.ec = std::errc::result_out_of_range;
                return result;
            }, cv_float);
    case CV_StdJsonJoin: {
        std::string output;
        for (auto value : object(args[0]).values) output += object(value).text;
        return stringValue(ctx, std::move(output));
    }
    case CV_StdBytesFromArray: {
        const auto& values = object(args[0]).values;
        std::vector<uint8_t> data;
        data.reserve(values.size());
        for (auto value : values) {
            if (value.tag != CV_INT || value.i < 0 || value.i > 255)
                throw std::runtime_error("byte value must be between 0 and 255");
            data.push_back(uint8_t(value.i));
        }
        return cv_bytes(ctx, data.size(), data.data());
    }
    case CV_StdBytesToArray: {
        const auto& data = object(args[0]).bytes;
        if (data.size() > size_t(std::numeric_limits<int>::max()))
            throw std::runtime_error("byte array is too large");
        std::vector<CvValue> values;
        values.reserve(data.size());
        for (uint8_t value : data) values.push_back(cv_int(value));
        return cv_array(ctx, int(values.size()), values.data());
    }
    case CV_StdBytesGet: {
        const auto& data = object(args[0]).bytes;
        if (args[1].i < 0 || uint64_t(args[1].i) >= data.size())
            cv_bounds_error(args[1].i, data.size());
        return cv_int(data[size_t(args[1].i)]);
    }
    case CV_StdBytesSet: {
        auto& data = object(args[0]).bytes;
        if (args[1].i < 0 || uint64_t(args[1].i) >= data.size())
            cv_bounds_error(args[1].i, data.size());
        if (args[2].i < 0 || args[2].i > 255)
            throw std::runtime_error("byte value must be between 0 and 255");
        data[size_t(args[1].i)] = uint8_t(args[2].i);
        return cv_void();
    }
    case CV_StdBytesSlice: {
        const auto& data = object(args[0]).bytes;
        const int64_t start = args[1].i, count = args[2].i;
        if (start < 0 || count < 0 || uint64_t(start) > data.size() ||
            uint64_t(count) > data.size() - uint64_t(start))
            throw std::runtime_error("byte slice out of bounds");
        const uint8_t* first = data.empty() ? nullptr : data.data() + start;
        return cv_bytes(ctx, size_t(count), first);
    }
    case CV_StdBytesConcat: {
        const auto& left = object(args[0]).bytes;
        const auto& right = object(args[1]).bytes;
        if (right.size() > std::numeric_limits<size_t>::max() - left.size())
            throw std::runtime_error("byte sequence is too large");
        std::vector<uint8_t> combined;
        combined.reserve(left.size() + right.size());
        combined.insert(combined.end(), left.begin(), left.end());
        combined.insert(combined.end(), right.begin(), right.end());
        return cv_bytes(ctx, combined.size(), combined.data());
    }
    case CV_StdUtf8Valid:
        return cv_bool(validUtf8(object(args[0]).text));
    case CV_StdEncodeUtf8: {
        const auto& text = object(args[0]).text;
        return cv_bytes(ctx, text.size(), reinterpret_cast<const uint8_t*>(text.data()));
    }
    case CV_StdDecodeUtf8: {
        const auto& data = object(args[0]).bytes;
        const char* raw = data.empty() ? "" : reinterpret_cast<const char*>(data.data());
        const std::string_view text(raw, data.size());
        if (!validUtf8(text)) return cv_array(ctx, 0, nullptr);
        const std::string decoded(text);
        return stringArray(ctx, std::span<const std::string>(&decoded, 1));
    }
    case CV_StdBytesFromRawString: {
        const auto& text = object(args[0]).text;
        return cv_bytes(ctx, text.size(), reinterpret_cast<const uint8_t*>(text.data()));
    }
    default:
        throw std::logic_error("unknown application builtin");
    }
}
} // namespace rook::detail
