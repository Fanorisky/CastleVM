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
// A request that the browser runs with fetch. It follows redirects, adds its own headers and
// reads other sites only when they allow it.
class BrowserRequest {
    int id = 0;

  public:
    BrowserRequest(const std::string& method, const std::string& url, const Strings& headers,
                   const std::vector<uint8_t>& body, const std::string& ca);
    BrowserRequest(const BrowserRequest&) = delete;
    BrowserRequest& operator=(const BrowserRequest&) = delete;
    ~BrowserRequest();
    // The status, body and header pairs after "ok", or nullopt until the response has arrived.
    std::optional<Strings> response();
};
// Lets the page handle events when the build can suspend WebAssembly.
bool pausePage(int milliseconds);
} // namespace rook::net
