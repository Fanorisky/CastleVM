#pragma once
#include "http.hpp"
#include <optional>

namespace rook::net {
// A WebSocket client that the browser runs. It frames messages, answers pings, and checks
// certificates. Its events only arrive while the program yields to the page.
class BrowserSocket {
    int id = 0;
    bool closing = false;

  public:
    BrowserSocket(const std::string& url, const Strings& headers, const std::string& ca);
    BrowserSocket(const BrowserSocket&) = delete;
    BrowserSocket& operator=(const BrowserSocket&) = delete;
    ~BrowserSocket();
    // These match WebSocket, except that nullopt means the next event has not arrived.
    std::optional<Strings> handshake();
    std::optional<Strings> receive();
    void send(int opcode, std::string_view payload);
    bool flushed() const;
};
// Lets the page handle events when the build can suspend WebAssembly.
bool pausePage(int milliseconds);
} // namespace rook::net
