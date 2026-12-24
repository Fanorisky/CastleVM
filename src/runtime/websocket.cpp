#include "websocket.hpp"
#include "json.hpp"
#include <algorithm>
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <stdexcept>

namespace rook::net {
namespace {
constexpr size_t maxMessage = 16 * 1024 * 1024, maxHandshake = 64 * 1024;
enum Opcode { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

struct ProtocolError : std::runtime_error {
    int code;
    ProtocolError(int status, const char* message) : std::runtime_error(message), code(status) {}
};
std::string base64(std::span<const unsigned char> bytes) {
    unsigned char text[64];
    size_t length = 0;
    if (mbedtls_base64_encode(text, sizeof text, &length, bytes.data(), bytes.size()))
        throw std::runtime_error("cannot encode the handshake key");
    return {reinterpret_cast<char*>(text), length};
}
std::string acceptance(const std::string& key) {
    const auto text = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[20];
    if (mbedtls_sha1(reinterpret_cast<const unsigned char*>(text.data()), text.size(), digest))
        throw std::runtime_error("cannot hash the handshake key");
    return base64(digest);
}
bool validKey(const std::string& key) {
    unsigned char bytes[18];
    size_t length = 0;
    return key.size() == 24 &&
           !mbedtls_base64_decode(bytes, sizeof bytes, &length,
                                  reinterpret_cast<const unsigned char*>(key.data()), key.size()) &&
           length == 16;
}
Strings tokens(std::string_view list) {
    Strings items;
    while (!list.empty()) {
        const auto end = std::min(list.find(','), list.size());
        auto item = list.substr(0, end);
        list.remove_prefix(std::min(end + 1, list.size()));
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1);
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.remove_suffix(1);
        if (!item.empty()) items.emplace_back(item);
    }
    return items;
}
// Joins repeated fields. The names in a parsed message are lowercase.
std::string header(const Strings& headers, std::string_view name) {
    std::string value;
    for (size_t i = 0; i < headers.size(); i += 2)
        if (headers[i] == name) value += (value.empty() ? "" : ",") + headers[i + 1];
    return value;
}
bool mentions(const Strings& headers, std::string_view name, std::string_view token) {
    return std::ranges::any_of(tokens(header(headers, name)),
                               [&](const auto& item) { return lower(item) == token; });
}
bool upgrades(const Strings& headers) {
    return mentions(headers, "upgrade", "websocket") && mentions(headers, "connection", "upgrade");
}
bool validClose(int code) {
    return (code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006) ||
           (code >= 3000 && code <= 4999);
}
std::string closePayload(int code) { return {char(code >> 8), char(code & 0xff)}; }
} // namespace

std::string Buffer::take(size_t count) {
    std::string bytes(view().substr(0, count));
    drop(count);
    return bytes;
}
void Buffer::drop(size_t count) {
    start += count;
    if (start == data.size()) {
        data.clear();
        start = 0;
    } else if (start > 65536 && start > data.size() / 2) {
        data.erase(0, start);
        start = 0;
    }
}

WebSocket::WebSocket(const Url& url, const Strings& headers, Buffer& output) : client(true) {
    unsigned char nonce[16];
    for (auto& byte : nonce) byte = static_cast<unsigned char>(random());
    key = base64(nonce);
    for (size_t i = 0; i + 1 < headers.size(); i += 2) {
        const auto name = lower(headers[i]);
        if (name == "sec-websocket-protocol")
            offered = headers[i + 1];
        else if (name.starts_with("sec-websocket-"))
            throw std::runtime_error("reserved WebSocket header");
    }
    output.append("GET " + url.target + " HTTP/1.1\r\nHost: " + url.authority + "\r\n" +
                  headerFields(headers) + "Upgrade: websocket\r\nConnection: Upgrade\r\n" +
                  "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key + "\r\n\r\n");
}
std::optional<Strings> WebSocket::handshake(const Strings& protocols, Buffer& input,
                                            Buffer& output) {
    if (joined) throw std::runtime_error("handshake already finished");
    for (;;) {
        const auto end = input.view().find("\r\n\r\n");
        if (end == std::string_view::npos ? input.size() > maxHandshake : end + 4 > maxHandshake)
            throw std::runtime_error("handshake too large");
        if (end == std::string_view::npos) return std::nullopt;
        Message message(!client, false, true);
        const auto head = input.take(end + 4);
        // An interim response such as 103 precedes the final one.
        if (!message.read(head.data(), head.size())) continue;
        auto reply = client ? confirm(message) : accept(message, protocols, output);
        joined = true;
        return reply;
    }
}
Strings WebSocket::accept(Message& request, const Strings& protocols, Buffer& output) {
    auto parts = request.take();
    const Strings headers(parts.begin() + 4, parts.end());
    const auto peerKey = header(headers, "sec-websocket-key");
    auto refuse = [&](const char* status, const char* message) {
        output.append(std::string("HTTP/1.1 ") + status +
                      "\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                      "Connection: Upgrade, close\r\nContent-Length: 0\r\n\r\n");
        throw std::runtime_error(message);
    };
    if (!upgrades(headers) || header(headers, "sec-websocket-version") != "13")
        refuse("426 Upgrade Required", "expected a WebSocket request");
    if (parts[1] != "GET" || !validKey(peerKey))
        refuse("400 Bad Request", "invalid WebSocket request");
    std::string chosen;
    for (const auto& item : tokens(header(headers, "sec-websocket-protocol")))
        if (chosen.empty() && std::ranges::find(protocols, item) != protocols.end()) chosen = item;
    output.append("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                  "Connection: Upgrade\r\nSec-WebSocket-Accept: " + acceptance(peerKey) + "\r\n" +
                  (chosen.empty() ? "" : "Sec-WebSocket-Protocol: " + chosen + "\r\n") + "\r\n");
    Strings reply{parts[2], chosen};
    reply.insert(reply.end(), headers.begin(), headers.end());
    return reply;
}
Strings WebSocket::confirm(Message& response) {
    auto parts = response.take();
    const Strings headers(parts.begin() + 3, parts.end());
    if (parts[1] != "101") throw std::runtime_error("server refused the upgrade with status " + parts[1]);
    if (!upgrades(headers) || header(headers, "sec-websocket-accept") != acceptance(key) ||
        !header(headers, "sec-websocket-extensions").empty())
        throw std::runtime_error("invalid handshake response");
    const auto chosen = header(headers, "sec-websocket-protocol");
    if (const auto allowed = tokens(offered);
        !chosen.empty() && std::ranges::find(allowed, chosen) == allowed.end())
        throw std::runtime_error("server chose a protocol that was not offered");
    Strings reply{"", chosen};
    reply.insert(reply.end(), headers.begin(), headers.end());
    return reply;
}

void WebSocket::frame(int opcode, std::string_view payload, Buffer& output) {
    std::string head{char(0x80 | opcode)};
    const int mask = client ? 0x80 : 0;
    const uint64_t size = payload.size();
    const int width = size < 126 ? 0 : size < 65536 ? 2 : 8;
    head += char(mask | (width == 0 ? int(size) : width == 2 ? 126 : 127));
    for (int i = width - 1; i >= 0; --i) head += char(size >> (8 * i) & 0xff);
    if (!client) {
        output.append(head);
        output.append(payload);
        return;
    }
    char secret[4];
    for (auto& byte : secret) byte = char(random());
    head.append(secret, 4);
    output.append(head);
    std::string masked(payload);
    for (size_t i = 0; i < masked.size(); ++i) masked[i] ^= secret[i & 3];
    output.append(masked);
}
void WebSocket::send(int opcode, std::string_view payload, Buffer& output) {
    if (!joined) throw std::runtime_error("handshake is not finished");
    if (closeSent) {
        if (opcode == Close) return;
        throw std::runtime_error("connection is closing");
    }
    if (opcode >= Close && payload.size() > 125)
        throw std::runtime_error("control message exceeds 125 bytes");
    if (payload.size() > maxMessage) throw std::runtime_error("message exceeds 16 MiB");
    frame(opcode, payload, output);
    closeSent = opcode == Close;
}
std::optional<Strings> WebSocket::receive(Buffer& input, Buffer& output) {
    if (!joined) throw std::runtime_error("handshake is not finished");
    try {
        while (!closing) {
            const auto data = input.view();
            auto byte = [&](size_t i) { return static_cast<unsigned char>(data[i]); };
            if (data.size() < 2) return std::nullopt;
            const int opcode = byte(0) & 15;
            const bool last = byte(0) & 0x80, control = opcode & 8;
            uint64_t size = byte(1) & 0x7f;
            const size_t width = size < 126 ? 0 : size == 126 ? 2 : 8;
            if (byte(0) & 0x70 || (opcode > Binary && opcode < Close) || opcode > Pong ||
                (control && (!last || width)) || bool(byte(1) & 0x80) == client)
                throw ProtocolError(1002, "invalid frame");
            if (!control && (opcode == Continuation) != (kind != 0))
                throw ProtocolError(1002, "unexpected continuation");
            size_t head = 2 + width;
            if (data.size() < head) return std::nullopt;
            if (width) {
                size = 0;
                for (size_t i = 0; i < width; ++i) size = size << 8 | byte(2 + i);
            }
            if (size > maxMessage - (control ? 0 : message.size()))
                throw ProtocolError(1009, "message exceeds 16 MiB");
            const size_t mask = head;
            if (!client) head += 4;
            if (data.size() < head + size) return std::nullopt;
            std::string payload(data.substr(head, size));
            if (!client)
                for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= data[mask + (i & 3)];
            input.drop(head + size);
            if (opcode == Ping) {
                // A peer that never reads must not grow the queue without limit.
                if (!closeSent && output.size() < 65536) frame(Pong, payload, output);
            } else if (opcode == Close) {
                int code = 1005;
                if (!payload.empty()) {
                    if (payload.size() < 2) throw ProtocolError(1002, "invalid close frame");
                    code = static_cast<unsigned char>(payload[0]) << 8 |
                           static_cast<unsigned char>(payload[1]);
                    if (!validClose(code)) throw ProtocolError(1002, "invalid close code");
                    if (!detail::validUtf8(std::string_view(payload).substr(2)))
                        throw ProtocolError(1007, "invalid UTF-8 in close reason");
                }
                if (!closeSent) send(Close, code == 1005 ? "" : closePayload(code), output);
                closing = Strings{"close", std::to_string(code),
                                  payload.size() > 2 ? payload.substr(2) : ""};
            } else if (!control) {
                if (opcode) kind = opcode;
                if (message.empty()) message = std::move(payload);
                else message += payload;
                if (!last) continue;
                Strings reply{kind == Text ? "text" : "binary", std::move(message)};
                message.clear();
                kind = 0;
                if (reply[0] == "text" && !detail::validUtf8(reply[1]))
                    throw ProtocolError(1007, "invalid UTF-8 in text message");
                return reply;
            }
        }
        return closing;
    } catch (const ProtocolError& e) {
        if (!closeSent) send(Close, closePayload(e.code), output);
        throw;
    }
}
} // namespace rook::net
