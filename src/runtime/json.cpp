#include "json.hpp"
#include <cstdint>

namespace rook::detail {
namespace {
size_t utf8Width(std::string_view text, size_t offset) {
    auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
    unsigned char first = byte(offset);
    if (first <= 0x7f) return 1;
    if (first < 0xc2 || first > 0xf4) return 0;
    size_t width = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
    if (text.size() - offset < width) return 0;
    unsigned char second = byte(offset + 1);
    if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
        (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
        return 0;
    for (size_t i = 1; i < width; ++i)
        if ((byte(offset + i) & 0xc0) != 0x80) return 0;
    return width;
}

void appendUtf8(std::string& output, uint32_t scalar) {
    if (scalar < 0x80) {
        output += static_cast<char>(scalar);
        return;
    }
    if (scalar >= 0x10000) {
        output += static_cast<char>(0xf0 | (scalar >> 18));
        output += static_cast<char>(0x80 | ((scalar >> 12) & 0x3f));
    } else if (scalar >= 0x800) {
        output += static_cast<char>(0xe0 | (scalar >> 12));
    } else {
        output += static_cast<char>(0xc0 | (scalar >> 6));
        output += static_cast<char>(0x80 | (scalar & 0x3f));
        return;
    }
    output += static_cast<char>(0x80 | ((scalar >> 6) & 0x3f));
    output += static_cast<char>(0x80 | (scalar & 0x3f));
}

bool digit(char ch) {
    return ch >= '0' && ch <= '9';
}

size_t numberEnd(std::string_view text) {
    size_t at = 0;
    auto peek = [&] { return at < text.size() ? text[at] : '\0'; };
    auto digits = [&] {
        size_t start = at;
        while (digit(peek())) ++at;
        return start != at;
    };
    if (peek() == '-') ++at;
    if (peek() == '0')
        ++at;
    else if (!digits())
        return std::string_view::npos;
    if (peek() == '.') {
        ++at;
        if (!digits()) return std::string_view::npos;
    }
    if (peek() == 'e' || peek() == 'E') {
        ++at;
        if (peek() == '+' || peek() == '-') ++at;
        if (!digits()) return std::string_view::npos;
    }
    return at;
}

struct SyntaxError {
    size_t offset;
    const char* message;
};

struct Scanner {
    std::string_view text;
    size_t at = 0;

    [[noreturn]] void fail(const char* message) const { throw SyntaxError{at, message}; }

    bool consume(std::string_view prefix) {
        if (!text.substr(at).starts_with(prefix)) return false;
        at += prefix.size();
        return true;
    }

    uint32_t hexQuad() {
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            if (at == text.size()) fail("incomplete Unicode escape");
            char ch = text[at];
            unsigned digitValue;
            if (digit(ch))
                digitValue = ch - '0';
            else if (ch >= 'a' && ch <= 'f')
                digitValue = ch - 'a' + 10;
            else if (ch >= 'A' && ch <= 'F')
                digitValue = ch - 'A' + 10;
            else
                fail("invalid Unicode escape");
            value = (value << 4) | digitValue;
            ++at;
        }
        return value;
    }

    void escape(std::string& output) {
        if (at == text.size()) fail("incomplete string escape");
        switch (text[at++]) {
        case '"': output += '"'; break;
        case '\\': output += '\\'; break;
        case '/': output += '/'; break;
        case 'b': output += '\b'; break;
        case 'f': output += '\f'; break;
        case 'n': output += '\n'; break;
        case 'r': output += '\r'; break;
        case 't': output += '\t'; break;
        case 'u': {
            uint32_t value = hexQuad();
            if (value >= 0xd800 && value <= 0xdbff) {
                if (!consume("\\u")) fail("expected low surrogate");
                uint32_t low = hexQuad();
                if (low < 0xdc00 || low > 0xdfff) fail("expected low surrogate");
                value = 0x10000 + ((value - 0xd800) << 10) + (low - 0xdc00);
            } else if (value >= 0xdc00 && value <= 0xdfff) {
                fail("unexpected low surrogate");
            }
            appendUtf8(output, value);
            break;
        }
        default: fail("invalid string escape");
        }
    }

    std::string quoted() {
        std::string output;
        ++at; // Opening quote.
        while (at < text.size()) {
            unsigned char ch = text[at];
            if (ch == '"') {
                ++at;
                return output;
            }
            if (ch == '\\') {
                ++at;
                escape(output);
                continue;
            }
            if (ch < 0x20) fail("unescaped control character");
            size_t width = utf8Width(text, at);
            if (!width) fail("invalid UTF-8 in string");
            output.append(text.substr(at, width));
            at += width;
        }
        fail("unterminated string");
    }

    void token(std::vector<std::string>& tokens) {
        char ch = text[at];
        const auto start = at;
        std::string_view kind;
        if (std::string_view("[]{}:,").find(ch) != std::string_view::npos) {
            ++at;
            kind = text.substr(start, 1);
        } else if (ch == '"') {
            tokens.emplace_back("text");
            tokens.push_back(quoted());
            return;
        } else if (consume("true") || consume("false") || consume("null")) {
            kind = text.substr(start, at - start);
        } else if (ch == '-' || digit(ch)) {
            size_t width = numberEnd(text.substr(at));
            if (width == std::string_view::npos) fail("invalid number");
            at += width;
            tokens.emplace_back("number");
            tokens.emplace_back(text.substr(start, width));
            return;
        } else {
            fail("unexpected character");
        }
        tokens.emplace_back(kind);
        tokens.emplace_back();
    }
};
} // namespace

bool validUtf8(std::string_view text) {
    for (size_t offset = 0; offset < text.size();) {
        size_t width = utf8Width(text, offset);
        if (!width) return false;
        offset += width;
    }
    return true;
}

bool jsonNumber(std::string_view text) {
    return numberEnd(text) == text.size();
}

std::vector<std::string> jsonTokens(std::string_view text) {
    // A status followed by (kind, payload) pairs. Punctuation and literals
    // use their own spelling as the kind, with an empty payload.
    std::vector<std::string> tokens{"ok"};
    Scanner scanner{text};
    try {
        while (scanner.at < text.size()) {
            if (std::string_view(" \t\r\n").find(text[scanner.at]) != std::string_view::npos)
                ++scanner.at;
            else
                scanner.token(tokens);
        }
    } catch (const SyntaxError& error) {
        return {"error", std::string(error.message) + " at byte " + std::to_string(error.offset)};
    }
    return tokens;
}

std::optional<std::string> quoteJson(std::string_view text) {
    if (!validUtf8(text)) return std::nullopt;
    static constexpr char hex[] = "0123456789abcdef";
    std::string output;
    output.reserve(text.size() + 2);
    output += '"';
    for (unsigned char ch : text) {
        if (ch == '"' || ch == '\\') {
            output += '\\';
            output += static_cast<char>(ch);
        } else if (ch < 0x20) {
            output += "\\u00";
            output += hex[ch >> 4];
            output += hex[ch & 15];
        } else {
            output += static_cast<char>(ch);
        }
    }
    output += '"';
    return output;
}
} // namespace rook::detail
