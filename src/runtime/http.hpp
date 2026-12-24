#pragma once
#include <cstdint>
#include <llhttp.h>
#include <string>
#include <string_view>
#include <vector>

namespace rook::net {
using Strings = std::vector<std::string>;
struct Url {
    bool secure;
    std::string authority, host, target;
    int port;
    explicit Url(const std::string& url);
};
std::string lower(std::string text);
// Validates and formats header pairs that the caller may set.
std::string headerFields(const Strings&);
std::string request(const std::string& method, const Url&, const Strings&,
                    const std::vector<uint8_t>&);
std::string response(int64_t status, bool head, const Strings&, const std::vector<uint8_t>&);

class Message {
    llhttp_t parser{};
    llhttp_settings_t settings{};
    std::string field, value, target, body;
    Strings headers;
    size_t received = 0;
    bool head = false, upgrade = false, complete = false;
    static Message& self(llhttp_t* p) { return *static_cast<Message*>(p->data); }

  public:
    // With upgrade, the message ends after its headers.
    explicit Message(bool server, bool head = false, bool upgrade = false);
    Message(const Message&) = delete;
    bool read(const char* data, size_t count);
    bool isHead() const { return parser.method == HTTP_HEAD; }
    Strings take();
};
} // namespace rook::net
