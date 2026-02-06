#include "socket.hpp"
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace rook::net {
struct Address {
    sockaddr_storage data{};
    socklen_t length;
};
namespace {
bool pending() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}
[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}
Addresses lookup(const std::string& host, int port, bool numeric) {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV | (numeric ? AI_NUMERICHOST : 0);
    addrinfo* results = nullptr;
    int error = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &results);
    if (error) {
        if (numeric) return {};
        throw std::runtime_error("DNS lookup failed: " + std::string(gai_strerror(error)));
    }
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> guard(results, freeaddrinfo);
    Addresses out;
    for (auto* i = results; i; i = i->ai_next) {
        if (i->ai_addrlen > sizeof(sockaddr_storage)) continue;
        auto item = std::make_shared<Address>();
        std::memcpy(&item->data, i->ai_addr, i->ai_addrlen);
        item->length = i->ai_addrlen;
        out.push_back(std::move(item));
    }
    return out;
}
} // namespace

std::future<Addresses> resolve(std::string host, int port) {
    std::promise<Addresses> result;
    auto ready = result.get_future();
    auto addresses = lookup(host, port, true);
    if (!addresses.empty()) {
        result.set_value(std::move(addresses));
        return ready;
    }
    // Only the resolver may block. It owns the promise and never touches the VM,
    // even if its client times out or is cancelled before getaddrinfo returns.
    static std::atomic<unsigned> active = 0;
    if (active.fetch_add(1) >= 16) {
        --active;
        throw std::runtime_error("DNS resolver busy");
    }
    try {
        std::thread([host = std::move(host), port, result = std::move(result)]() mutable {
            try {
                result.set_value(lookup(host, port, false));
            } catch (...) {
                result.set_exception(std::current_exception());
            }
            --active;
        }).detach();
    } catch (...) {
        --active;
        throw;
    }
    return ready;
}

Socket::~Socket() {
    if (fd >= 0) ::close(fd);
}
void Socket::configure(int descriptor) {
    if (fd >= 0) ::close(fd);
    fd = descriptor;
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
        fail("configure socket");
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one)) fail("SO_NOSIGPIPE");
#endif
}
int Socket::listen(const std::string& host, int port) {
    auto addresses = lookup(host, port, true);
    if (addresses.empty()) throw std::runtime_error("listen requires an IP address");
    auto address = addresses.front();
    auto* raw = reinterpret_cast<sockaddr*>(&address->data);
    configure(::socket(raw->sa_family, SOCK_STREAM, 0));
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
        ::bind(fd, raw, address->length) || ::listen(fd, 128) ||
        getsockname(fd, raw, &address->length))
        fail("listen");
    return ntohs(raw->sa_family == AF_INET ? reinterpret_cast<sockaddr_in*>(raw)->sin_port
                                           : reinterpret_cast<sockaddr_in6*>(raw)->sin6_port);
}
bool Socket::accept(Socket& peer) {
    int client = ::accept(fd, nullptr, nullptr);
    if (client < 0 && pending()) return false;
    peer.configure(client);
    return true;
}
Socket::State Socket::connect(const Address& address) {
    configure(::socket(address.data.ss_family, SOCK_STREAM, 0));
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address.data), address.length) == 0)
        return State::Connected;
    return errno == EINPROGRESS || pending() ? State::Pending : State::Failed;
}
Socket::State Socket::connected() {
    pollfd p{fd, POLLOUT, 0};
    int count = ::poll(&p, 1, 0);
    if (!count || (count < 0 && errno == EINTR)) return State::Pending;
    int error = 0;
    socklen_t size = sizeof error;
    if (count < 0 || ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) || error)
        return State::Failed;
    return State::Connected;
}
int Socket::send(const unsigned char* data, size_t size) {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    auto count = ::send(fd, data, size, flags);
    if (count < 0 && !pending()) fail("send");
    return int(count);
}
int Socket::receive(unsigned char* data, size_t size) {
    auto count = ::recv(fd, data, size, 0);
    if (count < 0 && !pending()) fail("receive");
    return int(count);
}
} // namespace rook::net
