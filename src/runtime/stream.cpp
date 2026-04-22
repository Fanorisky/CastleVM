#include "network.hpp"
#include "transport.hpp"
#include "values.hpp"
#include "websocket.hpp"
#include <chrono>
#ifdef __EMSCRIPTEN__
#include "browser.hpp"
#endif

namespace rook {
using namespace std::chrono_literals;
namespace net {
namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t maxQueued = 64 * 1024 * 1024, maxPoll = 1024 * 1024, maxConnections = 256;
} // namespace

struct StreamListener {
    Socket socket;
    std::shared_ptr<Credentials> credentials;
    HeapObject* handle = nullptr;
};
struct Stream {
    Clock::time_point started = Clock::now();
    Transport link;
    // The returned String is tracked weakly. The task owns a client until it connects.
    HeapObject *handle = nullptr, *owner = nullptr;
    Buffer input, output;
    std::unique_ptr<WebSocket> socket;
#ifdef __EMSCRIPTEN__
    std::unique_ptr<BrowserSocket> browser;
#endif
    std::string failure;
    size_t chunk = 0;
    bool opened = false, ended = false, finishing = false, finished = false;

    bool open() {
        if (opened) return true;
        if (Clock::now() - started > 30s) throw std::runtime_error("timeout");
        opened = link.open();
        if (opened) owner = nullptr;
        return opened;
    }
    bool flush() {
        for (size_t total = 0; output.size() && total < maxPoll;) {
            // TLS must retry an unfinished write with the same size.
            if (!chunk) chunk = std::min(output.size(), size_t(16384));
            const int count = link.send(
                reinterpret_cast<const unsigned char*>(output.view().data()), chunk);
            if (count <= 0) return false;
            output.drop(size_t(count));
            total += size_t(count);
            chunk = 0;
        }
        if (output.size()) return false;
        if (finishing && !finished) finished = link.finish();
        return finished == finishing;
    }
    bool fill() {
        if (!failure.empty()) throw std::runtime_error(failure);
        bool progress = false;
        for (size_t total = 0; !ended && total < maxPoll;) {
            unsigned char buffer[16384];
            int count;
            try {
                count = link.receive(buffer, sizeof buffer);
            } catch (const std::runtime_error& e) {
                // Deliver what arrived first. The next read reports the failure.
                if (!progress) throw;
                failure = e.what();
                break;
            }
            if (count < 0) break;
            progress = true;
            ended = !count;
            input.append({reinterpret_cast<char*>(buffer), size_t(count)});
            total += size_t(count);
        }
        return progress;
    }
    void write(std::string_view data) {
        if (finishing) throw std::runtime_error("the sending side is closed");
        if (data.size() > maxQueued - std::min(maxQueued, output.size()))
            throw std::runtime_error("too much unsent data");
        output.append(data);
    }
    enum Mode { Any, Exact, Line };
    std::optional<Strings> extract(size_t count, int64_t mode) {
        const auto data = input.view();
        if (mode == Line) {
            const auto end = data.substr(0, count + 1).find('\n');
            if (end == data.npos) {
                if (data.size() > count) throw std::runtime_error("line is too long");
                if (!ended) return std::nullopt;
                if (data.empty()) return Strings{"end"};
                return Strings{"ok", input.take(data.size())};
            }
            auto line = input.take(end + 1);
            line.pop_back();
            if (line.ends_with('\r')) line.pop_back();
            return Strings{"ok", std::move(line)};
        }
        if (mode == Exact ? data.size() >= count : !data.empty() || ended)
            return Strings{"ok", input.take(std::min(count, data.size()))};
        if (ended) throw std::runtime_error("connection closed before enough data arrived");
        return std::nullopt;
    }
    // Runs an extraction on buffered input first, then once more after reading.
    template <class Extract>
    Strings receive(Extract extract, bool delivered = false) {
        if (!open()) return {"pending"};
        auto reply = extract();
        if (!reply && fill()) reply = extract();
        // Send what the extraction queued, such as a pong. A peer that already
        // left must not hide the data it sent before.
        try {
            flush();
        } catch (const std::runtime_error&) {
            if (!reply || delivered) throw;
        }
        return reply ? std::move(*reply) : Strings{"pending"};
    }
};
} // namespace net

struct Streams {
    std::unordered_map<std::string, net::StreamListener> listeners;
    std::unordered_map<std::string, std::unique_ptr<net::Stream>> streams;
    void close(const std::string& id) {
        if (listeners.erase(id)) return;
        auto it = streams.find(id);
        if (it == streams.end()) return;
        auto stream = std::move(it->second);
        streams.erase(it);
        try {
            // Best effort. A caller that needs delivery awaits its writes first.
            stream->finishing = true;
            if (stream->opened) stream->flush();
        } catch (const std::runtime_error&) {
        }
    }
};

