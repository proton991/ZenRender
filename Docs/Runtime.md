# Frame ownership

Build with `ZENRENDER_BUILD_RUNTIME=ON` and link `ZenRender::Runtime`. The application
selects a backend and transfers its executor into a `zen::rc::RenderDevice`
from `<ZenRender/Runtime/RenderDevice.h>`.
A device owns its RDG context, shader programs, frame graph, upload queue, frame slots and every
viewport it creates. The render thread controls these objects and records the
frame. The executor determines the number of slots and submits the recording
inline or on the RHI worker.
Separate devices can advance independently.

The [frame loop](../Example/FrameLoop.cpp) runs one pipeline against an offscreen
texture or a window. Create the optional viewport before `device.Init(viewport)`.
For headless rendering, call `device.Init()`. Construct a `Renderer` with
`device.GetRDGContext()` and configure it once.

## Named shader programs

Pass the compiled module directory as the third argument to
`RenderDevice(std::move(executor), asyncCompute, shaderDirectory)`. Absolute
module paths work independently of this directory. Each device resolves
`SetShaderProgramName` through its own `GetShaderProgramManager()`. A host can
override lookup with a `RenderGraph::ShaderResolver` that returns a shader
from the same device. Graph-only clients can still use `SetShader` directly.

For custom programs, use [ShaderProgram.h](../Include/ZenRender/Runtime/ShaderProgram.h).
Check that a file program has a shader before transferring ownership to
`StoreProgram` with `ZEN_NEW`. Perform registration and lookup on the render
thread. Replacing a shader requires rebuilding any graph that named it.
The device retires registered shaders during teardown. Release independently
owned programs first. For the [standard scene renderer](RenderCore.md), link
`ZenRender::RenderCore` and call `BuildShaderPrograms(device)` from
[Renderer/ShaderPrograms.h](../Include/ZenRender/Renderer/ShaderPrograms.h).
Check that registration succeeded before creating the server.

## Per frame

1. Call `PrepareFrame(viewport)` to collect native outcomes and retry deferred
   swapchain recreation. Reacquire the viewport attachments after this call.
2. Bind live inputs. Use `DispatchFrame({&renderer, viewId, inputs, viewport})`
   to add the view on first use, open the device graph, build the view and submit.
   Omit the viewport for offscreen submission. A null renderer selects an empty
   frame, which leaves the view histories untouched.
3. Act on the returned `RenderFrameResult` and call `NextFrame()` once. Keep
   building through a temporary decline or a suspended surface. A failed build
   needs correction. A blocked device requires teardown.

Offscreen frame dispatch waits for native acceptance in both execution modes.
A threaded presentation can return `eSubmitted` when the executor queues the
recording. Check `PollFrameSubmissions()` for later rejection. Passing `true`
waits for native acceptance. GPU completion is a separate boundary. The device
checks completion before slot reuse and deferred releases. Use
`WaitForPreviousFrames()` when a shutdown or a CPU readback needs the device drained.
Release the renderer and application resources before destroying the device.
Keep windows alive until the corresponding viewport is destroyed.

## Choosing who submits

`DispatchFrame` uses `Renderer::Build` on the device graph. The host owns history
outcomes. A successful `FrameRequest::precache` discards the build and returns
`eDeclined` so the host preserves its existing histories. For a larger open graph,
call `Renderer::Build` directly and have the graph owner finish it, submit via
`ExecuteRenderGraph` and report outcomes.

Features that call `TrackHistory` use [renderer-owned submission](Renderer.md)
through `Renderer::Render`. In that mode the host manages the executor frame
boundaries and calls `Renderer::Poll` for pending history outcomes.
