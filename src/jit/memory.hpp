#pragma once
#include <cstddef>
#include <cstdint>

namespace rook::jit {
// One range of code. It is written through a second mapping, so that no page is ever
// writable and executable at one address.
class Memory {
    uint8_t *run = nullptr, *edit = nullptr;
    size_t size = 0;

  public:
    explicit Memory(size_t bytes);
    ~Memory();
    Memory(const Memory&) = delete;
    explicit operator bool() const { return run; }
    const uint8_t* address(size_t at) const { return run + at; }
    uint8_t* writable(size_t at) { return edit + at; }
    size_t capacity() const { return size; }
    static void flush(const uint8_t* from, size_t bytes);
};
} // namespace rook::jit
