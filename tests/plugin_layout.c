/* Compile as C11 or C++20 with the target toolchain and only the installed ABI.
   These offsets describe the tested 32-bit and 64-bit platform C ABIs. */
#include <rook/plugin.h>
#ifdef __cplusplus
#define CHECK(condition) static_assert(condition, #condition)
#else
#define CHECK(condition) _Static_assert(condition, #condition)
#endif

CHECK(ROOK_PLUGIN_ABI_MAJOR == 1);
CHECK(ROOK_PLUGIN_ABI_MINOR == 0);
CHECK(sizeof(float) == 4 && sizeof(double) == 8);
CHECK(sizeof(void*) == 4 || sizeof(void*) == 8);
CHECK(ROOK_PLUGIN_VOID == 0 && ROOK_PLUGIN_INT == 1 && ROOK_PLUGIN_FLOAT == 2);
CHECK(ROOK_PLUGIN_BOOL == 3 && ROOK_PLUGIN_STRING == 4 && ROOK_PLUGIN_FLOAT32 == 7);
CHECK(ROOK_PLUGIN_BYTES == 8 && ROOK_PLUGIN_HANDLE == 9);
CHECK(sizeof(RookPluginErrorV1) == 516);
CHECK(offsetof(RookPluginErrorV1, message) == 4);
CHECK(sizeof(RookPluginSliceV1) == 16);
CHECK(offsetof(RookPluginSliceV1, size) == 8);
CHECK(sizeof(RookPluginValueV1) == 24);
CHECK(offsetof(RookPluginValueV1, value) == 8);
CHECK(sizeof(RookPluginDependencyV1) == 2 * sizeof(void*));
CHECK(sizeof(RookPluginFunctionV1) == 4 * sizeof(void*));
CHECK(offsetof(RookPluginFunctionV1, call) == 3 * sizeof(void*));
CHECK(sizeof(RookPluginHostV1) == (sizeof(void*) == 8 ? 56 : 32));
CHECK(offsetof(RookPluginHostV1, context) == (sizeof(void*) == 8 ? 16 : 12));
CHECK(offsetof(RookPluginHostV1, capability) == (sizeof(void*) == 8 ? 48 : 28));
CHECK(sizeof(RookPluginDescriptorV1) == (sizeof(void*) == 8 ? 80 : 44));
CHECK(offsetof(RookPluginDescriptorV1, name) == (sizeof(void*) == 8 ? 16 : 12));
CHECK(offsetof(RookPluginDescriptorV1, functions) == (sizeof(void*) == 8 ? 40 : 24));
CHECK(offsetof(RookPluginDescriptorV1, dependencies) == (sizeof(void*) == 8 ? 72 : 40));
