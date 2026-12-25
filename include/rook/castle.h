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
/* Registers and fields hold one slot. The declared type says which member is in use.
   Bool uses i, and a reference points to the CvHeader of a managed object. */
typedef union CvSlot {
    int64_t i;
    double f;
    float f32;
    void* obj;
} CvSlot;

typedef CvValue (*CvNative)(CvContext*, const CvValue*, int, void*);
typedef enum {
#define ROOK_BUILTIN(id, ...) CV_##id,
#include "builtins.inc"
#undef ROOK_BUILTIN
    CV_BUILTIN_COUNT
} CvBuiltin;

CvValue cv_string(CvContext*, const char*);
const char* cv_chars(CvValue);
CvValue cv_bytes(CvContext*, size_t, const uint8_t*);
const uint8_t* cv_bytes_data(CvValue);
size_t cv_bytes_size(CvValue);
CvValue cv_array(CvContext*, int, const CvValue*);
CvValue cv_new(CvContext*, int, int, const CvValue*);
CvValue cv_get(CvValue, int64_t);
void cv_set(CvValue, int64_t, CvValue);
CvValue cv_length(CvValue);
void cv_push(CvValue, CvValue);
CvValue cv_pop(CvValue);
void cv_remove(CvValue, int64_t);
void cv_clear(CvValue);
CvValue cv_concat(CvContext*, CvValue, CvValue);
CvValue cv_equal(CvValue, CvValue);
void cv_bind(CvContext*, const char*, CvNative, void*);
/* Plugin setup, before entering user code. */
void cv_plugin_require(CvContext*, const char* name, const char* signature);
void cv_plugin_static(CvContext*, const char* name, const char* version, RookPluginEntryV1);

#ifdef __cplusplus
}
#endif
#endif
