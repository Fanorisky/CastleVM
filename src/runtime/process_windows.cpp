#include "network.hpp"
#include "rook/host.hpp"
#include "threads.hpp"
#include "values.hpp"
#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace rook {
struct ProcessState {
    HeapObject* owner = nullptr;
    HANDLE child = nullptr;
    // Closing the job ends the child with every process it started.
    HANDLE job = nullptr;
    HANDLE stdinWrite = nullptr, stdoutRead = nullptr, stderrRead = nullptr;
    bool reaped = false;
    bool finishing = false;
    DWORD status = 0;
    std::vector<uint8_t> input, output, diagnostics;

    ~ProcessState() {
        if (stdinWrite) CloseHandle(stdinWrite);
        if (job) {
            TerminateJobObject(job, 1);
            CloseHandle(job);
        }
        if (stdoutRead) CloseHandle(stdoutRead);
        if (stderrRead) CloseHandle(stderrRead);
        if (!child) return;
        if (!reaped) {
            TerminateProcess(child, 1);
            WaitForSingleObject(child, INFINITE);
        }
        CloseHandle(child);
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

std::wstring wide(const std::string& text) {
    if (text.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()),
                                   nullptr, 0);
    if (size <= 0) throw std::runtime_error("invalid UTF-8 process argument");
    std::wstring out(size_t(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), out.data(),
                        size);
    return out;
}

std::wstring quote(const std::wstring& argument) {
    if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        return argument;
    std::wstring out = L"\"";
    for (size_t i = 0; i < argument.size(); ++i) {
        size_t slashes = 0;
        while (i < argument.size() && argument[i] == L'\\') {
            ++slashes;
            ++i;
        }
        if (i == argument.size()) {
            out.append(slashes * 2, L'\\');
            break;
        }
        if (argument[i] == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(slashes, L'\\');
            out.push_back(argument[i]);
        }
    }
    out.push_back(L'"');
    return out;
}

std::wstring commandLine(const std::vector<std::string>& arguments) {
    std::wstring line;
    for (size_t i = 0; i < arguments.size(); ++i) {
        if (i) line.push_back(L' ');
        line += quote(wide(arguments[i]));
    }
    return line;
}

std::wstring resolveExecutable(const std::string& executable) {
    auto name = wide(executable);
    if (name.find_first_of(L"\\/") != std::wstring::npos) return name;
    wchar_t found[MAX_PATH];
    DWORD size = SearchPathW(nullptr, name.c_str(), L".exe", MAX_PATH, found, nullptr);
    if (size && size < MAX_PATH) return found;
    size = SearchPathW(nullptr, name.c_str(), nullptr, MAX_PATH, found, nullptr);
    if (size && size < MAX_PATH) return found;
    return name;
}

std::string systemMessage(DWORD error) {
    char* message = nullptr;
    DWORD size = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                    FORMAT_MESSAGE_IGNORE_INSERTS,
                                nullptr, error, 0, reinterpret_cast<char*>(&message), 0, nullptr);
    std::string text = size && message ? std::string(message, size) : "Windows error " + std::to_string(error);
    if (message) LocalFree(message);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.pop_back();
    return text;
}

class Handle {
    HANDLE value_ = nullptr;

  public:
    Handle() = default;
    explicit Handle(HANDLE value) : value_(value) {}
    Handle(Handle&& other) noexcept : value_(other.release()) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            close();
            value_ = other.release();
        }
        return *this;
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { close(); }
    HANDLE get() const { return value_; }
    HANDLE release() {
        HANDLE value = value_;
        value_ = nullptr;
        return value;
    }
    void close() {
        if (value_) {
            CloseHandle(value_);
            value_ = nullptr;
        }
    }
};

