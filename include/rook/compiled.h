#ifndef ROOK_COMPILED_H
#define ROOK_COMPILED_H
/* The contract between compiled Rook code and the runtime. The JIT and the C11 output of
   RookLang share it, so both run on the same objects, call records and error paths.
   It changes with every CastleVM version. Host code uses castle.h only. */
#include "castle.h"
#include <string.h>
#ifdef __cplusplus
extern "C" {
#define CV_NORETURN [[noreturn]]
#else
#define CV_NORETURN _Noreturn
#endif
#if defined(__GNUC__) || defined(__clang__)
#define CV_LIKELY(x) __builtin_expect(!!(x), 1)
#define CV_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define CV_COLD __attribute__((cold))
#else
#define CV_LIKELY(x) (x)
#define CV_UNLIKELY(x) (x)
#define CV_COLD
#endif

/* Every managed cell starts with this header. A free cell has kind zero. */
typedef enum {
    CV_FREE,
    CV_TEXT_CELL,
    CV_BYTES_CELL,
    CV_ARRAY_CELL,
    CV_OBJECT_CELL,
    CV_HANDLE_CELL,
    CV_BUFFER_CELL
} CvKind;
typedef struct CvHeader {
    uint8_t kind, mark, elem, flags;
    int32_t cls;
} CvHeader;
typedef struct CvObject {
    CvHeader head;
    CvSlot fields[1];
} CvObject;
/* Distinct from int64_t, so that writing Int elements cannot alias a length. */
#if defined(__linux__) && __SIZEOF_LONG__ == 8
typedef long long CvLength;
#elif defined(__APPLE__) && __SIZEOF_LONG__ == 8
typedef long CvLength;
#else
typedef int64_t CvLength;
#endif
/* Elements are contiguous. Float32 takes 4 bytes, Bool 1 byte and other types 8. */
typedef struct CvArray {
    CvHeader head;
    CvLength length;
    void* data;
    CvLength capacity;
} CvArray;

/* Where an instruction comes from. */
typedef struct CvSite {
    int32_t function, file, line, column;
} CvSite;
/* One record per active call. A caller stores its site, and passes the next record on. */
typedef struct CvCall {
    uint32_t site;
    void* self; /* The task, in functions that resume or cancel one. */
} CvCall;

/* Cells by size. Sizes grow in steps of 8, 32, 128 and 512 bytes. */
#define CV_SIZE_CLASSES 49
#define CV_MAX_CELL 8192
static inline int cv_size_class(size_t bytes) {
    return bytes <= 128    ? (int)((bytes + 7) / 8)
           : bytes <= 512  ? 16 + (int)((bytes - 128 + 31) / 32)
           : bytes <= 2048 ? 28 + (int)((bytes - 512 + 127) / 128)
                           : 36 + (int)((bytes - 2048 + 511) / 512);
}
static inline size_t cv_cell_size(int size) {
    return size <= 16   ? (size_t)size * 8
           : size <= 28 ? 128 + (size_t)(size - 16) * 32
           : size <= 36 ? 512 + (size_t)(size - 28) * 128
                        : 2048 + (size_t)(size - 36) * 512;
}
/* The start of every CvContext. */
typedef struct CvHot {
    CvCall* top;   /* The innermost record, valid while the runtime works for compiled code. */
    CvCall* limit; /* A call record at or above this one is a stack overflow. */
    const char* stackLimit;
    const int* stop;
    void** strings;    /* String constants of the module. */
    void* const* code; /* Entry points by function. */
    /* A row of free cells by size, taken one after the other until the end. */
    CvHeader* cells[CV_SIZE_CLASSES];
    CvHeader* ends[CV_SIZE_CLASSES];
    void* frame;      /* The innermost entry into compiled code, for failures. */
    int64_t capacity; /* Of the buffer that cv_grow_buffer returned last. */
    char* loops;      /* The state of a loop on its way to another version of the code. */
    int64_t turns;    /* Loop iterations and calls left, when they are limited. */
} CvHot;
static inline CvHot* cv_hot(CvContext* ctx) {
    return (CvHot*)ctx;
}

typedef struct {
    const char* name;
    int registers, params;
    int task; /* CV_RESUMES or CV_CANCELS when the first parameter is a task. */
} CvFunction;
enum { CV_RESUMES = 1, CV_CANCELS = 2 };
typedef struct {
    const char* name;
    const int* methods;
    const int* dispatch;   /* Pairs of interface method and function, ended by -1. */
    const uint8_t* fields; /* One CvTag per field. */
    int count;             /* Number of fields. */
    int reserve;           /* Fields to allocate, so that a derived constructor can extend it. */
} CvClass;
typedef struct {
    const char* const* files;
    const CvFunction* functions;
    const CvClass* classes;
    const CvSite* sites;
    int functionCount, classCount;
} CvModule;

/* Allocation. The slow path may collect, so references must be on the machine stack. */
void* cv_cell(CvContext*, size_t bytes);
static inline void* cv_allocate(CvContext* ctx, size_t bytes) {
    const int size = cv_size_class(bytes);
    CvHeader* cell = cv_hot(ctx)->cells[size];
    if (CV_UNLIKELY(cell == cv_hot(ctx)->ends[size])) return cv_cell(ctx, bytes);
    cv_hot(ctx)->cells[size] = (CvHeader*)((char*)cell + cv_cell_size(size));
    return cell;
}
/* A full collection. It ignores what earlier calls left on the stack, wiped where the
 * registers are saved. */
void cv_wipe(void);
void cv_collect(CvContext*);
/* Allocate the storage of n elements. The caller fills them in at once. */
CvArray* cv_new_array(CvContext*, int tag, int64_t n);
/* Make room for one more element. */
void cv_grow(CvContext*, CvArray*, int tag);
/* Untraced storage for numeric records. It lives as long as something refers to it. */
void* cv_grow_buffer(CvContext*, void* previous, int64_t* capacity, size_t stride, int64_t hint);
void cv_remove_at(CvArray*, int64_t);
void* cv_join(CvContext*, void*, void*);
int cv_same_text(const void*, const void*);
int cv_same_bytes(const void*, const void*);
int64_t cv_text_length(void*);
int64_t cv_bytes_length(const void*);
int cv_find_method(CvContext*, const void* receiver, int signature);
CvValue cv_builtin(CvContext*, int, const CvValue*);
/* Calls a binding. The index is a cache slot, unique for each name of the module. */
CvValue cv_external(CvContext*, int index, const char*, CvTag, const CvValue*, int);

/* Expressions of the C11 output. They expect ctx and top, the record of the active call. */
static inline const char* cv_stack(void) {
#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)
    const char* here;
    __asm__("mov %%rsp, %0" : "=r"(here));
    return here;
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__)
    const char* here;
    __asm__("mov %0, sp" : "=r"(here));
    return here;
#elif defined(__GNUC__) || defined(__clang__)
    return (const char*)__builtin_frame_address(0);
#else
    const char here = 0;
    return &here;
#endif
}
/* Whether some more records and a frame of ordinary size are left. */
#define CV_FITS(records)                                                                           \
    CV_LIKELY(top + (records) <= cv_hot(ctx)->limit && cv_stack() >= cv_hot(ctx)->stackLimit)
