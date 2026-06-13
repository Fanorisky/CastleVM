#include "network.hpp"
#include "http.hpp"
#include "transport.hpp"
#include "values.hpp"
#ifdef __EMSCRIPTEN__
#include "browser.hpp"
#endif
#include <algorithm>
#include <atomic>

namespace rook {
using namespace std::chrono_literals;
namespace net {
using Clock = std::chrono::steady_clock;
std::string newHandle() {
    static std::atomic<uint64_t> next = 0;
    return std::to_string(++next);
}
struct Listener {
    Socket socket;
    std::shared_ptr<Credentials> credentials;
    // Track the returned String weakly, including before the first accept.
    HeapObject* handle = nullptr;
    HeapObject* owner = nullptr;
};
struct Connection {
    Clock::time_point started = Clock::now();
    Transport link;
#ifdef __EMSCRIPTEN__
    std::unique_ptr<BrowserRequest> browser;
#endif
    HeapObject* owner;
    std::string listener;
    Message message;
    size_t sent = 0;
    std::string output;
    enum Phase { Opening, Sending, Receiving, Handling, Closing } phase;
    Connection(HeapObject* task, const std::string& server, bool head = false)
        : owner(task), listener(server), message(!server.empty(), head),
          phase(Opening) {}
    Strings poll() {
        if (Clock::now() - started > 30s) throw std::runtime_error("timeout");
#ifdef __EMSCRIPTEN__
        auto reply = browser->response();
        return reply ? std::move(*reply) : Strings{"pending"};
#endif
        if (phase == Opening) {
            if (!link.open()) return {"pending"};
            phase = listener.empty() ? Sending : Receiving;
        }
        if (phase == Sending) {
            auto* data = reinterpret_cast<const unsigned char*>(output.data()) + sent;
            auto size = std::min(output.size() - sent, size_t(16384));
            int n = link.send(data, size);
            if (n > 0) sent += size_t(n);
            if (sent < output.size()) return {"pending"};
            phase = listener.empty() ? Receiving : Closing;
        }
        if (phase == Receiving) {
            unsigned char buffer[16384];
            int n = link.receive(buffer, sizeof buffer);
            if (n < 0 || !message.read(reinterpret_cast<char*>(buffer), size_t(n)))
                return {"pending"};
            phase = Handling;
            return message.take();
        }
        if (phase == Closing) {
            if (link.tls && !link.tls->shutdown()) return {"pending"};
            return {"ok"};
        }
        throw std::runtime_error("response expected");
    }
};
} // namespace net

struct Network {
    std::unordered_map<std::string, net::Listener> listeners;
    std::unordered_map<std::string, std::unique_ptr<net::Connection>> connections;
    std::string handle() { return net::newHandle(); }
    void close(const std::string& id) {
        if (listeners.erase(id))
            std::erase_if(connections, [&](auto& entry) { return entry.second->listener == id; });
        else
            connections.erase(id);
    }
};
namespace detail {
void releaseHttp(CvContext* ctx, HeapObject* task) {
    if (!ctx->network) return;
    auto& io = *ctx->network;
    if (task) {
        std::erase_if(io.listeners, [&](const auto& entry) { return entry.second.owner == task; });
    } else {
        for (auto& [id, server] : io.listeners)
            if (server.owner && !ctx->heap.marked(server.owner)) server.owner = nullptr;
        std::erase_if(io.listeners, [ctx](const auto& entry) {
            const auto* handle = entry.second.handle;
            return handle && !ctx->heap.marked(handle);
        });
    }
    std::erase_if(io.connections, [&](const auto& entry) {
        const auto& c = *entry.second;
        const bool abandoned = task ? c.owner == task : c.owner && !ctx->heap.marked(c.owner);
        return abandoned || (!c.listener.empty() && !io.listeners.contains(c.listener));
    });
}

namespace {
net::Strings headers(CvValue array) {
    net::Strings items;
    for (auto value : valuesOf(array)) {
        if (value.tag != CV_STRING) throw std::runtime_error("expected HTTP header strings");
        items.push_back(textOf(value));
    }
    return items;
}
net::Strings perform(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    auto& io = *ctx->network;
    const auto& id = textOf(args[0]);
#ifdef __EMSCRIPTEN__
    if (op == CV_StdHttpListen || op == CV_StdHttpAccept)
        throw std::runtime_error("a browser cannot run a server");
#endif
    if (op == CV_StdHttpListen) {
        if (id.empty() || id.find('\0') != id.npos || args[1].i < 0 || args[1].i > 65535)
            throw std::runtime_error("invalid listen address");
        const auto& chain = textOf(args[2]);
        const auto& key = textOf(args[3]);
        auto handle = io.handle();
        auto& server = io.listeners[handle];
        try {
            if (!chain.empty() || !key.empty())
                server.credentials = net::serverCredentials(chain, key);
            auto port = server.socket.listen(id, int(args[1].i));
            return {"ok", handle, std::to_string(port)};
        } catch (...) {
            io.close(handle);
            throw;
        }
    }
    if (op == CV_StdHttpStart || op == CV_StdHttpAccept) {
        if (io.connections.size() >= 256) {
            // Let existing exchanges progress before accepting another peer.
            if (op == CV_StdHttpAccept && io.listeners.contains(id)) return {"pending"};
            throw std::runtime_error("connection limit reached");
        }
        std::unique_ptr<net::Connection> conn;
        if (op == CV_StdHttpStart) {
            net::Url url(textOf(args[1]));
            conn = std::make_unique<net::Connection>(activeTask(ctx), "", id == "HEAD");
            conn->output = net::request(id, url, headers(args[2]), bytesOf(args[3]));
            const auto& ca = textOf(args[4]);
#ifdef __EMSCRIPTEN__
            conn->browser = std::make_unique<net::BrowserRequest>(
                id, textOf(args[1]), headers(args[2]), bytesOf(args[3]), ca);
#else
            if (url.secure)
                conn->link.tls =
                    net::Tls::open(conn->link.socket, net::clientCredentials(ca), url.host);
            else if (!ca.empty())
                throw std::runtime_error("CA file requires https://");
            conn->link.connect(url.host, url.port);
#endif
        } else {
            auto it = io.listeners.find(id);
            if (it == io.listeners.end()) throw std::runtime_error("listener closed");
            auto& server = it->second;
            server.owner = activeTask(ctx);
            conn = std::make_unique<net::Connection>(server.owner, id);
            if (!server.socket.accept(conn->link.socket)) return {"pending"};
            if (server.credentials)
                conn->link.tls = net::Tls::open(conn->link.socket, server.credentials, "");
        }
        auto handle = io.handle();
        net::Strings result{"ok", handle};
        io.connections.emplace(handle, std::move(conn));
        return result;
    }
    auto it = io.connections.find(id);
    if (it == io.connections.end()) throw std::runtime_error("connection closed");
    auto& conn = *it->second;
    if (op == CV_StdHttpReply) {
        if (conn.phase != net::Connection::Handling || conn.listener.empty())
            throw std::runtime_error("no HTTP request to answer");
        conn.output = net::response(args[1].i, conn.message.isHead(), headers(args[2]),
                                    bytesOf(args[3]));
        conn.phase = net::Connection::Sending;
        return {"ok"};
    }
    auto result = conn.poll();
    if (result[0] != "pending" &&
        (conn.listener.empty() || conn.phase == net::Connection::Closing)) {
        if (ctx->options.profile) {
            auto& stats = ctx->metrics;
            ++stats.httpCompleted;
            stats.httpMs +=
                std::chrono::duration<double, std::milli>(net::Clock::now() - conn.started).count();
        }
        io.connections.erase(it);
    }
    return result;
}
} // namespace

CvValue httpBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    if (!ctx->network) ctx->network = std::make_shared<Network>();
    if (op == CV_StdHttpClose) {
        ctx->network->close(textOf(args[0]));
        return cv_void();
    }
    net::Strings result;
    try {
        result = perform(ctx, op, args);
    } catch (const std::runtime_error& e) {
        if (op == CV_StdHttpReply || op == CV_StdHttpPoll)
            ctx->network->connections.erase(textOf(args[0]));
        if (ctx->options.profile) ++ctx->metrics.httpErrors;
        return resultArray(ctx, false, std::string("HTTP: ") + e.what());
    }
    if (result[0] == "pending") {
        ctx->waitingForIO = true;
        return stringArray(ctx, result);
    }
    if (op != CV_StdHttpListen && op != CV_StdHttpStart && op != CV_StdHttpAccept)
        return stringArray(ctx, result);
    // stringArray may collect before allocating the returned handle. Publish
    // the weak reference afterwards and close any handle we cannot return.
    try {
        auto reply = stringArray(ctx, result);
        if (op == CV_StdHttpListen)
            ctx->network->listeners.at(result[1]).handle = &object(field(reply, 1));
        return reply;
    } catch (...) {
        ctx->network->close(result[1]);
        throw;
    }
}
} // namespace detail
} // namespace rook
