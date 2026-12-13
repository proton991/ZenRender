add_library(ZenRenderScene INTERFACE)
add_library(ZenRender::Scene ALIAS ZenRenderScene)
set_target_properties(ZenRenderScene PROPERTIES EXPORT_NAME Scene)
target_include_directories(ZenRenderScene INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../Include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(ZenRenderScene INTERFACE ZenRHI::Core)
