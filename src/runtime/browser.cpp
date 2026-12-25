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

EM_JS(int, castleFetchStart, (const char* method, const char* url, const char* fields, const char* data, int size), {
    const all = globalThis.__castleFetches || (globalThis.__castleFetches = {next : 1, items : new Map()});
    const item = {result : null, failure : null, stop : new AbortController()};
    const bytes = (value) => new TextEncoder().encode(value);
    const id = all.next++;
    all.items.set(id, item);
    const finish = (request) => fetch(request).then(async (response) => {
        const parts = [];
        let length = 0;
        const reader = response.body && response.body.getReader();
        while (reader) {
            const {done, value} = await reader.read();
            if (done) break;
            length += value.length;
            if (length > 16777216) throw new Error('response exceeds 16 MiB');
            parts.push(value);
        }
        const body = new Uint8Array(length);
        let at = 0;
        for (const part of parts) { body.set(part, at); at += part.length; }
        item.result = [bytes(String(response.status)), body];
        response.headers.forEach((value, key) => item.result.push(bytes(key), bytes(value)));
    }).catch((error) => {
        // Browsers hide why a request failed, because the page may not know it.
        item.failure = bytes(error instanceof TypeError
            ? 'the browser could not finish the request. The server may be unreachable or not allow this page (CORS)'
            : error.message);
    });
    try {
        const texts = UTF8ToString(fields).split('\n');
        const headers = [];
        for (let i = 0; i + 1 < texts.length; i += 2) headers.push([texts[i], texts[i + 1]]);
        const name = UTF8ToString(method);
        const body = size ? HEAPU8.slice(data, data + size) : undefined;
        finish(new Request(UTF8ToString(url), {method : name, headers, body, signal : item.stop.signal,
                                               credentials : 'same-origin'}));
    } catch (error) {
        item.failure = bytes(error.message);
    }
    return id;
});
// Returns the number of parts, zero while the request runs, and -1 after a failure.
EM_JS(int, castleFetchState, (int id), {
    const item = globalThis.__castleFetches.items.get(id);
    return item.failure ? -1 : item.result ? item.result.length : 0;
});
EM_JS(int, castleFetchSize, (int id, int part), {
    const item = globalThis.__castleFetches.items.get(id);
    return (item.failure || item.result[part]).length;
});
EM_JS(void, castleFetchTake, (int id, int part, char* target), {
    const item = globalThis.__castleFetches.items.get(id);
    HEAPU8.set(item.failure || item.result[part], target);
});
EM_JS(void, castleFetchFree, (int id), {
    const items = globalThis.__castleFetches.items;
    items.get(id).stop.abort();
    items.delete(id);
});

namespace rook::net {
BrowserRequest::BrowserRequest(const std::string& method, const std::string& url,
                               const Strings& headers, const std::vector<uint8_t>& body,
                               const std::string& ca) {
    if (!ca.empty()) throw std::runtime_error("a browser cannot use a CA file");
    // Validates the same way as the client of other platforms.
    request(method, Url(url), headers, body);
    std::string fields;
    for (const auto& text : headers) fields += text + "\n";
    id = castleFetchStart(method.c_str(), url.c_str(), fields.c_str(),
                          reinterpret_cast<const char*>(body.data()), int(body.size()));
}
BrowserRequest::~BrowserRequest() {
    castleFetchFree(id);
}
std::optional<Strings> BrowserRequest::response() {
    const int parts = castleFetchState(id);
    if (!parts) return std::nullopt;
    auto part = [&](int index) {
        std::string data(size_t(castleFetchSize(id, index)), '\0');
        castleFetchTake(id, index, data.data());
        return data;
    };
    if (parts < 0) throw std::runtime_error(part(0));
    Strings reply{"ok"};
    for (int i = 0; i < parts; ++i) reply.push_back(part(i));
    return reply;
}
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
