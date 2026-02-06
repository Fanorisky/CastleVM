#pragma once
#include "socket.hpp"

namespace rook::net {
struct Credentials;
std::shared_ptr<Credentials> clientCredentials(const std::string& ca);
std::shared_ptr<Credentials> serverCredentials(const std::string& chain, const std::string& key);

class Tls {
  public:
    virtual ~Tls() = default;
    static std::unique_ptr<Tls> open(Socket& socket, std::shared_ptr<Credentials> config,
                                     const std::string& hostname);
    virtual bool handshake() = 0;
    virtual int send(const unsigned char*, size_t) = 0;
    virtual int receive(unsigned char*, size_t) = 0;
    virtual bool shutdown() = 0;
};
} // namespace rook::net
