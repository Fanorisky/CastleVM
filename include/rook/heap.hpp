#pragma once
#include "rook/compiled.h"
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace rook {
// Cells never move. The header says which of these a cell is.
struct HeapObject {
    CvHeader head;
};
struct TextCell : HeapObject {
    std::string text;
    int64_t length = -1; // Number of Unicode scalar values, once counted.
};
struct BytesCell : HeapObject {
    std::vector<uint8_t> bytes;
};
struct HandleCell : HeapObject {
    HeapObject* parent = nullptr;
};
constexpr bool managed(int tag) {
    return tag == CV_STRING || tag == CV_ARRAY || tag == CV_OBJECT || tag == CV_BYTES ||
           tag == CV_HANDLE;
}
constexpr size_t elementSize(int tag) {
    return tag == CV_FLOAT32 ? 4 : tag == CV_BOOL ? 1 : 8;
}

// A mark and sweep heap. Blocks hold cells of one size. An allocation takes cells from a row of
// dead ones, and looks for the next row when it ends, so a pause only has to mark. A block
// without live cells is a single row.
class Heap {
  public:
    static constexpr size_t blockSize = 64 * 1024;
    struct Block {
        Heap* heap;
        uint32_t cell, count; // Size and number of cells.
        uint32_t pages;
        uint8_t size;
        bool big;          // Holds a single cell, over one or more pages.
        bool owner;        // Texts or bytes may be among the cells.
        bool opened;       // Since the last collection.
        uint32_t next = 0; // Then the cells before it are live or handed out.
        uint32_t live = 0; // Marked cells.
        bool swept = false;  // Dead text and byte storage released for this epoch.
        bool scalar = false; // Full block of records that cannot acquire references.
        uint8_t whole = 0;   // Epoch in which the whole block was marked together.
        char* data() { return reinterpret_cast<char*>(this) + header; }
        HeapObject* at(size_t i) { return reinterpret_cast<HeapObject*>(data() + i * cell); }
    };
    static constexpr size_t header = 64;
    // Flags of a text that belongs to the module and is never collected.
    static constexpr uint8_t constant = 1;

    Heap(CvContext* owner, CvHeader** cells, CvHeader** ends)
        : context(owner), cells(cells), ends(ends) {
        large.reserve(64);
    }
    CvContext* const context;
    Heap(const Heap&) = delete;
    Heap& operator=(const Heap&) = delete;
    ~Heap();

    // Returns a cell for the caller to initialize before the next allocation.
    // An owner has memory outside the heap that it must release.
    void* take(size_t bytes, bool owner = false);
    void* takeBuffer(size_t bytes, int tag);
    // Return the storage of a buffer that nothing refers to any more.
    void discard(void* data);
    static Heap& of(const HeapObject* cell) {
        return *reinterpret_cast<Block*>(uintptr_t(cell) & ~uintptr_t(blockSize - 1))->heap;
    }

    // Collection. Mark every root and the cells they reach, then finish.
    void begin();
    bool mark(HeapObject* cell) {
        if (cell->head.mark == epoch || (cell->head.flags & constant)) return false;
        auto* b = block(cell);
        if (b->whole == epoch) return false;
        cell->head.mark = epoch;
        ++b->live;
        if (cell->head.kind != CV_BUFFER_CELL) ++live;
        liveBytes += cell->head.kind == CV_TEXT_CELL
                         ? sizeof(TextCell) + static_cast<TextCell*>(cell)->text.capacity()
                     : cell->head.kind == CV_BYTES_CELL
                         ? sizeof(BytesCell) + static_cast<BytesCell*>(cell)->bytes.capacity()
                     : cell->head.kind == CV_HANDLE_CELL ? resource
                     : b->big                            ? b->pages * blockSize
                                                         : b->cell;
        return true;
    }
    bool marked(const HeapObject* cell) const {
        return cell->head.mark == epoch ||
               (!(cell->head.flags & constant) && block(cell)->whole == epoch);
    }
    // Returns the number of consecutive array elements proved live together.
    size_t markRun(const CvSlot* items, size_t left);
    // Optional work between collections. Nothing here needs roots or changes reachability.
    double step(std::chrono::microseconds budget);
    void forgetLayouts();
    void finish();
    // The cell that an arbitrary word points into, or null.
    HeapObject* find(uintptr_t word) const;
    std::pair<const uintptr_t*, size_t> words(const HeapObject* cell) const {
        const size_t size =
            block(cell)->big ? block(cell)->pages * blockSize - header : block(cell)->cell;
        return {reinterpret_cast<const uintptr_t*>(cell + 1),
                (size - sizeof(CvHeader)) / sizeof(uintptr_t)};
    }

    size_t size() const;
    // Includes allocations in compiled code that take a cell without calling the runtime.
    uint64_t allocations() const { return reclaimed + size(); }
    bool empty() const { return !size(); }
    bool full() const {
        return rows >= threshold || bytes >= std::max(minimum, liveBytes) ||
               outside >= std::max(resources, liveBytes);
    }
    // Count text and byte data, which lives outside the cells.
    void charge(size_t external) {
        bytes += external;
        outside += external;
    }
    // Visit every live object. Only valid between allocations.
    void each(const std::function<void(HeapObject*)>& visit);

    // The weight of a resource outside the heap that a collection can release.
    static constexpr size_t resource = 16 * 1024;
    // Small cells. A program that keeps few alive reuses memory that is still in the cache.
    static constexpr size_t smallest = 1536 * 1024;
    size_t threshold = smallest;
    static constexpr size_t minimum = 8 * 1024 * 1024;
    static constexpr size_t resources = 4 * 1024 * 1024; // The same for data outside the cells.

  private:
    CvHeader **cells, **ends;
    CvHeader* returned[CV_SIZE_CLASSES]{}; // Cells of discarded buffers.
    std::vector<Block*> sizes[CV_SIZE_CLASSES];
    size_t cursor[CV_SIZE_CLASSES]{}; // Blocks before it are opened.
    std::vector<Block*> large;
    std::vector<Block*> spare;
    std::vector<void*> regions;
    // Open addressing by block address.
    std::vector<std::pair<uintptr_t, Block*>> index;
    size_t indexed = 0;
    uintptr_t low = UINTPTR_MAX, high = 0;
    uint8_t epoch = 1, previous = 1; // They differ while a collection marks.
    size_t live = 0, liveBytes = 0;
    size_t bytes = 0;             // Allocated since the last collection.
    size_t rows = 0;              // The part of them in rows of cells.
    size_t outside = 0;           // The part of them outside the cells.
    uint64_t reclaimed = 0;
    size_t before = 0;
    size_t sweepSize = CV_SIZE_CLASSES, sweepBlock = 0;
    size_t used = 0, buffers = 0; // Cells handed out, and how many of them are buffers.

    static Block* block(const HeapObject* cell) {
        return reinterpret_cast<Block*>(uintptr_t(cell) & ~uintptr_t(blockSize - 1));
    }
    void insert(uintptr_t page, Block* value);
    void erase(uintptr_t page);
    Block* newBlock(int size, uint32_t cell);
    bool valid(Block* b, size_t i) const;
    bool open(Block*);
    void refill(int size);
    void destroy(HeapObject*);
    void release(Block*, size_t first, size_t last);
    void release(Block*);
};

inline CvSlot* fields(HeapObject* object) {
    return reinterpret_cast<CvObject*>(object)->fields;
}
inline CvSlot slot(CvValue v) {
    CvSlot s;
    s.i = v.i;
    return s;
}
inline CvValue boxed(CvSlot s, int tag) {
    CvValue v;
    v.tag = CvTag(tag);
    if (managed(tag))
        v.obj = s.obj;
    else if (tag == CV_FLOAT32)
        v.f32 = s.f32;
    else
        v.i = s.i;
    return v;
}
// The elements of an array, by value.
class Elements {
    CvArray* array;

  public:
    explicit Elements(CvArray& a) : array(&a) {}
    size_t size() const { return size_t(array->length); }
    bool empty() const { return !array->length; }
    CvValue operator[](size_t i) const {
        CvSlot s;
        s.i = 0;
        if (array->head.elem == CV_FLOAT32)
            s.f32 = static_cast<float*>(array->data)[i];
        else if (array->head.elem == CV_BOOL)
            s.i = static_cast<uint8_t*>(array->data)[i];
        else
            s = static_cast<CvSlot*>(array->data)[i];
        return boxed(s, array->head.elem);
    }
    void set(size_t i, CvValue v) const {
        if (array->head.elem == CV_FLOAT32)
            static_cast<float*>(array->data)[i] = v.f32;
        else if (array->head.elem == CV_BOOL)
            static_cast<uint8_t*>(array->data)[i] = v.i != 0;
        else
            static_cast<CvSlot*>(array->data)[i] = slot(v);
    }
    struct Iterator {
        const Elements* owner;
        size_t i;
        CvValue operator*() const { return (*owner)[i]; }
        Iterator& operator++() {
            ++i;
            return *this;
        }
        bool operator!=(const Iterator& other) const { return i != other.i; }
    };
    Iterator begin() const { return {this, 0}; }
    Iterator end() const { return {this, size()}; }
};
template <class T>
constexpr int elementTag = std::is_same_v<T, double>    ? CV_FLOAT
                           : std::is_same_v<T, float>   ? CV_FLOAT32
                           : std::is_same_v<T, int64_t> ? CV_INT
                                                        : CV_VOID;
// Direct access for host code to an array of Int, Float or Float32.
template <class T> std::span<T> elements(CvValue v) {
    static_assert(elementTag<T> != CV_VOID);
    if (v.tag != CV_ARRAY || !v.obj) throw std::runtime_error("expected an array");
    auto& array = *static_cast<CvArray*>(v.obj);
    if (!array.length) return {};
    if (array.head.elem != elementTag<T>) throw std::runtime_error("unexpected element type");
    return {static_cast<T*>(array.data), size_t(array.length)};
}
} // namespace rook
