#include "transport.hpp"
#include <stdexcept>

namespace rook::net {
void Transport::connect(const std::string& host, int port) {
    resolving = resolve(host, port);
    stage = Resolving;
}
bool Transport::open() {
    using namespace std::chrono_literals;
    if (stage == Resolving) {
        if (resolving.wait_for(0s) != std::future_status::ready) return false;
        addresses = resolving.get();
    }
    if (stage == Resolving || stage == Connecting) {
        auto status = stage == Connecting ? socket.connected() : Socket::State::Failed;
        while (status == Socket::State::Failed) {
            if (next == addresses.size()) throw std::runtime_error("connection failed");
            status = socket.connect(*addresses[next++]);
        }
        stage = status == Socket::State::Pending ? Connecting : Handshake;
        if (stage == Connecting) return false;
    }
    if (stage == Handshake) {
        if (tls && !tls->handshake()) return false;
        stage = Open;
    }
    return true;
}
int Transport::send(const unsigned char* data, size_t size) {
    return tls ? tls->send(data, size) : socket.send(data, size);
}
int Transport::receive(unsigned char* data, size_t size) {
    return tls ? tls->receive(data, size) : socket.receive(data, size);
}
bool Transport::finish() {
    if (tls && !tls->shutdown()) return false;
    socket.finish();
    return true;
}
} // namespace rook::net
