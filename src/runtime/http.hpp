#pragma once
#include <cstdint>
#include <llhttp.h>
#include <string>
#include <vector>

namespace rook::net {
using Strings = std::vector<std::string>;
struct Url {
    bool secure;
    std::string authority, host, target;
    int port;
    explicit Url(const std::string& url);
};
std::string request(const std::string& method, const Url&, const Strings&,
                    const std::vector<uint8_t>&);
std::string response(int64_t status, bool head, const Strings&, const std::vector<uint8_t>&);

class Message {
    llhttp_t parser{};
    llhttp_settings_t settings{};
    std::string field, value, target, body;
    Strings headers;
    size_t received = 0;
    bool head = false, complete = false;
    static Message& self(llhttp_t* p) { return *static_cast<Message*>(p->data); }

  public:
    explicit Message(bool server, bool head = false);
    Message(const Message&) = delete;
    bool read(const char* data, size_t count);
    bool isHead() const { return parser.method == HTTP_HEAD; }
    Strings take();
};
} // namespace rook::net
