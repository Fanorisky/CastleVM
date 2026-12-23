# Header-only SDK. A plugin consumes only the host's table and never links CastleVM.
if(NOT TARGET RookPlugin::Headers)
    get_filename_component(_rook_plugin_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
    add_library(RookPlugin::Headers INTERFACE IMPORTED)
    set_target_properties(RookPlugin::Headers PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_rook_plugin_root}/include")
    unset(_rook_plugin_root)
endif()
