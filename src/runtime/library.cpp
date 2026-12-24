#include "json.hpp"
#include "network.hpp"
#include "threads.hpp"
#include "values.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>
#include <mutex>
#include <optional>
#include <span>

namespace rook::detail {
namespace {
constexpr size_t maxText = 1024 * 1024 * 1024;

uint64_t mix(uint64_t n) {
    n = (n ^ (n >> 30)) * 0xbf58476d1ce4e5b9ULL;
    n = (n ^ (n >> 27)) * 0x94d049bb133111ebULL;
    return n ^ (n >> 31);
}
// Equal values must hash alike. Mutable and identity values share one hash, because
// their contents or address can change while a collection holds them.
int64_t hash(CvValue v) {
    uint64_t n = 0;
    switch (v.tag) {
    case CV_INT:
    case CV_BOOL:
        n = uint64_t(v.i) + 0x9e3779b97f4a7c15ULL;
        break;
    case CV_FLOAT:
        n = std::bit_cast<uint64_t>(v.f == 0 ? 0.0 : v.f) + 1;
        break;
    case CV_FLOAT32:
        n = std::bit_cast<uint32_t>(v.f32 == 0 ? 0.0f : v.f32) + 1ULL;
        break;
    case CV_STRING:
        n = 0xcbf29ce484222325ULL;
        for (unsigned char byte : object(v).text) n = (n ^ byte) * 0x100000001b3ULL;
        break;
    default:
        return 0;
    }
    return int64_t(mix(n));
}

void requireSize(size_t size) {
    if (size > maxText) throw std::runtime_error("text is too large");
}
int64_t findText(std::string_view text, std::string_view part, int64_t from) {
    if (from < 0) throw std::runtime_error("search start must not be negative");
    size_t start = 0;
    for (int64_t i = 0; i < from; ++i) {
        if (start >= text.size()) return -1;
        start += std::max<size_t>(1, utf8Width(text, start));
    }
    const auto at = text.find(part, start);
    return at == text.npos ? -1 : from + utf8Count(text.substr(start, at - start));
}
std::vector<std::string> split(std::string_view text, std::string_view separator) {
    std::vector<std::string> parts;
    if (separator.empty()) {
        for (size_t at = 0; at < text.size();) {
            const size_t width = utf8Width(text, at);
            if (!width) throw std::runtime_error("invalid UTF-8");
            parts.emplace_back(text.substr(at, width));
            at += width;
        }
        return parts;
    }
    size_t start = 0;
    for (size_t at; (at = text.find(separator, start)) != text.npos; start = at + separator.size())
        parts.emplace_back(text.substr(start, at - start));
    parts.emplace_back(text.substr(start));
    return parts;
}
std::string join(const std::vector<CvValue>& items, const std::string& separator) {
    size_t size = 0;
    for (auto item : items) {
        size += object(item).text.size() + separator.size();
        requireSize(size);
    }
    std::string output;
    output.reserve(size);
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) output += separator;
        output += object(items[i]).text;
    }
    return output;
}
std::string replace(std::string_view text, std::string_view from, std::string_view to) {
    if (from.empty()) return std::string(text);
    std::string output;
    size_t start = 0;
    for (size_t at; (at = text.find(from, start)) != text.npos; start = at + from.size()) {
        output.append(text, start, at - start);
        output += to;
        requireSize(output.size());
    }
    output.append(text, start);
    return output;
}
std::string trim(std::string_view text, int64_t sides) {
    constexpr std::string_view space = " \t\r\n\v\f";
    if (sides & 1) text.remove_prefix(std::min(text.find_first_not_of(space), text.size()));
    if (sides & 2) text.remove_suffix(text.size() - (text.find_last_not_of(space) + 1));
    return std::string(text);
}
std::string changeCase(std::string text, bool upper) {
    for (char& c : text) {
        if (upper && c >= 'a' && c <= 'z') c = char(c - 32);
        if (!upper && c >= 'A' && c <= 'Z') c = char(c + 32);
    }
    return text;
}
std::string repeat(const std::string& text, int64_t count) {
    if (count < 0) throw std::runtime_error("repeat count must not be negative");
    std::string output;
    if (text.empty()) return output;
    if (uint64_t(count) > maxText / text.size()) throw std::runtime_error("text is too large");
    output.reserve(text.size() * size_t(count));
    for (int64_t i = 0; i < count; ++i) output += text;
    return output;
}
CvValue points(CvContext* ctx, std::string_view text) {
    std::vector<CvValue> values;
    for (size_t at = 0; at < text.size();) {
        const size_t width = utf8Width(text, at);
        if (!width) throw std::runtime_error("invalid UTF-8");
        const auto first = static_cast<unsigned char>(text[at]);
        int64_t point = width == 1 ? first : first & (0x7f >> width);
        for (size_t i = 1; i < width; ++i) point = point << 6 | (text[at + i] & 0x3f);
        values.push_back(cv_int(point));
        at += width;
    }
    return cv_array(ctx, int(values.size()), values.data());
}
CvValue fromPoints(CvContext* ctx, const std::vector<CvValue>& points) {
    std::string text;
    for (auto value : points) {
        const int64_t c = value.i;
        if (c <= 0 || c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) return cv_array(ctx, 0, nullptr);
        if (c < 0x80)
            text += char(c);
        else {
            const int extra = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
            text += char((0xff00 >> (extra + 1) & 0xff) | c >> (6 * extra));
            for (int i = extra - 1; i >= 0; --i) text += char(0x80 | (c >> (6 * i) & 0x3f));
        }
    }
    return stringArray(ctx, std::span<const std::string>(&text, 1));
}
std::string fixed(double value, int64_t digits) {
    if (digits < 0 || digits > 100) throw std::runtime_error("decimal places must be 0 to 100");
    char buffer[512];
    auto end = std::to_chars(buffer, buffer + sizeof buffer, value, std::chars_format::fixed,
                             int(digits));
    return {buffer, end.ptr};
}

