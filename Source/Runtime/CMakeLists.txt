add_library(ZenRenderRuntime STATIC RenderDevice.cpp FrameBufferRing.cpp ShaderProgram.cpp StagingUploadQueue.cpp)
add_library(ZenRender::Runtime ALIAS ZenRenderRuntime)
set_target_properties(ZenRenderRuntime PROPERTIES EXPORT_NAME Runtime)
target_link_libraries(ZenRenderRuntime PUBLIC ZenRender::Renderer)
