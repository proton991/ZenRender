# Optional desktop scene passes. RDG, Renderer and Runtime stay independent of GLM.
if(NOT TARGET glm::glm AND NOT TARGET glm)
    find_package(glm CONFIG REQUIRED)
endif()
add_library(ZenRenderRenderCore STATIC
    Source/Features/DebugFeature.cpp
    Source/Features/DebugVisualization.cpp
    Source/Features/DeferredLightingRenderer.cpp
    Source/Features/ForwardClusterCulling.cpp
    Source/Features/ForwardDepthSort.cpp
    Source/Features/ForwardDrawCache.cpp
    Source/Features/ForwardFeature.cpp
    Source/Features/ForwardGPUDraws.cpp
    Source/Features/GBufferFeature.cpp
    Source/Features/GI/ComputeVoxelizer.cpp
    Source/Features/GI/GlossyReflections.cpp
    Source/Features/GI/GlossyReflectionsFeature.cpp
    Source/Features/GI/HybridGIRenderer.cpp
    Source/Features/GI/PixelGatherFeature.cpp
    Source/Features/GI/ScreenProbeFeature.cpp
    Source/Features/GI/ScreenProbeGI.cpp
    Source/Features/GI/ScreenProbeGatherFeature.cpp
    Source/Features/GI/VisibilityFeature.cpp
    Source/Features/GI/VoxelGIRenderer.cpp
    Source/Features/GI/VoxelGISettings.cpp
    Source/Features/GI/VoxelRadianceFeature.cpp
    Source/Features/GI/VoxelResourcePlanning.cpp
    Source/Features/GI/VoxelizationFeature.cpp
    Source/Features/GI/VoxelizerBase.cpp
    Source/Features/GI/WorldRadianceCache.cpp
    Source/Features/GI/WorldRadianceCacheFeature.cpp
    Source/Features/LightingFeature.cpp
    Source/Features/PresentationFeature.cpp
    Source/Features/SceneCullingFeature.cpp
    Source/Features/SceneShadowRenderer.cpp
    Source/Features/ShadowFeature.cpp
    Source/Features/SkyboxFeature.cpp
    Source/Features/SkyboxRenderer.cpp
    Source/Features/ToneMappingFeature.cpp
    Source/Features/WorkspaceFeature.cpp
    Source/Renderer/RendererServer.cpp
    Source/Renderer/RendererServerSettings.cpp
    Source/Renderer/ScenePipeline.cpp
    Source/Renderer/ShaderPrograms.cpp
    Source/Renderer/ScenePipelineWarmup.cpp
    Source/Scene/DistanceFieldScene.cpp
    Source/Scene/RenderObject.cpp
    Source/Scene/SceneLighting.cpp
    Source/Scene/SceneOpacityMicromap.cpp
    Source/Scene/SceneRayQuery.cpp)
add_library(ZenRender::RenderCore ALIAS ZenRenderRenderCore)
set_target_properties(ZenRenderRenderCore PROPERTIES EXPORT_NAME RenderCore)
target_link_libraries(ZenRenderRenderCore PUBLIC ZenRender::Runtime)
_zen_render_shader_variants("${CMAKE_CURRENT_BINARY_DIR}/ShaderVariants.h" "" "")
target_include_directories(ZenRenderRenderCore PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(TARGET glm::glm)
    target_link_libraries(ZenRenderRenderCore PUBLIC glm::glm)
else()
    target_link_libraries(ZenRenderRenderCore PUBLIC $<BUILD_INTERFACE:glm> $<INSTALL_INTERFACE:glm::glm>)
endif()
target_compile_definitions(ZenRenderRenderCore PUBLIC
    GLM_FORCE_SWIZZLE GLM_FORCE_RADIANS GLM_FORCE_CTOR_INIT GLM_ENABLE_EXPERIMENTAL)