CvValue files(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    const auto& name = object(args[0]).text;
    auto invalid = [](const std::string& text) {
        return text.empty() || text.find('\0') != text.npos;
    };
    const bool pair = op == CV_StdFsRename || op == CV_StdFsCopy;
    if (invalid(name) || (pair && invalid(object(args[1]).text)))
        return resultArray(ctx, false, "invalid filesystem path");
    const fs::path path(name);
    std::error_code error;
    auto failed = [&] { return resultArray(ctx, false, name + ": " + error.message()); };
    if (op == CV_StdFsList) {
        std::vector<std::string> names;
        fs::directory_iterator entry(path, error);
        for (; !error && entry != fs::directory_iterator(); entry.increment(error))
            names.push_back(entry->path().filename().string());
        if (error) return failed();
        std::sort(names.begin(), names.end());
        names.insert(names.begin(), "ok");
        return stringArray(ctx, names);
    }
    if (op == CV_StdFsInfo) {
        const auto status = fs::status(path, error);
        if (error) return failed();
        const bool file = fs::is_regular_file(status);
        const auto size = file ? fs::file_size(path, error) : 0;
        if (error) return failed();
        const auto written = fs::last_write_time(path, error);
        if (error) return failed();
        // The offset between the two clocks is constant, but not portable in C++20 libraries.
        const auto age = fs::file_time_type::clock::now() - written;
        const auto modified = std::chrono::duration_cast<std::chrono::milliseconds>(
            (std::chrono::system_clock::now() -
             std::chrono::duration_cast<std::chrono::system_clock::duration>(age))
                .time_since_epoch());
        const std::string fields[] = {
            "ok", file ? "file" : fs::is_directory(status) ? "directory" : "other",
            std::to_string(size), std::to_string(modified.count())};
        return stringArray(ctx, fields);
    }
    if (op == CV_StdFsAppendText) {
        const auto& text = object(args[1]).text;
        std::ofstream output(path, std::ios::binary | std::ios::app);
        output.write(text.data(), std::streamsize(text.size()));
        output.close();
        if (!output) return resultArray(ctx, false, "cannot write " + name);
        return resultArray(ctx, true, std::to_string(text.size()));
    }
    const fs::path target(object(args[1]).text);
    if (op == CV_StdFsRename)
        fs::rename(path, target, error);
    else
        fs::copy_file(path, target, fs::copy_options::overwrite_existing, error);
    if (error) return failed();
    return resultArray(ctx, true, "true");
}