namespace detail {
void releaseStreams(CvContext* ctx, HeapObject* task) {
    auto abandoned = [&](const auto& item) { return item.handle && !item.handle->marked; };
    auto& io = *ctx->streams;
    if (!task)
        for (auto& [id, stream] : io.streams)
            if (stream->owner && !stream->owner->marked) stream->owner = nullptr;
    std::erase_if(io.streams, [&](const auto& entry) {
        return task ? entry.second->owner == task : abandoned(*entry.second);
    });
    if (!task) std::erase_if(io.listeners, [&](const auto& entry) { return abandoned(entry.second); });
}

namespace {
net::Strings strings(CvValue array) {
    net::Strings items;
    for (auto value : object(array).values) items.push_back(object(value).text);
    return items;
}
std::string_view view(CvValue bytes) {
    const auto& data = object(bytes).bytes;
    return {reinterpret_cast<const char*>(data.data()), data.size()};
}
net::Strings add(Streams& io, std::unique_ptr<net::Stream> stream) {
    auto handle = net::newHandle();
    io.streams.emplace(handle, std::move(stream));
    return {"ok", std::move(handle)};
}
net::Strings connect(CvContext* ctx, std::unique_ptr<net::Stream> stream, const std::string& host,
                     int port, bool secure, const std::string& ca) {
    if (ctx->streams->streams.size() >= net::maxConnections)
        throw std::runtime_error("connection limit reached");
    if (secure)
        stream->link.tls = net::Tls::open(stream->link.socket, net::clientCredentials(ca), host);
    else if (!ca.empty())
        throw std::runtime_error("a CA file requires TLS");
    stream->owner = activeTask(ctx);
    stream->link.connect(host, port);
    return add(*ctx->streams, std::move(stream));
}
#ifdef __EMSCRIPTEN__
net::Strings performInBrowser(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    auto& io = *ctx->streams;
    const auto& id = object(args[0]).text;
    if (op == CV_StdWsConnect) {
        if (io.streams.size() >= net::maxConnections)
            throw std::runtime_error("connection limit reached");
        auto stream = std::make_unique<net::Stream>();
        stream->browser = std::make_unique<net::BrowserSocket>(id, strings(args[1]),
                                                               object(args[2]).text);
        stream->owner = activeTask(ctx);
        return add(io, std::move(stream));
    }
    if (op == CV_StdTcpConnect || op == CV_StdTcpListen || op == CV_StdTcpAccept)
        throw std::runtime_error("a browser only supports WebSocket clients");
    auto it = io.streams.find(id);
    if (it == io.streams.end()) throw std::runtime_error("connection closed");
    auto& stream = *it->second;
    std::optional<net::Strings> reply;
    switch (op) {
    case CV_StdWsHandshake:
        if (net::Clock::now() - stream.started > 30s) throw std::runtime_error("timeout");
        reply = stream.browser->handshake();
        if (reply) {
            stream.owner = nullptr;
            reply->insert(reply->begin(), "ok");
        }
        break;
    case CV_StdWsReceive: reply = stream.browser->receive(); break;
    case CV_StdWsSend:
        stream.browser->send(int(args[1].i), view(args[2]));
        return {"ok"};
    case CV_StdTcpFlush:
        if (stream.browser->flushed()) return {"ok"};
        break;
    default: throw std::runtime_error("the connection uses WebSocket messages");
    }
    return reply ? std::move(*reply) : net::Strings{"pending"};
}
#endif
[[maybe_unused]] net::Strings perform(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    auto& io = *ctx->streams;
    const auto& id = object(args[0]).text;
    auto address = [&](int64_t port, int64_t lowest) {
        if (id.empty() || id.find('\0') != id.npos || port < lowest || port > 65535)
            throw std::runtime_error("invalid address");
        return int(port);
    };
    if (op == CV_StdTcpListen) {
        const int port = address(args[1].i, 0);
        const auto &chain = object(args[2]).text, &key = object(args[3]).text;
        auto handle = net::newHandle();
        auto& server = io.listeners[handle];
        try {
            if (!chain.empty() || !key.empty())
                server.credentials = net::serverCredentials(chain, key);
            return {"ok", handle, std::to_string(server.socket.listen(id, port))};
        } catch (...) {
            io.listeners.erase(handle);
            throw;
        }
    }
    if (op == CV_StdTcpConnect) {
        const int port = address(args[1].i, 1);
        return connect(ctx, std::make_unique<net::Stream>(), id, port, args[2].i,
                       object(args[3]).text);
    }
    if (op == CV_StdWsConnect) {
        const bool secure = id.starts_with("wss://");
        if (!secure && !id.starts_with("ws://"))
            throw std::runtime_error("URL must use ws:// or wss://");
        const net::Url url((secure ? "https://" : "http://") + id.substr(secure ? 6 : 5));
        auto stream = std::make_unique<net::Stream>();
        stream->socket = std::make_unique<net::WebSocket>(url, strings(args[1]), stream->output);
        return connect(ctx, std::move(stream), url.host, url.port, secure, object(args[2]).text);
    }
    if (op == CV_StdTcpAccept) {
        auto it = io.listeners.find(id);
        if (it == io.listeners.end()) throw std::runtime_error("listener closed");
        if (io.streams.size() >= net::maxConnections) return {"pending"};
        auto stream = std::make_unique<net::Stream>();
        auto& socket = stream->link.socket;
        if (!it->second.socket.accept(socket)) return {"pending"};
        if (it->second.credentials)
            stream->link.tls = net::Tls::open(socket, it->second.credentials, "");
        else
            stream->opened = true;
        auto peer = socket.peer();
        auto reply = add(io, std::move(stream));
        reply.push_back(std::move(peer));
        return reply;
    }
    auto it = io.streams.find(id);
    if (it == io.streams.end()) throw std::runtime_error("connection closed");
    auto& stream = *it->second;
    auto framed = [&]() -> net::WebSocket& {
        if (!stream.socket) throw std::runtime_error("not a WebSocket connection");
        return *stream.socket;
    };
    switch (op) {
    case CV_StdTcpRead: {
        if (stream.socket) throw std::runtime_error("the connection uses WebSocket messages");
        if (args[1].i < 1) throw std::runtime_error("read size must be positive");
        return stream.receive([&] { return stream.extract(size_t(args[1].i), args[2].i); });
    }
    case CV_StdTcpWrite:
        if (stream.socket) throw std::runtime_error("the connection uses WebSocket messages");
        stream.write(view(args[1]));
        return {"ok"};
    case CV_StdTcpFlush:
        if (args[1].i) stream.finishing = true;
        if (!stream.open() || !stream.flush()) return {"pending"};
        return {"ok"};
    case CV_StdWsHandshake: {
        if (!stream.socket) {
            stream.socket = std::make_unique<net::WebSocket>();
            stream.started = net::Clock::now();
        }
        if (net::Clock::now() - stream.started > 30s) throw std::runtime_error("timeout");
        if (!stream.open() || (stream.output.size() && !stream.flush())) return {"pending"};
        auto reply = stream.receive([&]() -> std::optional<net::Strings> {
            auto done = framed().handshake(strings(args[1]), stream.input, stream.output);
            if (!done && stream.ended)
                throw std::runtime_error("connection closed during the handshake");
            return done;
        }, true);
        if (stream.socket->open()) reply.insert(reply.begin(), "ok");
        return reply;
    }
    case CV_StdWsReceive:
        return stream.receive([&]() -> std::optional<net::Strings> {
            auto message = framed().receive(stream.input, stream.output);
            if (!message && stream.ended)
                throw std::runtime_error("connection closed without a close frame");
            return message;
        });
    case CV_StdWsSend:
        if (stream.output.size() >= net::maxQueued) throw std::runtime_error("too much unsent data");
        framed().send(int(args[1].i), view(args[2]), stream.output);
        return {"ok"};
    default: throw std::runtime_error("unknown operation");
    }
}
} // namespace

CvValue streamBuiltin(CvContext* ctx, CvBuiltin op, const CvValue* args) {
    if (!ctx->streams) ctx->streams = std::make_shared<Streams>();
    auto& io = *ctx->streams;
    if (op == CV_StdTcpClose) {
        io.close(object(args[0]).text);
        return cv_void();
    }
    net::Strings result;
    try {
#ifdef __EMSCRIPTEN__
        result = performInBrowser(ctx, op, args);
#else
        result = perform(ctx, op, args);
#endif
    } catch (const std::runtime_error& e) {
        // A failed transfer leaves the byte stream in an unknown state.
        if (op == CV_StdTcpRead || op == CV_StdTcpFlush || op == CV_StdWsHandshake ||
            op == CV_StdWsReceive)
            io.close(object(args[0]).text);
        return resultArray(ctx, false,
                           std::string(op >= CV_StdWsConnect ? "WebSocket: " : "TCP: ") + e.what());
    }
    if (result[0] == "pending") ctx->waitingForIO = true;
    const bool listens = op == CV_StdTcpListen;
    if (result[0] == "pending" ||
        !(listens || op == CV_StdTcpConnect || op == CV_StdTcpAccept || op == CV_StdWsConnect))
        return stringArray(ctx, result);
    // As with HTTP, publish the weak reference once the handle String exists.
    try {
        auto reply = stringArray(ctx, result);
        auto* handle = &object(item(reply, 1));
        if (listens) io.listeners.at(result[1]).handle = handle;
        else io.streams.at(result[1])->handle = handle;
        return reply;
    } catch (...) {
        io.close(result[1]);
        throw;
    }
}
} // namespace detail
} // namespace rook
