#pragma once

#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace rook::net {
struct Address;
using Addresses = std::vector<std::shared_ptr<Address>>;
std::future<Addresses> resolve(std::string host, int port);

// All socket operations are nonblocking. A negative byte count means try again.
class Socket {
    std::intptr_t fd = -1;
    void configure(std::intptr_t descriptor);

  public:
    Socket() = default;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket();
    int listen(const std::string& host, int port);
    bool accept(Socket& peer);
    // Numeric address and port of the other side.
    std::string peer() const;
    // Ends the sending direction.
    void finish();
    enum class State { Connected, Pending, Failed };
    State connect(const Address& address);
    State connected();
    int send(const unsigned char* data, size_t size);
    int receive(unsigned char* data, size_t size);
};
} // namespace rook::net
