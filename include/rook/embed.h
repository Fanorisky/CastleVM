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

/* Plugin-aware entry points keep the original CvHost ABI intact. Each source
   must specify an expected identity and exactly one static entry or absolute
   library path. Dynamic libraries require trust_libraries == 1. */
typedef struct {
    const char* name;
    const char* version;
    const char* library;
    RookPluginEntryV1 entry;
} CvPluginSourceV1;

typedef struct {
    uint32_t struct_size;
    uint32_t trust_libraries;
    uint32_t count;
    const CvPluginSourceV1* sources;
} CvPluginsV1;

int cv_run_file_with_plugins(const char* file, const CvHost* host, const CvPluginsV1* plugins,
                             int* result, char* error, size_t capacity);
int cv_run_bytes_with_plugins(const void* bytes, size_t length, const CvHost* host,
                              const CvPluginsV1* plugins, int* result, char* error, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
