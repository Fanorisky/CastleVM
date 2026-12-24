#include "socket.hpp"
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstring>
#include <mutex>
#include <thread>
#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rook::net {
struct Address {
    sockaddr_storage data{};
    socklen_t length;
};
namespace {
#if defined(_WIN32)
using Handle = SOCKET;
constexpr Handle invalidHandle = INVALID_SOCKET;
constexpr int abortedCode = WSAECONNRESET;

void startup() {
    static std::once_flag once;
    static int status = 0;
    std::call_once(once, [] {
        WSADATA data{};
        status = WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (status) throw std::runtime_error("Winsock startup failed");
}

int lastError() { return WSAGetLastError(); }
bool pendingCode(int error) {
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEINTR;
}
std::string errorText(int error) {
    char* message = nullptr;
    DWORD size = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                    FORMAT_MESSAGE_IGNORE_INSERTS,
                                nullptr, DWORD(error), 0, reinterpret_cast<char*>(&message), 0,
                                nullptr);
    std::string text = size && message ? std::string(message, size) : "Winsock error " + std::to_string(error);
    if (message) LocalFree(message);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '.'))
        text.pop_back();
    return text;
}
void closeHandle(Handle handle) { closesocket(handle); }
Handle native(std::intptr_t fd) { return Handle(fd); }
std::intptr_t stored(Handle handle) { return std::intptr_t(handle); }
#else
using Handle = int;
constexpr Handle invalidHandle = -1;
constexpr int abortedCode = ECONNABORTED;

void startup() {}
int lastError() { return errno; }
bool pendingCode(int error) { return error == EAGAIN || error == EWOULDBLOCK || error == EINTR; }
std::string errorText(int error) { return std::strerror(error); }
void closeHandle(Handle handle) { ::close(handle); }
Handle native(std::intptr_t fd) { return int(fd); }
std::intptr_t stored(Handle handle) { return handle; }
#endif

bool pending() { return pendingCode(lastError()); }
[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + errorText(lastError()));
}
Addresses lookup(const std::string& host, int port, bool numeric) {
    startup();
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
        item->length = socklen_t(i->ai_addrlen);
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
    if (fd >= 0) closeHandle(native(fd));
}
void Socket::configure(std::intptr_t descriptor) {
    startup();
    if (fd >= 0) closeHandle(native(fd));
    fd = descriptor;
    Handle handle = native(fd);
    if (handle == invalidHandle) fail("configure socket");
#if defined(_WIN32)
    u_long mode = 1;
    if (ioctlsocket(handle, FIONBIO, &mode) != 0) fail("configure socket");
#else
    if (fcntl(handle, F_SETFD, FD_CLOEXEC) < 0 || fcntl(handle, F_SETFL, O_NONBLOCK) < 0)
        fail("configure socket");
#endif
    // Small messages must not wait for the previous acknowledgement.
    int immediate = 1;
    setsockopt(handle, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&immediate),
               sizeof immediate);
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one)) fail("SO_NOSIGPIPE");
#endif
}
int Socket::listen(const std::string& host, int port) {
    auto addresses = lookup(host, port, true);
    if (addresses.empty()) throw std::runtime_error("listen requires an IP address");
    auto address = addresses.front();
    auto* raw = reinterpret_cast<sockaddr*>(&address->data);
    configure(stored(::socket(raw->sa_family, SOCK_STREAM, 0)));
    Handle handle = native(fd);
#if !defined(_WIN32)
    // On Windows this option would let two programs share the port.
    int one = 1;
    if (setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one)) fail("listen");
#endif
    if (::bind(handle, raw, address->length) || ::listen(handle, 128) ||
        getsockname(handle, raw, &address->length))
        fail("listen");
    return ntohs(raw->sa_family == AF_INET ? reinterpret_cast<sockaddr_in*>(raw)->sin_port
                                           : reinterpret_cast<sockaddr_in6*>(raw)->sin6_port);
}
bool Socket::accept(Socket& peer) {
    Handle client = ::accept(native(fd), nullptr, nullptr);
    // A peer that left before being accepted must not stop the listener.
    if (client == invalidHandle) {
        if (pending() || lastError() == abortedCode) return false;
        fail("accept");
    }
    try {
        peer.configure(stored(client));
    } catch (const std::runtime_error&) {
        // macOS accepts such a peer but refuses its socket options.
        return false;
    }
    return true;
}
std::string Socket::peer() const {
    sockaddr_storage data{};
    socklen_t length = sizeof data;
    char host[128], port[16];
    auto* raw = reinterpret_cast<sockaddr*>(&data);
    if (getpeername(native(fd), raw, &length) ||
        getnameinfo(raw, length, host, sizeof host, port, sizeof port,
                    NI_NUMERICHOST | NI_NUMERICSERV))
        return {};
    return data.ss_family == AF_INET6 ? "[" + std::string(host) + "]:" + port
                                      : std::string(host) + ":" + port;
}
void Socket::finish() {
#if defined(_WIN32)
    ::shutdown(native(fd), SD_SEND);
#else
    ::shutdown(native(fd), SHUT_WR);
#endif
}
Socket::State Socket::connect(const Address& address) {
    configure(stored(::socket(address.data.ss_family, SOCK_STREAM, 0)));
    if (::connect(native(fd), reinterpret_cast<const sockaddr*>(&address.data), address.length) == 0)
        return State::Connected;
#if defined(_WIN32)
    int error = lastError();
    return error == WSAEWOULDBLOCK || pendingCode(error) ? State::Pending : State::Failed;
#else
    return errno == EINPROGRESS || pending() ? State::Pending : State::Failed;
#endif
}
Socket::State Socket::connected() {
    Handle handle = native(fd);
#if defined(_WIN32)
    WSAPOLLFD p{handle, POLLOUT, 0};
    int count = WSAPoll(&p, 1, 0);
    if (!count || (count < 0 && lastError() == WSAEINTR)) return State::Pending;
#else
    pollfd p{handle, POLLOUT, 0};
    int count = ::poll(&p, 1, 0);
    if (!count || (count < 0 && errno == EINTR)) return State::Pending;
#endif
    int error = 0;
    socklen_t size = sizeof error;
    if (count < 0 ||
        ::getsockopt(handle, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) || error)
        return State::Failed;
    return State::Connected;
}
int Socket::send(const unsigned char* data, size_t size) {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    int chunk = size > size_t(INT_MAX) ? INT_MAX : int(size);
    auto count = ::send(native(fd), reinterpret_cast<const char*>(data), chunk, flags);
    if (count < 0 && !pending()) fail("send");
    return int(count);
}
int Socket::receive(unsigned char* data, size_t size) {
    int chunk = size > size_t(INT_MAX) ? INT_MAX : int(size);
    auto count = ::recv(native(fd), reinterpret_cast<char*>(data), chunk, 0);
    if (count < 0 && !pending()) fail("receive");
    return int(count);
}
} // namespace rook::net
