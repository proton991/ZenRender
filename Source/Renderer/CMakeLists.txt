add_library(ZenRenderRenderer STATIC RenderPipeline.cpp RenderPipelineAsset.cpp Renderer.cpp ReloadableShader.cpp)
add_library(ZenRender::Renderer ALIAS ZenRenderRenderer)
set_target_properties(ZenRenderRenderer PROPERTIES EXPORT_NAME Renderer)
target_include_directories(ZenRenderRenderer PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../Include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(ZenRenderRenderer PUBLIC ZenRender::RDG)
