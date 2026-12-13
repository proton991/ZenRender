# ZenRender

ZenRender is a C++20 rendering library for [ZenRHI](https://github.com/proton991/ZenRHI). The render graph compiles pass declarations into resource versions, a live schedule and portable commands. Applications can supply their own shaders and passes or use the [standard scene renderer](Docs/RenderCore.md) with lighting, shadows and global illumination. The application controls frame cadence, windowing and presentation.

## Use an installed package

```cmake
find_package(ZenRender CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE ZenRender::RDG)
```

Link the backend selected by your application separately. For the Vulkan factory, link `ZenRHI::Vulkan`. ZenRender resolves ZenRHI Core and ZenFoundation through their CMake targets. Use packages with matching major and minor versions, build configurations and runtime libraries.

## Source layout

Public headers under [Include/ZenRender](Include/ZenRender/) and implementations under [Source](Source/) share six directories. Choose a directory by responsibility and a [CMake target](#optional-modules) by the functionality your application needs.

| Directory | Responsibility |
| --- | --- |
| [Renderer](Source/Renderer/) | Compile typed feature graphs, manage views and compose the standard scene pipeline. |
| [Scene](Source/Scene/) | Define scene data and resource contracts, including geometry, lighting and ray queries. |
| [Features](Source/Features/) | Build passes for individual features. [GI](Source/Features/GI/) contains the GI stages and [Shared](Include/ZenRender/Features/Shared/) contains definitions used by C++ and shaders. |
| [Runtime](Source/Runtime/) | Manage the device, frame slots, uploads, presentation and shader program lifetime. |
| [RDG](Source/RDG/) | Validate resource accesses, plan dependencies and queues, record commands and track submission outcomes. |
| [Pipeline](Source/Pipeline/) | Cache GPU pipeline state objects and prepare them for use. This code ships with `ZenRender::RDG`. |

For the full scene renderer and GI, enable `ZENRENDER_BUILD_RENDERCORE=ON` and link `ZenRender::RenderCore`. This [target](CMake/ZenRenderSceneRenderer.cmake) combines the scene-specific code from Renderer, Scene and Features. Include `<ZenRender/Renderer/RendererServer.h>` for the server and `<ZenRender/Scene/SceneResources.h>` for the scene interface. The lightweight `SceneView`, `CopyTexture` and `DrawScene` headers still follow the Scene and Features options below.

## Build from source

Use CMake 3.24 or newer and a C++20 toolchain. For a standalone build, place ZenRender alongside matching checkouts of ZenRHI and ZenFoundation. Pass absolute source paths. If both dependencies are installed, supply their prefixes with `CMAKE_PREFIX_PATH` and omit the two source path settings.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DZEN_RHI_SOURCE_DIR=/src/ZenRHI -DZEN_FOUNDATION_SOURCE_DIR=/src/ZenFoundation \
  -DZENRENDER_BUILD_TESTS=ON -DZENRENDER_BUILD_EXAMPLES=ON
cmake --build build --config Release
ctest --test-dir build -C Release -L unit --output-on-failure
ctest --test-dir build -C Release -L gpu --output-on-failure
cmake --install build --config Release --prefix /path/to/prefix
```

Tests and examples default to off. CPU tests use GoogleTest and ZenRHI TestSupport. Examples require the Vulkan backend and `glslangValidator`. Set `ZENRENDER_BUILD_PRESENTATION=OFF` for a headless build. The windowed example uses SDL3. Examples accept `--inline` and `--threaded`.

- [Compute readback](Example/ComputeReadback.cpp) writes a transient buffer, copies it to a host allocation and checks every element against `17 * i + 3`.
- [Two views](Example/TwoViews.cpp) uses Features to configure two copies, bypass the second and diagnose a bad edit while keeping both views usable.
- [Scene rendering](Example/SceneRendering.cpp) uses Scene and Features to draw a triangle and a textured mesh and compare forward and deferred lighting pixel by pixel.
- [Presentation](Example/Presentation.cpp) renders to an intermediate texture and samples it into a supplied backbuffer.
- [Frame loop](Example/FrameLoop.cpp) uses Runtime to render six frames. Run `ZenRenderFrameLoop --threaded` headless or add `--present` to exercise viewport resize.
- [Stock scene](Example/StockScene.cpp) uses RenderCore and a [triangle scene adapter](Example/TriangleScene.h) to check live GI passes, probe history and rendered pixels offscreen.
- [Programming guide](Docs/RDG.md) covers lifetimes, failure recovery, profiling, migration and pipeline warmup.

To build the examples as a separate headless client, install the desired modules alongside ZenRHI and ZenFoundation. The client discovers the available modules in the installed package.

```sh
cmake -S Example -B client -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/prefix -DZENRENDER_BUILD_PRESENTATION=OFF
cmake --build client --config Release
ctest --test-dir client -C Release -L gpu --output-on-failure
```

## Optional modules

The default installation exports `ZenRender::RDG`. Select additional modules at configure time. Each one can be requested by name in `find_package(ZenRender CONFIG REQUIRED COMPONENTS ...)`.

| CMake setting | Target | Purpose |
| --- | --- | --- |
| `ZENRENDER_BUILD_RENDERER=ON` | `ZenRender::Renderer` | [Typed feature pipelines, view histories and shader replacement](Docs/Renderer.md) |
| `ZENRENDER_BUILD_RUNTIME=ON` | `ZenRender::Runtime` | [Render device, shader programs, uploads, retirement and presentation](Docs/Runtime.md). Enables Renderer. |
| `ZENRENDER_BUILD_SCENE=ON` | `ZenRender::Scene` | A small borrowed view of packed geometry and visible draws |
| `ZENRENDER_BUILD_FEATURES=ON` | `ZenRender::Features` | Texture import and copy, plus indexed scene drawing when Scene is enabled. Enables Renderer. |
| `ZENRENDER_BUILD_RENDERCORE=ON` | `ZenRender::RenderCore` | [Renderer server, standard scene pipeline, GI passes and shaders](Docs/RenderCore.md). Requires GLM and enables Runtime. |

Enable `ZENRENDER_ENABLE_ASYNC_PIPELINES=ON` for optional pipeline preparation on the existing ZenRHI executor. This switch is independent of the renderer and of async compute. The [shader build tool](Tools/Shader/README.md) is also optional. Applications can supply compiled shaders directly.

## Run the stock scene against an installation

Make GLM available through CMake and add `-DZENRENDER_BUILD_RENDERCORE=ON` to the source build above. Install the package, then run the headless client commands. The client uses `zen_render_compile_shaders` to compile the installed shaders with `glslangValidator`. The `ZenRenderStockScene` tests exercise inline and threaded Vulkan execution on a GPU with memory budget reporting. See [RenderCore](Docs/RenderCore.md) for application setup and shader selection.

For a CPU-only check, the [pipeline client](Tests/ScenePipeline) links only `ZenRender::RenderCore`.
It creates, validates and serializes the standard pipeline, then reloads it and
checks the serialized result. Run it from the ZenRender checkout with the installed
dependencies on `CMAKE_PREFIX_PATH`.

```sh
cmake -S Tests/ScenePipeline -B build/consumer -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=/path/to/prefix
cmake --build build/consumer --config Release
ctest --test-dir build/consumer -C Release -L unit --output-on-failure
```
