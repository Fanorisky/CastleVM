#include "http.hpp"
#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <string_view>

namespace rook::net {
namespace {
constexpr size_t maxBody = 16 * 1024 * 1024, maxHeaders = 64 * 1024;
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
bool token(std::string_view text) {
    constexpr std::string_view extra = "!#$%&'*+-.^_`|~";
    return !text.empty() && std::ranges::all_of(text, [extra](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               extra.find(c) != extra.npos;
    });
}
std::string encode(std::string start, const Strings& headers, const std::vector<uint8_t>& body,
                   bool noLength, bool head) {
    require(body.size() <= maxBody, "invalid HTTP message size");
    start += headerFields(headers);
    if (!noLength) start += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    start += "Connection: close\r\n\r\n";
    require(start.size() <= maxHeaders, "HTTP headers too large");
    if (!head && !noLength && !body.empty())
        start.append(reinterpret_cast<const char*>(body.data()), body.size());
    return start;
}
} // namespace
std::string lower(std::string key) {
    for (char& c : key)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return key;
}
std::string headerFields(const Strings& headers) {
    require(headers.size() <= 256 && !(headers.size() % 2), "invalid HTTP message size");
    std::string text;
    for (size_t i = 0; i < headers.size(); i += 2) {
        auto key = lower(headers[i]);
        const auto& value = headers[i + 1];
        require(token(key) &&
                    std::ranges::none_of(
                        value, [](unsigned char c) { return (c < 32 && c != '\t') || c == 127; }),
                "invalid HTTP header");
        require(key != "host" && key != "content-length" && key != "transfer-encoding" &&
                    key != "connection" && key != "upgrade" && key != "expect" && key != "trailer",
                "reserved HTTP header");
        text += key + ": " + value + "\r\n";
    }
    return text;
}
Url::Url(const std::string& url) : secure(url.starts_with("https://")), port(secure ? 443 : 80) {
    require(secure || url.starts_with("http://"), "HTTP URL must use http:// or https://");
    require(url.size() < maxHeaders && std::ranges::none_of(url,
                                                            [](unsigned char c) {
                                                                return c <= 32 || c >= 127 ||
                                                                       c == '#' || c == '\\';
                                                            }),
            "invalid HTTP URL");
    size_t start = secure ? 8 : 7;
    auto end = url.find_first_of("/?", start);
    authority = url.substr(start, end - start);
    target = end == url.npos ? "/" : url.substr(end);
    if (target.front() == '?') target.insert(0, "/");
    require(!authority.empty() && authority.find('@') == url.npos, "invalid HTTP host");
    size_t colon;
    if (authority.front() == '[') {
        auto bracket = authority.find(']');
        require(bracket != url.npos, "invalid IPv6 address");
        host = authority.substr(1, bracket - 1);
        colon = bracket + 1;
    } else {
        colon = authority.find(':');
        host = authority.substr(0, colon);
    }
    require(!host.empty(), "empty HTTP host");
    if (colon < authority.size()) {
        require(authority[colon] == ':', "invalid HTTP authority");
        const char* last = authority.data() + authority.size();
        auto p = std::from_chars(authority.data() + colon + 1, last, port);
        require(p.ec == std::errc{} && p.ptr == last && port > 0 && port <= 65535,
                "invalid HTTP port");
    }
}
std::string request(const std::string& method, const Url& url, const Strings& headers,
                    const std::vector<uint8_t>& body) {
    require(token(method) && method != "CONNECT", "invalid HTTP method");
    return encode(method + " " + url.target + " HTTP/1.1\r\nHost: " + url.authority + "\r\n",
                  headers, body, false, false);
}
std::string response(int64_t status, bool head, const Strings& headers,
                     const std::vector<uint8_t>& body) {
    require(status >= 200 && status <= 599, "invalid HTTP response status");
    return encode("HTTP/1.1 " + std::to_string(status) + " \r\n", headers, body,
                  status == 204 || status == 304, head);
}

Message::Message(bool server, bool isHead, bool upgraded) : head(isHead), upgrade(upgraded) {
    llhttp_settings_init(&settings);
    settings.on_url = [](llhttp_t* p, const char* s, size_t n) {
        self(p).target.append(s, n);
        return 0;
    };
    settings.on_header_field = [](llhttp_t* p, const char* s, size_t n) {
        self(p).field.append(s, n);
        return 0;
    };
    settings.on_header_value = [](llhttp_t* p, const char* s, size_t n) {
        self(p).value.append(s, n);
        return 0;
    };
    settings.on_header_value_complete = [](llhttp_t* p) {
        auto& m = self(p);
        if (m.headers.size() >= 256) return -1;
        m.headers.push_back(lower(m.field));
        m.headers.push_back(std::move(m.value));
        m.field.clear();
        m.value.clear();
        return 0;
    };
    settings.on_headers_complete = [](llhttp_t* p) {
        if ((p->upgrade && !self(p).upgrade) || p->http_major != 1 || p->http_minor > 1) return -1;
        if (p->type == HTTP_REQUEST) {
            auto& m = self(p);
            int hosts = 0;
            for (size_t i = 0; i < m.headers.size(); i += 2) {
                if (m.headers[i] == "host" && (++hosts > 1 || m.headers[i + 1].empty())) return -1;
            }
            if (!hosts && p->http_minor) return -1;
        }
        const bool interim = p->type == HTTP_RESPONSE && p->status_code < 200 && p->status_code != 101;
        if (self(p).upgrade && !interim) {
            self(p).complete = true;
            return int(HPE_PAUSED);
        }
        return self(p).head ? 1 : 0;
    };
    settings.on_body = [](llhttp_t* p, const char* s, size_t n) {
        auto& m = self(p);
        if (n > maxBody - m.body.size()) return -1;
        m.body.append(s, n);
        return 0;
    };
    settings.on_message_complete = [](llhttp_t* p) {
        auto& m = self(p);
        if (p->type == HTTP_RESPONSE && p->status_code < 200 && p->status_code != 101) {
            m.headers.clear();
            return 0;
        }
        m.complete = true;
        return int(HPE_PAUSED);
    };
    llhttp_init(&parser, server ? HTTP_REQUEST : HTTP_RESPONSE, &settings);
    parser.data = this;
}
bool Message::read(const char* data, size_t count) {
    received += count;
    auto result = count ? llhttp_execute(&parser, data, count) : llhttp_finish(&parser);
    require(received - body.size() <= maxHeaders, "HTTP metadata too large");
    require((result == HPE_OK || (complete && result == HPE_PAUSED)) && (count || complete),
            "invalid or incomplete HTTP message");
    return complete;
}
Strings Message::take() {
    Strings reply{"ok"};
    if (parser.type == HTTP_REQUEST) {
        reply.emplace_back(llhttp_method_name(llhttp_method_t(parser.method)));
        reply.push_back(std::move(target));
    } else
        reply.push_back(std::to_string(parser.status_code));
    reply.push_back(std::move(body));
    for (auto& h : headers)
        reply.push_back(std::move(h));
    return reply;
}
} // namespace rook::net
