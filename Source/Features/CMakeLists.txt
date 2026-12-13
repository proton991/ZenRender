add_library(ZenRenderFeatures STATIC CopyTexture.cpp)
add_library(ZenRender::Features ALIAS ZenRenderFeatures)
set_target_properties(ZenRenderFeatures PROPERTIES EXPORT_NAME Features)
target_include_directories(ZenRenderFeatures PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../Include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(ZenRenderFeatures PUBLIC ZenRender::Renderer)
if(TARGET ZenRender::Scene)
    target_sources(ZenRenderFeatures PRIVATE DrawScene.cpp)
    target_link_libraries(ZenRenderFeatures PUBLIC ZenRender::Scene)
    target_compile_definitions(ZenRenderFeatures PUBLIC ZENRENDER_HAS_SCENE=1)
endif()
