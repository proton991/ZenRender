# ZenRender

ZenRender is a C++20 render graph for [ZenRHI](https://github.com/proton991/ZenRHI). An application supplies a device, an existing command-list executor, shaders and any persistent resources. The graph compiles pass declarations into resource versions, a live schedule and portable commands. The application keeps control of frame cadence, windowing and presentation.

## Use an installed package

```cmake
find_package(ZenRender CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE ZenRender::RDG)
```

Link the backend selected by your application separately. For the Vulkan factory, link `ZenRHI::Vulkan`. ZenRender resolves ZenRHI Core and ZenFoundation through their CMake targets. Use packages with matching major and minor versions, build configurations and runtime libraries.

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

Tests and examples default to off. CPU tests use GoogleTest and ZenRHI TestSupport. Examples require the Vulkan backend and `glslangValidator`. Set `ZENRENDER_BUILD_PRESENTATION=OFF` for a headless build. The windowed example uses SDL3. Both examples accept `--inline` and `--threaded`.

- [Compute readback](examples/ComputeReadback.cpp) writes a transient buffer, copies it to a host allocation and checks every element against `17 * i + 3`.
- [Presentation](examples/Presentation.cpp) renders to an intermediate texture and samples it into a supplied backbuffer.
- [Programming guide](docs/RDG.md) covers lifetimes, failure recovery, profiling, migration and pipeline warmup.

## Optional modules

The default installation exports `ZenRender::RDG`. Select additional modules at configure time. Each one can be requested by name in `find_package(ZenRender CONFIG REQUIRED COMPONENTS ...)`.

| CMake setting | Target | Purpose |
| --- | --- | --- |
| `ZENRENDER_BUILD_RENDERER=ON` | `ZenRender::Renderer` | [Typed feature pipelines, view histories and shader replacement](docs/Renderer.md) |
| `ZENRENDER_BUILD_SCENE=ON` | `ZenRender::Scene` | A small borrowed view of packed geometry and visible draws |
| `ZENRENDER_BUILD_FEATURES=ON` | `ZenRender::Features` | Texture import and copy, plus indexed scene drawing when Scene is enabled. Enables Renderer. |

Enable `ZENRENDER_ENABLE_ASYNC_PIPELINES=ON` for optional pipeline preparation on the existing ZenRHI executor. This switch is independent of the renderer and of async compute. The [shader build tool](tools/Shader/README.md) is also optional. Applications can supply compiled shaders directly.
