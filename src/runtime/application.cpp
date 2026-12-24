#include "json.hpp"
#include "values.hpp"
#include "network.hpp"
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace rook::detail {
namespace {
std::string rawString(const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return {};
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

std::optional<std::string> environmentValue(const std::string& name) {
#ifdef _WIN32
    // getenv converts to the ANSI code page and loses characters outside it.
    const auto key = fs::path(name).wstring();
    std::wstring value(256, L'\0');
    for (;;) {
        SetLastError(ERROR_SUCCESS);
        const DWORD size = GetEnvironmentVariableW(key.c_str(), value.data(), DWORD(value.size()));
        if (!size && GetLastError() != ERROR_SUCCESS) return std::nullopt;
        const bool complete = size < value.size();
        value.resize(size);
        if (complete) break;
    }
    if (value.empty()) return std::string{};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0,
                                          nullptr, nullptr);
    std::string text(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), text.data(), bytes, nullptr,
                        nullptr);
    return text;
#else
    if (const char* value = std::getenv(name.c_str())) return value;
    return std::nullopt;
#endif
}

} // namespace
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
        return processBuiltin(ctx, op, args);
    case CV_StdEnvGet: {
        const auto& name = object(args[0]).text;
        if (name.empty() || name.find('\0') != name.npos || name.find('=') != name.npos)
            return cv_array(ctx, 0, nullptr);
        if (auto value = environmentValue(name))
            return stringArray(ctx, std::span<const std::string>(&*value, 1));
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
        return stringValue(ctx, path.lexically_normal().generic_string());
    }
    case CV_StdPathParent:
        return stringValue(ctx, fs::path(object(args[0]).text).parent_path().generic_string());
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
