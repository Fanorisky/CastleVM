#include "json.hpp"
#include "values.hpp"
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <span>
#include <thread>

namespace rook::detail {
namespace {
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

CvValue fileOperation(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    const auto& name = object(args[0]).text;
    if (name.empty() || name.find('\0') != name.npos)
        return resultArray(ctx, false, "invalid filesystem path");
    const fs::path path(name);
    if (op == CV_StdFsReadText) return readText(ctx, path);
    if (op == CV_StdFsWriteText) return writeText(ctx, path, object(args[1]).text);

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
        return fileOperation(ctx, op, args);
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
    default:
        throw std::logic_error("unknown application builtin");
    }
}
} // namespace rook::detail
