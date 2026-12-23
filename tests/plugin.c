#include <rook/plugin.h>
#include <stdlib.h>

static int32_t ROOK_PLUGIN_CALL create(const RookPluginHostV1* host, void** out,
                                       RookPluginErrorV1* e) {
    (void)e;
    if (host->abi_major != ROOK_PLUGIN_ABI_MAJOR || host->struct_size < sizeof *host) return 1;
    *out = calloc(1, sizeof(int));
    return !*out;
}
static int32_t ROOK_PLUGIN_CALL answer(void* state, const RookPluginValueV1* args, uint32_t count,
                                       RookPluginValueV1* out, RookPluginErrorV1* e) {
    (void)e;
    if (count != 1 || args[0].tag != ROOK_PLUGIN_INT) return 1;
    out->tag = ROOK_PLUGIN_INT;
    out->value.integer = args[0].value.integer + ++*(int*)state;
    return 0;
}
ROOK_PLUGIN_ENTRY(probe) {
    static const RookPluginFunctionV1 exports[] = {
        ROOK_PLUGIN_FUNCTION("answer", "Int(Int)", answer)};
    static const RookPluginDescriptorV1 desc = {
        ROOK_PLUGIN_HEADER, "probe", "1.0.0", 1, exports, create, free, 0, NULL};
    return &desc;
}