CvValue bytesValue(CvContext* ctx, std::span<const uint8_t> data) {
    return cv_bytes(ctx, data.size(), data.data());
}
CvValue someBytes(CvContext* ctx, std::span<const uint8_t> data) {
    struct Restore {
        CvContext* ctx;
        bool previous;
        ~Restore() { ctx->inNative = previous; }
    } restore{ctx, ctx->inNative};
    if (!ctx->inNative && ctx->heap.size() >= ctx->threshold) ctx->collect();
    ctx->inNative = true;
    auto item = bytesValue(ctx, data);
    return cv_array(ctx, 1, &item);
}
void checkCrypto(int code) {
    if (code) throw std::runtime_error("cryptographic operation failed");
}
CvValue randomBytes(CvContext* ctx, int64_t count) {
    if (count < 0 || count > 16 * 1024 * 1024)
        throw std::runtime_error("random byte count must be between 0 and 16777216");
    struct Generator {
        mbedtls_entropy_context entropy;
        mbedtls_ctr_drbg_context random;
        std::mutex mutex;
        Generator() {
            mbedtls_entropy_init(&entropy);
            mbedtls_ctr_drbg_init(&random);
            checkCrypto(mbedtls_ctr_drbg_seed(&random, mbedtls_entropy_func, &entropy, nullptr, 0));
        }
    };
    static Generator generator;
    std::vector<uint8_t> data(static_cast<size_t>(count));
    {
        std::lock_guard lock(generator.mutex);
        for (size_t at = 0; at < data.size(); at += MBEDTLS_CTR_DRBG_MAX_REQUEST)
            checkCrypto(mbedtls_ctr_drbg_random(
                &generator.random, data.data() + at,
                std::min<size_t>(MBEDTLS_CTR_DRBG_MAX_REQUEST, data.size() - at)));
    }
    auto result = bytesValue(ctx, data);
    mbedtls_platform_zeroize(data.data(), data.size());
    return result;
}

std::string_view alphabet(bool url) {
    return url ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
               : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}
std::string encode64(const std::vector<uint8_t>& data, bool url) {
    requireSize(data.size());
    const auto symbols = alphabet(url);
    std::string text;
    text.reserve((data.size() + 2) / 3 * 4);
    for (size_t at = 0; at < data.size(); at += 3) {
        const size_t left = std::min<size_t>(3, data.size() - at);
        uint32_t group = uint32_t(data[at]) << 16;
        if (left > 1) group |= uint32_t(data[at + 1]) << 8;
        if (left > 2) group |= data[at + 2];
        for (size_t i = 0; i <= left; ++i) text += symbols[group >> (18 - 6 * i) & 63];
        if (!url) text.append(3 - left, '=');
    }
    return text;
}
// Padding is required in the standard alphabet and optional in the URL form.
std::optional<std::vector<uint8_t>> decode64(std::string_view text, bool url) {
    if (!url && text.size() % 4) return std::nullopt;
    if (text.size() % 4 == 0)
        for (int i = 0; i < 2 && text.ends_with('='); ++i) text.remove_suffix(1);
    if (text.size() % 4 == 1) return std::nullopt;
    const auto symbols = alphabet(url);
    std::array<int8_t, 256> values;
    values.fill(-1);
    for (size_t i = 0; i < symbols.size(); ++i) values[uint8_t(symbols[i])] = int8_t(i);
    std::vector<uint8_t> data;
    data.reserve(text.size() / 4 * 3 + 2);
    uint32_t group = 0;
    int bits = 0;
    for (unsigned char c : text) {
        if (values[c] < 0) return std::nullopt;
        group = (group << 6 | uint32_t(values[c])) & 0xffffff;
        if ((bits += 6) >= 8) data.push_back(uint8_t(group >> (bits -= 8)));
    }
    if (group & ((1u << bits) - 1)) return std::nullopt;
    return data;
}
std::string encodeHex(const std::vector<uint8_t>& data) {
    requireSize(data.size());
    std::string text;
    text.reserve(data.size() * 2);
    for (uint8_t byte : data) {
        text += "0123456789abcdef"[byte >> 4];
        text += "0123456789abcdef"[byte & 15];
    }
    return text;
}
std::optional<std::vector<uint8_t>> decodeHex(std::string_view text) {
    if (text.size() % 2) return std::nullopt;
    std::vector<uint8_t> data;
    data.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2) {
        uint8_t byte;
        auto parsed = std::from_chars(text.data() + i, text.data() + i + 2, byte, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + i + 2) return std::nullopt;
        data.push_back(byte);
    }
    return data;
}
CvValue decoded(CvContext* ctx, const std::optional<std::vector<uint8_t>>& data) {
    return data ? someBytes(ctx, *data) : cv_array(ctx, 0, nullptr);
}
} // namespace