#if defined(__GNUC__) || defined(__clang__)
#define CV_APART __attribute__((noinline))
#define CV_INLINE __attribute__((always_inline))
#else
#define CV_INLINE
#define CV_APART
#endif
#define CV_AT(n) (void)(top->site = (n), cv_hot(ctx)->top = top)
#define CV_FIELD(type, object, k) (*(type*)((char*)(object) + sizeof(CvHeader) + 8 * (k)))
#define CV_DATA(type, array) ((type*)(array)->data)
#define CV_OUTSIDE(index, length) CV_UNLIKELY((uint64_t)(index) >= (uint64_t)(length))
#define CV_TEXT_AT(k) (cv_hot(ctx)->strings[k])
#define CV_METHOD(table, object, k) ((table)[((CvHeader*)(object))->cls][k])
/* A byte array holds the first and the last address of its data. */
#define CV_BYTES_AT(bytes, k) (((uint8_t**)((char*)(bytes) + sizeof(CvHeader)))[k])
typedef void (*CvCode)(void);
static inline CvValue cv_reference(CvTag tag, void* object) {
    CvValue v;
    v.tag = tag;
    v.i = 0;
    v.obj = object;
    return v;
}
static inline CvObject* cv_object(CvContext* ctx, size_t bytes, int32_t cls) {
    CvObject* object =
        (CvObject*)(bytes > CV_MAX_CELL ? cv_cell(ctx, bytes) : cv_allocate(ctx, bytes));
    const CvHeader head = {CV_OBJECT_CELL, 0, 0, 0, cls};
    object->head = head;
    return object;
}
static inline double cv_double_bits(uint64_t bits) {
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}
static inline float cv_float_bits(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}
static inline int cv_stopped(CvContext* ctx) {
#if defined(__GNUC__) || defined(__clang__)
    return CV_UNLIKELY(__atomic_load_n(cv_hot(ctx)->stop, __ATOMIC_RELAXED));
#else
    return *(const volatile int*)cv_hot(ctx)->stop;
#endif
}

/* Failures. The caller stores its site first. */
CV_NORETURN void cv_bounds_error(int64_t index, int64_t length) CV_COLD;
CV_NORETURN void cv_pop_error(void) CV_COLD;
CV_NORETURN void cv_division_error(int remainder) CV_COLD;
CV_NORETURN void cv_layout_error(void) CV_COLD;
CV_NORETURN void cv_shift_error(int64_t count) CV_COLD;
/* Never returns. GCC unrolls recursive functions better without knowing it. */
void cv_overflow(CvContext*, CvCall*);
CV_NORETURN void cv_stop(void) CV_COLD;

/* Counted code, for --profile and --limit. */
void cv_tick(CvContext*, CvCall*, uint32_t site);
void cv_profile_enter(CvContext*, CvCall*, int function);
void cv_profile_leave(CvContext*, CvCall*, int suspended);

typedef int64_t (*CvMain)(CvContext*, CvCall*);
typedef void (*CvEntry)(CvContext*, CvCall*, void*);
typedef void (*CvSetup)(CvContext*);
/* The strings table holds count pairs of text and length. */
typedef struct {
    const char* text;
    size_t size;
} CvText;
int cv_start(int, char**, const CvModule*, const CvText* strings, int count, CvMain, CvSetup);
/* Lets worker threads run this module. Both tables hold one entry per function. */
void cv_threads(CvContext*, const CvEntry* checked, const CvEntry* optimized);

#ifdef __cplusplus
}
static_assert(sizeof(CvSlot) == 8 && sizeof(CvHeader) == 8 && sizeof(CvArray) == 32);
#endif
#endif