// The child inherits the other end. A pipe for its input gives our end first too.
bool makePipe(Handle& kept, Handle& given, bool writing = false) {
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &attributes, writing ? 65536 : 0)) return false;
    if (!SetHandleInformation(writing ? write : read, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(read);
        CloseHandle(write);
        return false;
    }
    kept = Handle(writing ? write : read);
    given = Handle(writing ? read : write);
    return true;
}

enum class Drain { Open, Closed, Failed };

Drain drainPipe(HANDLE& pipe, std::vector<uint8_t>& output, int limit) {
    if (!pipe) return Drain::Closed;
    uint8_t block[8192];
    for (int reads = 0; limit < 0 || reads < limit; ++reads) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            DWORD error = GetLastError();
            CloseHandle(pipe);
            pipe = nullptr;
            return error == ERROR_BROKEN_PIPE ? Drain::Closed : Drain::Failed;
        }
        if (!available) return Drain::Open;
        DWORD want = available < sizeof block ? available : DWORD(sizeof block);
        DWORD count = 0;
        if (!ReadFile(pipe, block, want, &count, nullptr)) {
            DWORD error = GetLastError();
            CloseHandle(pipe);
            pipe = nullptr;
            return error == ERROR_BROKEN_PIPE ? Drain::Closed : Drain::Failed;
        }
        if (!count) {
            CloseHandle(pipe);
            pipe = nullptr;
            return Drain::Closed;
        }
        output.insert(output.end(), block, block + count);
    }
    return Drain::Open;
}

bool collectArguments(CvContext* ctx, const CvValue* args, std::vector<std::string>& storage,
                      CvValue& error) {
    const auto& executable = textOf(args[0]);
    if (executable.empty() || executable.find('\0') != executable.npos) {
        error = resultArray(ctx, false, "invalid executable path");
        return false;
    }
    const auto& arguments = valuesOf(args[1]);
    storage.reserve(arguments.size() + 1);
    storage.push_back(executable);
    for (auto argument : arguments) {
        if (argument.tag != CV_STRING) {
            error = resultArray(ctx, false, "process arguments must be strings");
            return false;
        }
        const auto& value = textOf(argument);
        if (value.find('\0') != value.npos) {
            error = resultArray(ctx, false, "process arguments cannot contain NUL");
            return false;
        }
        storage.push_back(value);
    }
    return true;
}