CvValue libraryBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    auto text = [&](int i) -> const std::string& { return object(args[i]).text; };
    auto bytes = [&](int i) -> const std::vector<uint8_t>& { return object(args[i]).bytes; };
    switch (op) {
    case CV_StdHash:
        return cv_int(hash(args[0]));
    case CV_StdTextFind:
        return cv_int(findText(text(0), text(1), args[2].i));
    case CV_StdTextFindLast: {
        const auto at = text(0).rfind(text(1));
        return cv_int(at == std::string::npos ? -1
                                              : utf8Count(std::string_view(text(0)).substr(0, at)));
    }
    case CV_StdTextMatches:
        return cv_bool(args[2].i == 0   ? text(0).starts_with(text(1))
                       : args[2].i == 1 ? text(0).ends_with(text(1))
                                        : text(0).find(text(1)) != std::string::npos);
    case CV_StdTextSplit:
        return stringArray(ctx, split(text(0), text(1)));
    case CV_StdTextJoin:
        return stringValue(ctx, join(object(args[0]).values, text(1)));
    case CV_StdTextReplace:
        return stringValue(ctx, replace(text(0), text(1), text(2)));
    case CV_StdTextTrim:
        return stringValue(ctx, trim(text(0), args[1].i));
    case CV_StdTextCase:
        return stringValue(ctx, changeCase(text(0), args[1].i != 0));
    case CV_StdTextRepeat:
        return stringValue(ctx, repeat(text(0), args[1].i));
    case CV_StdTextCompare: {
        const int order = text(0).compare(text(1));
        return cv_int(order < 0 ? -1 : order > 0);
    }
    case CV_StdTextPoints:
        return points(ctx, text(0));
    case CV_StdTextFromPoints:
        return fromPoints(ctx, object(args[0]).values);
    case CV_StdTextFixed:
        return stringValue(ctx, fixed(args[0].f, args[1].i));
    case CV_StdTan:
        return cv_float(std::tan(args[0].f));
    case CV_StdAsin:
        return cv_float(std::asin(args[0].f));
    case CV_StdAcos:
        return cv_float(std::acos(args[0].f));
    case CV_StdAtan:
        return cv_float(std::atan(args[0].f));
    case CV_StdExp:
        return cv_float(std::exp(args[0].f));
    case CV_StdLog:
        return cv_float(std::log(args[0].f));
    case CV_StdLog2:
        return cv_float(std::log2(args[0].f));
    case CV_StdLog10:
        return cv_float(std::log10(args[0].f));
    case CV_StdRound:
        return cv_float(std::round(args[0].f));
    case CV_StdTrunc:
        return cv_float(std::trunc(args[0].f));
    case CV_StdHypot:
        return cv_float(std::hypot(args[0].f, args[1].f));
    case CV_StdFmod:
        return cv_float(std::fmod(args[0].f, args[1].f));
    case CV_StdFsList:
    case CV_StdFsInfo:
    case CV_StdFsAppendText:
    case CV_StdFsRename:
    case CV_StdFsCopy:
        return files(ctx, op, args);
    case CV_StdIoReadLine: {
        std::string line;
        std::cout.flush();
        if (!std::getline(std::cin, line)) return cv_array(ctx, 0, nullptr);
        if (line.ends_with('\r')) line.pop_back();
        if (!validUtf8(line)) throw std::runtime_error("standard input is not valid UTF-8");
        return stringArray(ctx, std::span<const std::string>(&line, 1));
    }
    case CV_StdIoReadAll: {
        std::vector<uint8_t> data;
        char block[8192];
        std::cout.flush();
        while (std::cin.read(block, sizeof block) || std::cin.gcount() > 0)
            data.insert(data.end(), block, block + std::cin.gcount());
        return bytesValue(ctx, data);
    }
    case CV_StdIoWrite: {
        auto& output = args[1].i ? std::cerr : std::cout;
        output << text(0);
        output.flush();
        return cv_void();
    }
    case CV_StdTimerPoll: {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
        const bool due = now.count() >= args[0].i;
        if (!due) ctx->waitingForIO = true;
        return cv_bool(due);
    }
    case CV_StdSha256: {
        std::array<uint8_t, 32> digest;
        checkCrypto(mbedtls_sha256(bytes(0).data(), bytes(0).size(), digest.data(), 0));
        return bytesValue(ctx, digest);
    }
    case CV_StdHmacSha256: {
        std::array<uint8_t, 32> digest;
        const uint8_t none = 0;
        auto data = [&](int i) { return bytes(i).empty() ? &none : bytes(i).data(); };
        checkCrypto(mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), data(0),
                                    bytes(0).size(), data(1), bytes(1).size(), digest.data()));
        return bytesValue(ctx, digest);
    }
    case CV_StdRandomBytes:
        return randomBytes(ctx, args[0].i);
    case CV_StdBase64Encode:
        return stringValue(ctx, encode64(bytes(0), args[1].i != 0));
    case CV_StdBase64Decode:
        return decoded(ctx, decode64(text(0), args[1].i != 0));
    case CV_StdHexEncode:
        return stringValue(ctx, encodeHex(bytes(0)));
    case CV_StdHexDecode:
        return decoded(ctx, decodeHex(text(0)));
    default:
        throw std::logic_error("unknown library builtin");
    }
}
} // namespace rook::detail
