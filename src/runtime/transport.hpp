#pragma once
#include "tls.hpp"

namespace rook::net {
// A TCP connection with optional TLS. It must stay at one address once opened.
class Transport {
    std::future<Addresses> resolving;
    Addresses addresses;
    size_t next = 0;
    enum { Resolving, Connecting, Handshake, Open } stage = Handshake;

  public:
    Socket socket;
    std::unique_ptr<Tls> tls;
    // An accepted socket starts at the handshake and needs no call to connect.
    void connect(const std::string& host, int port);
    bool open();
    int send(const unsigned char* data, size_t size);
    int receive(unsigned char* data, size_t size);
    // Ends the sending direction. Returns false to try again.
    bool finish();
};
} // namespace rook::net