bool launch(const std::vector<std::string>& storage, Handle& child, Handle& stdoutRead,
            Handle& stderrRead, std::string& error, Handle* stdinWrite = nullptr,
            Handle* job = nullptr, const std::string& directory = {}) {
    std::lock_guard launching(processLaunch());
    Handle stdoutWrite, stderrWrite;
    if (!makePipe(stdoutRead, stdoutWrite) || !makePipe(stderrRead, stderrWrite)) {
        error = "cannot create process pipe: " + systemMessage(GetLastError());
        return false;
    }
    Handle stdinRead;
    if (stdinWrite) {
        DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
        if (!makePipe(*stdinWrite, stdinRead, true) ||
            !SetNamedPipeHandleState(stdinWrite->get(), &mode, nullptr, nullptr)) {
            error = "cannot create process pipe: " + systemMessage(GetLastError());
            return false;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        *job = Handle(CreateJobObjectW(nullptr, nullptr));
        if (!job->get() || !SetInformationJobObject(job->get(), JobObjectExtendedLimitInformation,
                                                    &limits, sizeof limits)) {
            error = "cannot prepare process: " + systemMessage(GetLastError());
            return false;
        }
    }
    std::wstring application;
    std::wstring line;
    std::wstring folder;
    try {
        application = resolveExecutable(storage.front());
        line = commandLine(storage);
        folder = wide(directory);
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = stdinWrite ? stdinRead.get() : GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = stdoutWrite.get();
    startup.hStdError = stderrWrite.get();
    PROCESS_INFORMATION info{};
    std::vector<wchar_t> mutableLine(line.begin(), line.end());
    mutableLine.push_back(L'\0');
    BOOL created = CreateProcessW(application.c_str(), mutableLine.data(), nullptr, nullptr, TRUE,
                                  job ? CREATE_SUSPENDED | CREATE_NO_WINDOW : 0, nullptr,
                                  folder.empty() ? nullptr : folder.c_str(), &startup, &info);
    stdoutWrite.close();
    stderrWrite.close();
    if (!created) {
        error = "cannot launch " + storage.front() + ": " + systemMessage(GetLastError());
        return false;
    }
    child = Handle(info.hProcess);
    if (job && (!AssignProcessToJobObject(job->get(), info.hProcess) ||
                ResumeThread(info.hThread) == DWORD(-1))) {
        error = "cannot launch " + storage.front() + ": " + systemMessage(GetLastError());
        CloseHandle(info.hThread);
        TerminateProcess(info.hProcess, 1);
        return false;
    }
    CloseHandle(info.hThread);
    return true;
}

CvValue runProcess(CvContext* ctx, const CvValue* args) {
    std::vector<std::string> storage;
    CvValue error;
    if (!collectArguments(ctx, args, storage, error)) return error;

    Handle child, stdoutRead, stderrRead;
    std::string message;
    if (!launch(storage, child, stdoutRead, stderrRead, message))
        return resultArray(ctx, false, message);

    std::vector<uint8_t> output, diagnostics;
    HANDLE out = stdoutRead.release();
    HANDLE err = stderrRead.release();
    while (out || err) {
        if ((out && drainPipe(out, output, -1) == Drain::Failed) ||
            (err && drainPipe(err, diagnostics, -1) == Drain::Failed)) {
            TerminateProcess(child.get(), 1);
            WaitForSingleObject(child.get(), INFINITE);
            if (out) CloseHandle(out);
            if (err) CloseHandle(err);
            return resultArray(ctx, false, "failed while capturing process output");
        }
        if (out || err) WaitForSingleObject(child.get(), 10);
    }

    if (WaitForSingleObject(child.get(), INFINITE) != WAIT_OBJECT_0)
        return resultArray(ctx, false, "cannot wait for process: " + systemMessage(GetLastError()));
    DWORD status = 0;
    if (!GetExitCodeProcess(child.get(), &status))
        return resultArray(ctx, false, "cannot wait for process: " + systemMessage(GetLastError()));
    const std::string response[] = {"ok", std::to_string(status), rawString(output),
                                    rawString(diagnostics)};
    return stringArray(ctx, response);
}

CvValue startProcess(CvContext* ctx, const CvValue* args) {
    std::vector<std::string> storage;
    CvValue error;
    if (!collectArguments(ctx, args, storage, error)) return error;

    if (!ctx->processes) ctx->processes = std::make_shared<ProcessRegistry>();
    auto& registry = *ctx->processes;
    auto handle = nextProcess();
    auto process = std::make_unique<ProcessState>();
    registry.running.reserve(registry.running.size() + 1);

    Handle child, stdoutRead, stderrRead;
    std::string message;
    if (!launch(storage, child, stdoutRead, stderrRead, message))
        return resultArray(ctx, false, message);

    process->owner = activeTask(ctx);
    process->child = child.release();
    process->stdoutRead = stdoutRead.release();
    process->stderrRead = stderrRead.release();
    const std::string response[] = {"ok", handle};
    auto reply = stringArray(ctx, response);
    registry.running.emplace(handle, std::move(process));
    return reply;
}

CvValue pollProcess(CvContext* ctx, const CvValue* args) {
    const auto& handle = textOf(args[0]);
    if (!ctx->processes) return resultArray(ctx, false, "unknown process handle");
    auto& registry = *ctx->processes;
    auto found = registry.running.find(handle);
    if (found == registry.running.end()) return resultArray(ctx, false, "unknown process handle");
    auto& process = *found->second;

    if (!process.owner) Sleep(1);
    if ((process.stdoutRead &&
         drainPipe(process.stdoutRead, process.output, 8) == Drain::Failed) ||
        (process.stderrRead &&
         drainPipe(process.stderrRead, process.diagnostics, 8) == Drain::Failed)) {
        const auto message = "failed while capturing process output";
        registry.running.erase(found);
        return resultArray(ctx, false, message);
    }

    if (!process.reaped) {
        DWORD waited = WaitForSingleObject(process.child, 0);
        if (waited == WAIT_FAILED) {
            const auto message = "cannot wait for process: " + systemMessage(GetLastError());
            registry.running.erase(found);
            return resultArray(ctx, false, message);
        }
        if (waited == WAIT_OBJECT_0) {
            if (!GetExitCodeProcess(process.child, &process.status)) {
                const auto message = "cannot wait for process: " + systemMessage(GetLastError());
                registry.running.erase(found);
                return resultArray(ctx, false, message);
            }
            process.reaped = true;
        }
    }
    if (!process.reaped || process.stdoutRead || process.stderrRead) {
        ctx->waitingForIO = true;
        return stringArray(ctx, std::array<std::string, 1>{"pending"});
    }

    const std::string response[] = {"done", std::to_string(process.status), rawString(process.output),
                                    rawString(process.diagnostics)};
    registry.running.erase(found);
    return stringArray(ctx, response);
}

void flushInput(ProcessState& process) {
    size_t sent = 0;
    bool open = process.stdinWrite != nullptr;
    while (open && sent < process.input.size()) {
        // A pipe that does not wait takes a whole block or nothing.
        const auto size = DWORD(std::min<size_t>(process.input.size() - sent, 4096));
        DWORD count = 0;
        if (!WriteFile(process.stdinWrite, process.input.data() + sent, size, &count, nullptr))
            open = false;
        else if (!count)
            break;
        sent += count;
    }
    if (open) process.input.erase(process.input.begin(), process.input.begin() + ptrdiff_t(sent));
    if (process.stdinWrite && (!open || (process.finishing && process.input.empty()))) {
        CloseHandle(process.stdinWrite);
        process.stdinWrite = nullptr;
    }
    if (!process.stdinWrite) process.input.clear();
}

CvValue openProcess(CvContext* ctx, const CvValue* args) {
    std::vector<std::string> storage;
    CvValue error;
    if (!collectArguments(ctx, args, storage, error)) return error;
    const auto& directory = textOf(args[2]);
    if (directory.find('\0') != directory.npos)
        return resultArray(ctx, false, "invalid directory");

    if (!ctx->processes) ctx->processes = std::make_shared<ProcessRegistry>();
    auto process = std::make_unique<ProcessState>();
    Handle child, job, stdinWrite, stdoutRead, stderrRead;
    std::string message;
    if (!launch(storage, child, stdoutRead, stderrRead, message, &stdinWrite, &job, directory))
        return resultArray(ctx, false, message);
    process->child = child.release();
    process->job = job.release();
    process->stdinWrite = stdinWrite.release();
    process->stdoutRead = stdoutRead.release();
    process->stderrRead = stderrRead.release();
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
    if (process->finishing || (!process->stdinWrite && !data.empty()))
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
    if (drainPipe(process->stdoutRead, process->output, 64) == Drain::Failed ||
        drainPipe(process->stderrRead, process->diagnostics, 64) == Drain::Failed) {
        ctx->processes->running.erase(handle);
        return resultArray(ctx, false, "cannot read from the process");
    }
    if (!process->stdoutRead && !process->stderrRead &&
        WaitForSingleObject(process->child, 0) == WAIT_OBJECT_0) {
        process->reaped = true;
        if (!GetExitCodeProcess(process->child, &process->status)) process->status = 255;
    }
    const std::string response[] = {process->reaped ? "done" : "running",
                                    std::to_string(process->status), rawString(process->output),
                                    rawString(process->diagnostics)};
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
