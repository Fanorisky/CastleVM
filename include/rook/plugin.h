#ifndef ROOK_PLUGIN_H
#define ROOK_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

/* Stable ABI 1.0. Compile separately for each platform's default C ABI. */
#define ROOK_PLUGIN_ABI_MAJOR 1u
#define ROOK_PLUGIN_ABI_MINOR 0u
#define ROOK_PLUGIN_ENTRY_SYMBOL_V1 "rook_plugin_descriptor_v1"
#define ROOK_PLUGIN_MAX_VALUE_BYTES (16u * 1024u * 1024u)
#define ROOK_PLUGIN_MAX_ARGS 64u
#if defined(_WIN32) || defined(__CYGWIN__)
#define ROOK_PLUGIN_CALL __cdecl
#define ROOK_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define ROOK_PLUGIN_CALL
#define ROOK_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define ROOK_PLUGIN_CALL
#define ROOK_PLUGIN_EXPORT
#endif
#ifdef __cplusplus
#define ROOK_PLUGIN_EXTERN extern "C"
#else
#define ROOK_PLUGIN_EXTERN extern
#endif

#ifdef __cplusplus
extern "C" {
#endif
enum {
    ROOK_PLUGIN_VOID = 0,
    ROOK_PLUGIN_INT = 1,
    ROOK_PLUGIN_FLOAT = 2,
    ROOK_PLUGIN_BOOL = 3,
    ROOK_PLUGIN_STRING = 4,
    ROOK_PLUGIN_FLOAT32 = 7,
    ROOK_PLUGIN_BYTES = 8,
    ROOK_PLUGIN_HANDLE = 9
};

/* Byte lengths, including embedded zeros. Inputs are borrowed for the call.
   Returned data must live until the next plugin call or instance shutdown. */
typedef struct RookPluginSliceV1 {
    const uint8_t* data;
    uint64_t size;
} RookPluginSliceV1;
typedef struct RookPluginValueV1 {
    uint32_t struct_size;
    uint32_t tag;
    union {
        int64_t integer;
        double floating;
        float floating32;
        uint32_t boolean;
        RookPluginSliceV1 slice;
        uint64_t handle;
    } value;
} RookPluginValueV1;
typedef struct RookPluginErrorV1 {
    uint32_t struct_size;
    char message[512];
} RookPluginErrorV1;
typedef void(ROOK_PLUGIN_CALL* RookPluginDestroyV1)(void*);

/* All callbacks run synchronously on the owning runtime thread. The host owns
   this table and keeps it alive until destroy returns. A nonzero own() result
   transfers ownership. Pass zero for a resource with no parent. */
typedef struct RookPluginHostV1 {
    uint32_t struct_size, abi_major, abi_minor;
    void* context;
    uint64_t(ROOK_PLUGIN_CALL* own)(void*, const char* type, void* data,
                                    RookPluginDestroyV1 release, uint64_t parent);
    void*(ROOK_PLUGIN_CALL* get)(void*, uint64_t handle, const char* type);
    int32_t(ROOK_PLUGIN_CALL* close)(void*, uint64_t handle);
    const void*(ROOK_PLUGIN_CALL* capability)(void*, const char* name, uint32_t version);
} RookPluginHostV1;

typedef int32_t(ROOK_PLUGIN_CALL* RookPluginCallV1)(void* instance, const RookPluginValueV1* args,
                                                    uint32_t count, RookPluginValueV1* result,
                                                    RookPluginErrorV1* error);
typedef int32_t(ROOK_PLUGIN_CALL* RookPluginCreateV1)(const RookPluginHostV1*, void** instance,
                                                      RookPluginErrorV1* error);
typedef struct RookPluginFunctionV1 {
    uint32_t struct_size;
    const char* name;
    const char* signature; /* Result(Arg,Arg), e.g. Int(Float,Handle<db.Row>) */
    RookPluginCallV1 call;
} RookPluginFunctionV1;
typedef struct RookPluginDependencyV1 {
    const char* name;
    const char* version; /* exact */
} RookPluginDependencyV1;
typedef struct RookPluginDescriptorV1 {
    uint32_t struct_size, abi_major, abi_minor;
    const char* name;
    const char* version;
    uint32_t function_count;
    const RookPluginFunctionV1* functions;
    RookPluginCreateV1 create;
    RookPluginDestroyV1 destroy;
    uint32_t dependency_count;
    const RookPluginDependencyV1* dependencies;
} RookPluginDescriptorV1;
typedef const RookPluginDescriptorV1*(ROOK_PLUGIN_CALL* RookPluginEntryV1)(void);

#ifdef __cplusplus
}
#endif

#define ROOK_PLUGIN_FUNCTION(name, signature, fn)                                                  \
    {sizeof(RookPluginFunctionV1), name, signature, fn}
#define ROOK_PLUGIN_HEADER                                                                         \
    sizeof(RookPluginDescriptorV1), ROOK_PLUGIN_ABI_MAJOR, ROOK_PLUGIN_ABI_MINOR
#define ROOK_PLUGIN_STATIC_SYMBOL(id) rook_plugin_##id##_v1
#ifdef ROOK_PLUGIN_STATIC
#define ROOK_PLUGIN_ENTRY(id)                                                                      \
    ROOK_PLUGIN_EXTERN const RookPluginDescriptorV1* ROOK_PLUGIN_CALL ROOK_PLUGIN_STATIC_SYMBOL(   \
        id)(void)
#else
#define ROOK_PLUGIN_ENTRY(id)                                                                      \
    ROOK_PLUGIN_EXTERN ROOK_PLUGIN_EXPORT const RookPluginDescriptorV1* ROOK_PLUGIN_CALL           \
    rook_plugin_descriptor_v1(void)
#endif
#endif
