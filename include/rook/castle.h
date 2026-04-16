#ifndef ROOK_CASTLE_H
#define ROOK_CASTLE_H
#include "plugin.h"
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct CvContext CvContext;
typedef enum {
    CV_VOID,
    CV_INT,
    CV_FLOAT,
    CV_BOOL,
    CV_STRING,
    CV_ARRAY,
    CV_OBJECT,
    CV_FLOAT32,
    CV_BYTES,
    CV_HANDLE
} CvTag;
typedef struct CvValue {
    union {
        int64_t i;
        double f;
        float f32;
        void* obj;
    };
    CvTag tag;
} CvValue;
static inline CvValue cv_void(void) {
    CvValue v;
    v.tag = CV_VOID;
    v.i = 0;
    return v;
}
static inline CvValue cv_int(int64_t i) {
    CvValue v;
    v.tag = CV_INT;
    v.i = i;
    return v;
}
static inline CvValue cv_float(double f) {
    CvValue v;
    v.tag = CV_FLOAT;
    v.f = f;
    return v;
}
static inline CvValue cv_float32(float f) {
    CvValue v;
    v.tag = CV_FLOAT32;
    v.f32 = f;
    return v;
}
/* Avoid an out-of-range cast at the binary32 overflow midpoint. */
static inline float cv_narrow(double f) {
    if (f > FLT_MAX) return f < 0x1.ffffffp127 ? FLT_MAX : INFINITY;
    if (f < -FLT_MAX) return f > -0x1.ffffffp127 ? -FLT_MAX : -INFINITY;
    return (float)f;
}
static inline CvValue cv_bool(int b) {
    CvValue v;
    v.tag = CV_BOOL;
    v.i = b != 0;
    return v;
}
static inline CvValue cv_add(CvValue a, CvValue b) {
    return cv_int((int64_t)((uint64_t)a.i + (uint64_t)b.i));
}
static inline CvValue cv_sub(CvValue a, CvValue b) {
    return cv_int((int64_t)((uint64_t)a.i - (uint64_t)b.i));
}
static inline CvValue cv_and(CvValue a, CvValue b) {
    return cv_int(a.i & b.i);
}
static inline CvValue cv_or(CvValue a, CvValue b) {
    return cv_int(a.i | b.i);
}
static inline CvValue cv_xor(CvValue a, CvValue b) {
    return cv_int(a.i ^ b.i);
}
static inline CvValue cv_mul(CvValue a, CvValue b) {
    return cv_int((int64_t)((uint64_t)a.i * (uint64_t)b.i));
}

typedef CvValue (*CvNative)(CvContext*, const CvValue*, int, void*);
typedef enum {
#define ROOK_BUILTIN(id, ...) CV_##id,
#include "builtins.inc"
#undef ROOK_BUILTIN
    CV_BUILTIN_COUNT
} CvBuiltin;

typedef struct {
    const char* name;
    int registers, params;
} CvFunction;
typedef struct {
    const char* name;
    const int* methods;
    const int* dispatch;
} CvClass;
typedef struct {
    const char* const* files;
    const CvFunction* functions;
    const CvClass* classes;
} CvModule;
typedef void (*CvSetup)(CvContext*);
typedef CvValue (*CvCode)(CvContext*, const CvValue*);

CvValue cv_string(CvContext*, const char*);
const char* cv_chars(CvValue);
CvValue cv_bytes(CvContext*, size_t, const uint8_t*);
const uint8_t* cv_bytes_data(CvValue);
size_t cv_bytes_size(CvValue);
CvValue cv_array(CvContext*, int, const CvValue*);
CvValue cv_new(CvContext*, int, int, const CvValue*);
CvValue cv_extend(CvValue parent, int base, int derived, int count, const CvValue* fields);
/* Shared failure path for managed and compiled array access. */
#ifdef __cplusplus
[[noreturn]]
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Noreturn
#endif
void cv_bounds_error(int64_t index, size_t length);
/* Untraced numeric storage owned by the active frame. Growth invalidates
   pointers into the previous storage. Pass NULL on the first call. */
void* cv_grow_buffer(CvContext*, void* previous, int64_t* capacity, size_t stride, int64_t hint);
CvValue cv_get(CvValue, int64_t);
void cv_set(CvValue, int64_t, CvValue);
int cv_dispatch(CvContext*, CvValue, int);
int cv_method(CvContext*, CvValue, int);
CvValue cv_length(CvValue);
void cv_push(CvValue, CvValue);
CvValue cv_pop(CvValue);
void cv_remove(CvValue, int64_t);
void cv_clear(CvValue);
CvValue cv_concat(CvContext*, CvValue, CvValue);
CvValue cv_equal(CvValue, CvValue);
CvValue cv_div(CvValue, CvValue);
CvValue cv_mod(CvValue, CvValue);
/* Shift counts outside 0 to 63 raise an error. Right shifts keep the sign. */
CvValue cv_shl(CvValue, CvValue);
CvValue cv_shr(CvValue, CvValue);
CvValue cv_fdiv(CvValue, CvValue);
CvValue cv_fdiv32(CvValue, CvValue);
CvValue cv_builtin(CvContext*, int, const CvValue*);
CvValue cv_external(CvContext*, const char*, CvTag, const CvValue*, int);
/* Test headroom before a native call sequence elides logical frames. */
int cv_stack_fits(const CvContext*, size_t frames, size_t registers);
CvValue* cv_enter(CvContext*, int, const CvValue*);
void cv_tick(CvContext*, int, int, int);
CvValue cv_leave(CvContext*, CvValue);
int cv_start(int, char**, const CvModule*, CvCode, CvSetup);
void cv_bind(CvContext*, const char*, CvNative, void*);
/* Runtime setup operations used by generated C, before entering user code. */
void cv_plugin_require(CvContext*, const char* name, const char* signature);
void cv_plugin_static(CvContext*, const char* name, const char* version, RookPluginEntryV1);
/* Lets worker threads run this module. Both tables hold one entry per function. */
void cv_threads(CvContext*, const CvCode* checked, const CvCode* optimized);
/* The current thread's stop request, nonzero once set. Read it atomically and call
   cv_stop to unwind the worker. */
const int* cv_stop_flag(void);
#ifdef __cplusplus
[[noreturn]]
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Noreturn
#endif
void cv_stop(void);
CvValue* cv_args(CvContext*, int);

#ifdef __cplusplus
}
#endif
#endif
