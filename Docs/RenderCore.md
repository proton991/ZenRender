# Standard scene rendering

Build with `ZENRENDER_BUILD_RENDERCORE=ON` and link `ZenRender::RenderCore` for the [scene pipeline](../Source/Renderer/ScenePipeline.cpp), its 18 features and the [renderer server](../Include/ZenRender/Renderer/RendererServer.h). This optional target links `ZenRender::Runtime` and GLM. The default RDG build has no GLM, scene or shader dependency.

In the [source tree](../README.md#source-layout), `Renderer/` contains the scene composition, `Scene/` defines the data an application supplies and `Features/` contains the pass implementations. The [GI stages](../Source/Features/GI/) use [shared C++ and shader definitions](../Include/ZenRender/Features/Shared/).

The [stock scene example](../Example/StockScene.cpp) renders a triangle with screen-probe GI. It checks the live passes and reads back probe age, triangle color and sky color. For a small indexed mesh with your own shaders, [SceneRendering](../Example/SceneRendering.cpp) demonstrates the lightweight Features module.

## Build the stock shaders

The [installed package](../README.md#run-the-stock-scene-against-an-installation) includes shader sources and a CMake helper. A Vulkan application can compile its modules with `glslangValidator` during its own build.

```cmake
find_package(ZenRender CONFIG REQUIRED COMPONENTS RenderCore)
target_link_libraries(my_app PRIVATE ZenRender::RenderCore ZenRHI::Vulkan)
set(shader_dir "${CMAKE_CURRENT_BINARY_DIR}/SpvShaders")
zen_render_compile_shaders(MyShaders "${shader_dir}")
add_dependencies(my_app MyShaders)
target_compile_definitions(my_app PRIVATE STOCK_SHADER_DIR="${shader_dir}")
```

Deploy the compiled directory with its subdirectories intact. The helper accepts additional shader source directories after the output directory. It supplies the stock include paths and emits the variants used by the library's shader manifest. The source and shared header roots are `ZenRender_SHADER_DIR` and `ZenRender_INCLUDE_DIR`.

## Run a scene

1. Create a [RenderDevice](Runtime.md) with `RenderDevice device(std::move(executor), true, STOCK_SHADER_DIR)`. The second argument permits async compute. Call `device.Init()` for headless use or pass the main viewport.
2. Include `<ZenRender/Renderer/ShaderPrograms.h>` and check `BuildShaderPrograms(device)` before constructing the server. Each device registers its supported programs and selects available opacity micromap and invocation reorder variants. Use `BuildShaderPrograms(device, true)` to enable both compact hit buffers and their matching shader variants. For separately loaded programs, call `ConfigureShaderVariants` before loading any modules.
3. Implement [SceneResources](../Include/ZenRender/Scene/SceneResources.h) over a committed snapshot. The [triangle adapter](../Example/TriangleScene.h) shows the [GPU layouts](../Include/ZenRender/Scene/SceneData.h), draw ranges, material data, transforms, lights and environment. Use stable renderable indices for draw constants and history, and stable mesh identities while acceleration structures are cached.
4. Include `<ZenRender/Renderer/RendererServer.h>`. Construct one application-owned `RendererServer server(device, settings)` and call `server.SetRenderScene(&scene)`. The default `RendererSettings` selects PBR. For the example's GI setup, set `settings.algorithm = RenderAlgorithm::eVoxelGI` and call `ApplyVoxelGIPreset(VoxelGIPreset::Optimal, settings.gi)` before construction.
5. Supply a `RenderView` with color and depth attachments, extent and a stable history ID. Optionally call `PrecacheSceneView(view)` during loading. For each frame, check `server.DispatchRenderWorkloads(view)` and call `device.NextFrame()` once. The server prepares the frame, submits its graph and updates the services that recorded work. Use `GetRenderingStatus()` for the effective algorithm and fallback reason. Compute GI may render PBR while `IsPreparingGI()` is true.
6. Keep the scene and its resources alive while borrowed. Retire outstanding work before replacing or detaching a scene between frames. Destroy the server before the scene resources and device.

## Author a pipeline

Include `<ZenRender/Renderer/ScenePipeline.h>`. Use `CreateScenePipeline(pipeline)` to populate a `RenderPipeline` with the native factories, host type identifiers, named steps and connections. The [installed consumer](../Tests/ScenePipeline/ScenePipelineTest.cpp) shows how to validate and round-trip it without creating a GPU device.

Apply edits between frames with `server.ConfigureScenePipeline(pipeline, diagnostic)`. A rejected edit leaves the previous pipeline active. Saved pipelines contain the graph definition. The host supplies the live scene and compiled shaders.

For direct [Renderer](Renderer.md) use, bind the ten inputs declared in `CreateScenePipeline` on each build. [SceneInputs.h](../Include/ZenRender/Features/SceneInputs.h) defines the borrowed service bundles. Append the view to an open graph with `Renderer::Build`. The graph owner finalizes and submits exactly once. Clear recording flags before each attempt and report the outcome only to services that recorded work, including visibility during PBR fallback.

## GI and lighting

Visibility chooses the GBuffer layout before culling. The world cache prepares one view's gather state. ScreenProbeGather publishes an optional result. PixelGather selects the completed probes or records the pixel path, then publishes `LightingSources`. The provisional pin cannot be connected directly to Lighting. A missing sampler selects the PBR path.

The gather snapshots the final RDG handles, sampler, shadow reuse flag and forward reflection flags. Lighting, Forward and ToneMapping consume that snapshot. Debug still borrows the diagnostic owner. Scene shadowing, hardware visibility and the world cache retain their own state.

| Signal | Contract for the current view and build |
| --- | --- |
| Sky and bounce | Linear RGB diffuse lighting in scene units, indexed by receiver pixel in the current render extent. A disabled sky can use a 1×1 zero texture. |
| Specular | Linear RGB reflected radiance. Alpha carries the receiver's environment visibility. Use only with the matching receiver identity, depth and material inputs. |
| Probe age | Optional raw probe history texture consumed by luminance capture when probe history exists. |
| Surface and depth | The matching GBuffer receiver key and device depth. Screen coordinates follow the current view, independent of swapchain extent. |

The [composition shader](../Shaders/VoxelGI/hybrid_composition.glsl) uses sampled floating-point textures for the lighting channels. Normal output uses RGBA16F where available. Pixel history and reference paths can use RGBA32F. Bind the declared view format and extent from the producer. A history texture must be imported again on a later build.

Skybox visibility controls both the scene background and the HDR background used by forward materials. It leaves the illumination environment enabled. Conditional steps and groups may bypass outputs only with matching pin types. A client with shared history, scene targets or overlay services should additionally validate that its required writers feed the requested result before applying an edit.
