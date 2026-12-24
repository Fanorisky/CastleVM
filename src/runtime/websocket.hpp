#pragma once
#include "http.hpp"
#include <optional>
#include <random>
#include <span>

namespace rook::net {
// Bytes that are appended at the end and consumed from the front.
class Buffer {
    std::string data;
    size_t start = 0;

  public:
    std::string_view view() const { return std::string_view(data).substr(start); }
    size_t size() const { return data.size() - start; }
    void append(std::string_view bytes) { data += bytes; }
    std::string take(size_t count);
    void drop(size_t count);
};

// Handshake and framing from RFC 6455, independent of the transport.
class WebSocket {
    bool client, joined = false;
    std::string key, offered, message;
    int kind = 0; // Opcode of the message being assembled.
    std::random_device random;
    std::optional<Strings> closing;
    bool closeSent = false;
    void frame(int opcode, std::string_view payload, Buffer& output);
    Strings accept(Message&, const Strings& protocols, Buffer& output);
    Strings confirm(Message&);

  public:
    // A server socket waits for the peer's request.
    WebSocket() : client(false) {}
    WebSocket(const Url&, const Strings& headers, Buffer& output);
    bool open() const { return joined; }
    // Returns {target, protocol, header, value, ...} once the handshake finishes.
    std::optional<Strings> handshake(const Strings& protocols, Buffer& input, Buffer& output);
    // Returns {"text" or "binary", payload} or {"close", code, reason}. Answers
    // pings and close frames through output.
    std::optional<Strings> receive(Buffer& input, Buffer& output);
    void send(int opcode, std::string_view payload, Buffer& output);
};
} // namespace rook::net
