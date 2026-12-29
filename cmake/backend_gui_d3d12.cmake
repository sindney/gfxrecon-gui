# Included after the pinned upstream project() by the D3D12 backend build helper.
# This tool set is used only for D3D12 captures, so the Vulkan replay patches are not
# applied; the capture-control bridge in gfxrecon_encode is shared with the Vulkan
# layer and the D3D12 capture libraries link it.
if(PROJECT_NAME STREQUAL "GFXReconstruct")
    include("${CMAKE_CURRENT_LIST_DIR}/gui_capture_control.cmake")
    include("${CMAKE_CURRENT_LIST_DIR}/gui_d3d12_dump.cmake")
    include("${CMAKE_CURRENT_LIST_DIR}/gui_d3d12_replay_console.cmake")
endif()
