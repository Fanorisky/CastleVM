#include "browser.hpp"
#include <algorithm>
#include <cstdlib>
#include <emscripten.h>
#include <stdexcept>

EM_JS_DEPS(castle_browser, "$UTF8ToString,$stringToUTF8");

EM_JS(int, castleSocketOpen, (const char* address, const char* protocols), {
    const all = globalThis.__castleSockets || (globalThis.__castleSockets = {next : 1, items : new Map()});
    const item = {events : [], bytes : 0, opened : false, socket : null};
    const add = (kind, data, code) => item.events.push({kind, data, code});
    const text = (value) => new TextEncoder().encode(value);
    const fail = (reason) => {
        const socket = item.socket;
        if (socket) {
            socket.onmessage = socket.onclose = null;
            socket.close();
        }
        add(-1, text(reason), 0);
    };
    const id = all.next++;
    all.items.set(id, item);
    try {
        const names = UTF8ToString(protocols).split(',').map((name) => name.trim()).filter(Boolean);
        const socket = item.socket = new WebSocket(UTF8ToString(address), names);
        socket.binaryType = 'arraybuffer';
        socket.onopen = () => { item.opened = true; };
        socket.onmessage = ({data}) => {
            const isText = typeof data === 'string';
            const bytes = isText ? text(data) : new Uint8Array(data);
            if (bytes.length > 16777216) return fail('message exceeds 16 MiB');
            if (item.bytes + bytes.length > 67108864) return fail('too much unread data');
            item.bytes += bytes.length;
            add(isText ? 1 : 2, bytes, 0);
        };
        socket.onclose = ({code, reason}) => {
            if (!item.opened) fail('the browser could not connect');
            else if (code === 1006) fail('connection closed without a close frame');
            else add(8, text(reason), code);
        };
    } catch (error) {
        add(-1, text(error.message), 0);
    }
    return id;
});
EM_JS(int, castleSocketReady, (int id), {
    return globalThis.__castleSockets.items.get(id).opened;
});
EM_JS(char*, castleSocketProtocol, (int id), {
    const name = globalThis.__castleSockets.items.get(id).socket.protocol;
    const pointer = _malloc(name.length + 1);
    stringToUTF8(name, pointer, name.length + 1);
    return pointer;
});
EM_JS(int, castleSocketNext, (int id, int* size, int* code), {
    const event = globalThis.__castleSockets.items.get(id).events[0];
    if (!event) return 0;
    HEAP32[size >> 2] = event.data.length;
    HEAP32[code >> 2] = event.code;
    return event.kind;
});
EM_JS(void, castleSocketTake, (int id, char* target), {
    const item = globalThis.__castleSockets.items.get(id);
    const event = item.events[0];
    HEAPU8.set(event.data, target);
    if (event.kind < 1 || event.kind > 2) return;
    item.events.shift();
    item.bytes -= event.data.length;
});
EM_JS(int, castleSocketSend, (int id, int binary, const char* data, int size), {
    const socket = globalThis.__castleSockets.items.get(id).socket;
    if (socket.readyState !== 1) return 1;
    if (socket.bufferedAmount + size > 67108864) return 2;
    const bytes = HEAPU8.slice(data, data + size);
    socket.send(binary ? bytes : new TextDecoder('utf-8', {ignoreBOM : true}).decode(bytes));
    return 0;
});
EM_JS(int, castleSocketQueued, (int id), {
    const socket = globalThis.__castleSockets.items.get(id).socket;
    return socket && socket.readyState === 1 ? Math.min(socket.bufferedAmount, 0x7fffffff) : 0;
});
EM_JS(void, castleSocketClose, (int id, int code, const char* reason), {
    const socket = globalThis.__castleSockets.items.get(id).socket;
    // Pages may only send 1000 and the codes for applications.
    if (code === 1000 || code >= 3000) socket.close(code, UTF8ToString(reason));
    else socket.close();
});
EM_JS(void, castleSocketFree, (int id), {
    const all = globalThis.__castleSockets.items;
    const socket = all.get(id).socket;
    if (socket) {
        socket.onopen = socket.onmessage = socket.onclose = null;
        socket.close();
    }
    all.delete(id);
});

namespace rook::net {
BrowserSocket::BrowserSocket(const std::string& url, const Strings& headers, const std::string& ca) {
    if (!ca.empty()) throw std::runtime_error("a browser cannot use a CA file");
    std::string protocols;
    for (size_t i = 0; i + 1 < headers.size(); i += 2) {
        if (lower(headers[i]) != "sec-websocket-protocol")
            throw std::runtime_error("a browser cannot send the header " + headers[i]);
        protocols += headers[i + 1] + ",";
    }
    id = castleSocketOpen(url.c_str(), protocols.c_str());
}
BrowserSocket::~BrowserSocket() {
    castleSocketFree(id);
}
std::optional<Strings> BrowserSocket::handshake() {
    if (!castleSocketReady(id)) {
        receive();
        return std::nullopt;
    }
    char* name = castleSocketProtocol(id);
    Strings reply{"", name};
    std::free(name);
    return reply;
}
std::optional<Strings> BrowserSocket::receive() {
    int size = 0, code = 0;
    const int kind = castleSocketNext(id, &size, &code);
    if (!kind) return std::nullopt;
    std::string data(size_t(size), '\0');
    castleSocketTake(id, data.data());
    if (kind < 0) throw std::runtime_error(data);
    if (kind == 8) return Strings{"close", std::to_string(code), std::move(data)};
    return Strings{kind == 1 ? "text" : "binary", std::move(data)};
}
void BrowserSocket::send(int opcode, std::string_view payload) {
    if (!castleSocketReady(id)) throw std::runtime_error("handshake is not finished");
    if (opcode == 8) {
        if (closing) return;
        closing = true;
        const int code = payload.size() < 2 ? 1000
                                            : static_cast<unsigned char>(payload[0]) << 8 |
                                                  static_cast<unsigned char>(payload[1]);
        const std::string reason(payload.substr(std::min<size_t>(2, payload.size())));
        if (payload.size() > 125) throw std::runtime_error("control message exceeds 125 bytes");
        castleSocketClose(id, code, reason.c_str());
        return;
    }
    if (closing) throw std::runtime_error("connection is closing");
    // The browser sends its own pings.
    if (opcode == 9) return;
    if (payload.size() > 16 * 1024 * 1024) throw std::runtime_error("message exceeds 16 MiB");
    const int problem = castleSocketSend(id, opcode == 2, payload.data(), int(payload.size()));
    if (problem) throw std::runtime_error(problem == 1 ? "connection is closing" : "too much unsent data");
}
bool BrowserSocket::flushed() const {
    return castleSocketQueued(id) <= 1024 * 1024;
}
bool pausePage(int milliseconds) {
    if (!emscripten_has_asyncify()) return false;
    emscripten_sleep(unsigned(milliseconds));
    return true;
}
} // namespace rook::net
