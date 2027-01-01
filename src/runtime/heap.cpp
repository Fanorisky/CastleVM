#include "rook/runtime.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>
#ifdef _WIN32
#include <malloc.h>
#endif

namespace rook {
namespace {
constexpr size_t regionBlocks = 16;
void* alignedAllocate(size_t bytes) {
#ifdef _WIN32
    void* memory = _aligned_malloc(bytes, Heap::blockSize);
#else
    void* memory = nullptr;
    if (posix_memalign(&memory, Heap::blockSize, bytes)) memory = nullptr;
#endif
    if (!memory) throw std::bad_alloc();
    return memory;
}
void alignedFree(void* memory) {
#ifdef _WIN32
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}
static_assert(sizeof(Heap::Block) <= Heap::header);

size_t hash(uintptr_t page) {
    return size_t(uint64_t(page) * 0x9e3779b97f4a7c15ULL >> 32);
}
CvHeader*& next(CvHeader* cell) {
    return *reinterpret_cast<CvHeader**>(cell + 1);
}
} // namespace

Heap::~Heap() {
    for (auto& blocks : sizes)
        for (auto* b : blocks)
            for (size_t i = 0; i < b->count; ++i)
                destroy(b->at(i));
    for (auto* b : large)
        destroy(b->at(0));
    for (auto* region : regions)
        alignedFree(region);
    for (auto* b : large)
        alignedFree(b);
}
void Heap::insert(uintptr_t page, Block* value) {
    if ((indexed + 1) * 2 > index.size()) {
        auto old = std::move(index);
        index.assign(std::max<size_t>(64, old.size() * 2), {0, nullptr});
        indexed = 0;
        for (auto [key, item] : old)
            if (key) insert(key, item);
    }
    const size_t mask = index.size() - 1;
    size_t i = hash(page) & mask;
    while (index[i].first)
        i = (i + 1) & mask;
    index[i] = {page, value};
    ++indexed;
    low = std::min(low, page);
    high = std::max(high, page);
}
void Heap::erase(uintptr_t page) {
    const size_t mask = index.size() - 1;
    size_t i = hash(page) & mask;
    while (index[i].first != page)
        i = (i + 1) & mask;
    // Close the gap, so that lookups never need a marker for removed entries.
    for (size_t j = (i + 1) & mask; index[j].first; j = (j + 1) & mask) {
        const size_t home = hash(index[j].first) & mask;
        if (((j - home) & mask) >= ((j - i) & mask)) {
            index[i] = index[j];
            i = j;
        }
    }
    index[i] = {0, nullptr};
    --indexed;
}
HeapObject* Heap::find(uintptr_t word) const {
    const uintptr_t page = word / blockSize;
    if (page < low || page > high || index.empty()) return nullptr;
    const size_t mask = index.size() - 1;
    for (size_t i = hash(page) & mask; index[i].first; i = (i + 1) & mask) {
        if (index[i].first != page) continue;
        auto* b = index[i].second;
        const auto data = uintptr_t(b->data());
        if (word < data) return nullptr;
        const size_t cell = b->big ? 0 : (word - data) / b->cell;
        if (cell >= b->count) return nullptr;
        return valid(b, cell) ? b->at(cell) : nullptr;
    }
    return nullptr;
}
Heap::Block* Heap::newBlock(int size, uint32_t cell) {
    if (spare.empty()) {
        auto* region = static_cast<char*>(alignedAllocate(blockSize * regionBlocks));
        regions.push_back(region);
        for (size_t i = regionBlocks; i-- > 0;)
            spare.push_back(reinterpret_cast<Block*>(region + i * blockSize));
    }
    auto* b = spare.back();
    spare.pop_back();
    new (b) Block{this,  cell, uint32_t((blockSize - header) / cell), 1, uint8_t(size), false,
                  false, false};
    for (size_t i = 0; i < b->count; ++i)
        b->at(i)->head = {};
    insert(uintptr_t(b) / blockSize, b);
    return b;
}
void Heap::release(Block* b) {
    for (size_t i = 0; i < b->pages; ++i)
        erase(uintptr_t(b) / blockSize + i);
    alignedFree(b);
}
void Heap::destroy(HeapObject* cell) {
    if (cell->head.kind == CV_TEXT_CELL)
        std::destroy_at(static_cast<TextCell*>(cell));
    else if (cell->head.kind == CV_BYTES_CELL)
        std::destroy_at(static_cast<BytesCell*>(cell));
    else
        return;
    cell->head = {};
}
// Whether a cell holds an object. What a dead cell still contains means nothing.
bool Heap::valid(Block* b, size_t i) const {
    const auto& cell = b->at(i)->head;
    if (b->whole == epoch || b->whole == previous) return true;
    if (cell.mark == epoch || cell.mark == previous) return cell.kind != CV_FREE;
    if (b->big) return cell.kind != CV_FREE;
    if (!b->opened || i >= b->next) return false;
    const auto* at = reinterpret_cast<const char*>(&cell);
    const auto *first = reinterpret_cast<const char*>(cells[b->size]),
               *last = reinterpret_cast<const char*>(ends[b->size]);
    return cell.kind != CV_FREE && !(at >= first && at < last);
}
// Make the next row of dead cells available.
bool Heap::open(Block* b) {
    if (b->live == b->count) return false;
    if (!b->opened) {
        b->opened = true;
        b->next = 0;
    }
    size_t first = b->next, last = b->count;
    if (b->live) {
        const size_t step = b->cell;
        const auto* at = reinterpret_cast<const char*>(b->at(first));
        const auto alive = [&] { return reinterpret_cast<const CvHeader*>(at)->mark == epoch; };
        for (; first < b->count && alive(); ++first)
            at += step;
        for (last = first; last < b->count && !alive(); ++last)
            at += step;
    }
    b->next = uint32_t(last);
    if (first == last) return false;
    if (b->owner) {
        if (!b->swept) release(b, first, last);
        if (last - first == b->count) b->owner = false;
    }
    cells[b->size] = &b->at(first)->head;
    ends[b->size] = &b->at(last)->head;
    used += last - first;
    bytes += (last - first) * b->cell;
    rows += (last - first) * b->cell;
    return true;
}
// Free what dead texts and bytes own.
void Heap::release(Block* b, size_t first, size_t last) {
    for (size_t i = first; i < last; ++i)
        if (auto* cell = b->at(i); cell->head.mark != epoch) destroy(cell);
}
void Heap::refill(int size) {
    if (auto* cell = returned[size]) {
        returned[size] = next(cell);
        cells[size] = cell;
        ends[size] =
            reinterpret_cast<CvHeader*>(reinterpret_cast<char*>(cell) + cv_cell_size(size));
        ++used;
        return;
    }
    auto& blocks = sizes[size];
    auto& at = cursor[size];
    for (; at < blocks.size(); ++at)
        if (auto* b = blocks[at]; (!b->opened || b->next < b->count) && open(b)) return;
    if (blocks.size() == blocks.capacity()) blocks.reserve(2 * blocks.size() + 1);
    blocks.push_back(newBlock(size, uint32_t(cv_cell_size(size))));
    open(blocks.back());
}
void* Heap::take(size_t request, bool owner) {
    if (request > CV_MAX_CELL) {
        if (request > size_t(PTRDIFF_MAX) / 2) throw std::bad_alloc();
        const size_t pages = (request + header + blockSize - 1) / blockSize;
        auto* b = static_cast<Block*>(alignedAllocate(pages * blockSize));
        new (b) Block{this, 0, 1, uint32_t(pages), 0, true, false, false};
        try {
            large.push_back(b);
        } catch (...) {
            alignedFree(b);
            throw;
        }
        for (size_t i = 0; i < pages; ++i)
            insert(uintptr_t(b) / blockSize + i, b);
        bytes += request;
        ++used;
        b->at(0)->head = {};
        return b->at(0);
    }
    const int size = cv_size_class(request);
    if (cells[size] == ends[size]) refill(size);
    auto* cell = reinterpret_cast<HeapObject*>(cells[size]);
    cells[size] = reinterpret_cast<CvHeader*>(reinterpret_cast<char*>(cell) + cv_cell_size(size));
    if (owner) block(cell)->owner = true;
    return cell;
}
void* Heap::takeBuffer(size_t request, int tag) {
    auto* cell = static_cast<CvHeader*>(take(sizeof(CvHeader) + request));
    // A conservative root traces the whole buffer, including elements not yet written.
    if (managed(tag)) std::memset(static_cast<void*>(cell + 1), 0, request);
    *cell = {CV_BUFFER_CELL, 0, uint8_t(tag), 0, 0};
    ++buffers;
    return cell + 1;
}
void Heap::discard(void* data) {
    if (!data) return;
    auto* cell = reinterpret_cast<HeapObject*>(static_cast<CvHeader*>(data) - 1);
    auto* b = block(cell);
    // The cells of the last collection stay until the next one.
    if (!b->big && cell->head.mark == epoch) return;
    if (b->big) {
        std::erase(large, b);
        // finish() already excluded a surviving buffer from both counters.
        if (cell->head.mark != epoch) {
            --used;
            --buffers;
        }
        release(b);
        return;
    }
    --buffers;
    auto*& at = cells[b->size];
    cell->head = {};
    if (reinterpret_cast<char*>(cell) + b->cell == reinterpret_cast<char*>(at)) {
        at = &cell->head;
        return;
    }
    next(&cell->head) = returned[b->size];
    returned[b->size] = &cell->head;
    --used;
}
void Heap::forgetLayouts() {
    for (auto& blocks : sizes)
        for (auto* b : blocks)
            b->scalar = false;
}

// Each slice resumes where the last one stopped. A block is at most 64 KiB.
// An allocation can open a block first, in which case it handles its own sweep.
double Heap::step(std::chrono::microseconds budget) {
    if (sweepSize == CV_SIZE_CLASSES || budget.count() <= 0) return 0;
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    while (sweepSize < CV_SIZE_CLASSES) {
        const auto& blocks = sizes[sweepSize];
        if (sweepBlock == blocks.size()) {
            ++sweepSize;
            sweepBlock = 0;
            continue;
        }
        auto* b = blocks[sweepBlock++];
        if (!b->opened && b->owner && b->live != b->count) {
            release(b, 0, b->count);
            b->swept = true;
        }
        // A constructor can extend its base in place. Only certify layouts
        // with no room for extra fields, and never cache mutable array entries.
        if (!b->scalar && b->live == b->count) {
            b->scalar = true;
            for (size_t i = 0; i < b->count; ++i) {
                const auto& h = b->at(i)->head;
                if (h.kind != CV_OBJECT_CELL || !context->layouts[h.cls].empty() ||
                    context->module.classes[h.cls].reserve != context->module.classes[h.cls].count) {
                    b->scalar = false;
                    break;
                }
            }
        }
        if (Clock::now() - start >= budget) break;
    }
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

size_t Heap::markRun(const CvSlot* items, size_t left) {
    auto* first = static_cast<HeapObject*>(items->obj);
    if (!first || uintptr_t(first) % blockSize != header) return 0;
    auto* b = block(first);
    if (!b->scalar || left < b->count) return 0;
    // The array may have changed since step(). Check every pointer now. If
    // even one is missing, the ordinary marker decides which cells survived.
    for (size_t i = 1; i < b->count; ++i)
        if (items[i].obj != b->at(i)) return 0;
    const auto added = b->count - b->live;
    live += added;
    liveBytes += size_t(added) * b->cell;
    b->live = b->count;
    b->whole = epoch;
    return b->count;
}

void Heap::begin() {
    before = size();
    for (int size = 0; size < CV_SIZE_CLASSES; ++size) {
        // The rest of a row is dead as before.
        if (cells[size] != ends[size]) {
            auto* cell = reinterpret_cast<HeapObject*>(cells[size]);
            auto* b = block(cell);
            if (&b->at(b->next)->head == ends[size])
                b->next = uint32_t((reinterpret_cast<char*>(cell) - b->data()) / b->cell);
        }
        for (auto* b : sizes[size])
            if (b->owner && !b->swept && b->live != b->count)
                release(b, b->opened ? b->next : 0, b->count);
    }
    std::fill_n(cells, CV_SIZE_CLASSES, nullptr);
    std::fill_n(ends, CV_SIZE_CLASSES, nullptr);
    std::fill_n(returned, CV_SIZE_CLASSES, nullptr);
    // Marks of dead cells must not become current again.
    if (epoch == UINT8_MAX)
        for (auto& blocks : sizes)
            for (auto* b : blocks) {
                for (size_t i = 0; i < b->count; ++i) {
                    // Implicitly marked cells may have individual stamps from ages ago.
                    if (b->whole == epoch) b->at(i)->head.mark = epoch;
                    else if (!valid(b, i)) b->at(i)->head = {};
                }
                b->whole = 0;
            }
    for (auto& blocks : sizes)
        for (auto* b : blocks)
            b->live = 0;
    previous = epoch;
    epoch = epoch == UINT8_MAX ? 1 : epoch + 1;
    live = liveBytes = 0;
}
void Heap::finish() {
    std::erase_if(large, [&](Block* b) {
        if (b->at(0)->head.mark == epoch) return false;
        destroy(b->at(0));
        release(b);
        return true;
    });
    std::fill_n(cursor, CV_SIZE_CLASSES, 0);
    for (auto& blocks : sizes)
        for (auto* b : blocks) {
            b->opened = b->swept = false;
            if (b->live != b->count) b->scalar = false;
            if (b->whole != epoch) b->whole = 0;
        }
    sweepSize = sweepBlock = 0;
    previous = epoch;
    reclaimed += before - live;
    used = live;
    buffers = 0;
    bytes = rows = outside = 0;
    threshold = std::max(liveBytes, std::clamp(8 * liveBytes, smallest, minimum));
}
size_t Heap::size() const {
    size_t available = 0;
    for (int i = 0; i < CV_SIZE_CLASSES; ++i)
        if (cells[i] != ends[i])
            available +=
                size_t(reinterpret_cast<char*>(ends[i]) - reinterpret_cast<char*>(cells[i])) /
                cv_cell_size(i);
    return used - available - buffers;
}
void Heap::each(const std::function<void(HeapObject*)>& visit) {
    auto scan = [&](Block* b) {
        for (size_t i = 0; i < b->count; ++i)
            if (valid(b, i)) visit(b->at(i));
    };
    for (auto& blocks : sizes)
        for (auto* b : blocks)
            scan(b);
    for (auto* b : large)
        scan(b);
}
} // namespace rook
