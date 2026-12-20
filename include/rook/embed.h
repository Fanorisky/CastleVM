#ifndef ROOK_EMBED_H
#define ROOK_EMBED_H
#include <rook/castle.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char* name;
    CvNative callback;
    void* user;
} CvBinding;

typedef struct {
    const CvBinding* bindings;
    size_t count;
    uint64_t instruction_limit;
    uint64_t frames;
    int headless;
    const char* assets;
} CvHost;

/* Each invocation owns an isolated VM. Returns zero on success. The Rook main
   result is returned separately. A nonempty error buffer is always terminated.
   The host must keep its callbacks and user data alive for the whole call. */
int cv_run_file(const char* file, const CvHost* host, int* result, char* error, size_t capacity);
int cv_run_bytes(const void* bytes, size_t length, const CvHost* host, int* result, char* error,
                 size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
