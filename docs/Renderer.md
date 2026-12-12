# Composing features

Enable `ZENRENDER_BUILD_RENDERER` and link `ZenRender::Renderer`. Include `<ZenRender/Renderer/Renderer.h>`. This target depends only on [RDG](RDG.md) and its transitive dependencies.

## Setup

A `RenderFeatureType` contains a name, input and output contracts, parameter defaults, capability names and a factory. Register only the implementations the application needs. The factory returns a new `UniquePtr<RenderFeature>` per live view and named step. It gets the validated setup parameters in declaration order. Copy parameter values before returning and keep any services captured by the factory alive for the configured renderer.

```cpp
RenderPipeline pipeline;
pipeline.inputs = {RenderPort::Host<RHIResourcePtr<RHITexture>>("target"),
                   RenderPort::Host<bool>("enabled")};
pipeline.steps = {
    {"produce", "Produce", {{"target", {{}, "target"}}}},
    {"temporal", "Temporal", {{"source", {"produce", "color"}}},
     {}, "enabled", {{"filtered", {"produce", "color"}}}},
    {"present", "Present", {{"source", {"temporal", "filtered"}},
                              {"target", {{}, "target"}}}}};
pipeline.results = {{"present", "presented"}};
```

A source with an empty instance names a host input. The other sources name logical outputs. Each gated step declares one alternate source per output. Both paths participate in setup validation. In this example a disabled filter forwards the producer's color to the presentation feature. The [two-view exercise](../tests/RendererExercise.cpp) provides the complete implementations.

Call `renderer.Configure(pipeline, registry, availableCapabilities)` with the capabilities the host has actually enabled. Configuration checks names, ports, known formats, parameters, gates, required results and cycles before constructing views. It copies the validated plan. A failed configuration preserves the prior plan. Remove all live views before replacing a plan. Check the returned status and `renderer.GetError()` at each step.

## Frame construction

Call `renderer.AddView(stableViewId)` once per view. Use `renderer.HasView(stableViewId)` if views appear on demand. One renderer keeps separate feature objects for each view, even when the same type appears multiple times in one definition.

```cpp
const RenderInput inputs[]{RenderInput::Bind("target", target),
                           RenderInput::Bind("enabled", enabled)};
const RDGSubmission submitted = renderer.Render(stableViewId, inputs, viewport, {.capture = &snapshot});
```

The host owns frame boundaries, the viewport and its RHI executor. Bind lvalues of exactly the declared types. The renderer borrows them through the call, including any spans nested inside them. The host must keep underlying GPU resources valid for their uses as described in the RDG guide. Pass a null viewport for offscreen rendering.

Inside a feature's `Build`, read host data with `Input<T>`, retrieve resources with `Texture` or `Buffer`, add passes to `Graph()` and publish logical handles with `Output`. A pass inherits the feature's `Instance()` label unless it already has one. For a color or depth attachment created by a preceding graphics pass, `Graph().GetAttachment(outputTag)` returns its logical texture. An unknown tag fails the graph.

To share a typed bundle between steps, declare a `RenderPort::Host<T>` on both sides of the connection. Publish it with `build.Output(name, value)` and read it with `build.Input<T>(name)`. The value is borrowed through the last consuming step. Store it in a feature member or in host storage that survives the build. A local variable in the producer expires too soon. Only texture and buffer ports can supply required results.

With `Render` or `Prepare`, the renderer begins, closes and resets its own graph. Only `Render` submits. Every required result must be the final explicit write version of an imported resource. This gives RDG a persistent destination and retains its producer. Intermediate resources may be transient and RDG can still cull unused work.

## Adding features to a host graph

Use `renderer.Build(graph, stableViewId, inputs)` between `graph.Begin()` and `graph.End()` on the same RDG context. The host may add passes before and after the call. It owns preparation, submission, polling, history updates and reset. A renderer used only this way allocates no standalone graph. The [host graph test](../tests/RendererTests.cpp) shows preparation and a single submission.

Each required result must have a writer among the passes added by this call. The host graph also accepts imported handles with automatic version selection so features can share a target with existing passes that bind its RHI pointer. Explicit handles must select the final version at the end of the call. An earlier host write alone cannot satisfy a result.

Check the return value before continuing. A failed build invalidates the open graph. Inspect `renderer.GetError()` and start a fresh recording before retrying. Calling `TrackHistory` fails this mode because the renderer never sees the host's submission outcome. Discard staged host updates on preparation or cancellation and confirm queued updates in submission order.

The renderer releases its port bindings when `Build` returns. Copy logical handles into pass callbacks by value. Keep any data borrowed by a callback, including feature members, scene views and nested spans, alive and unchanged through the host's last recording of that graph.

## History and handoff

All renderer operations and callbacks run on the render owner. Calls from a feature back into the same renderer are rejected. A feature owns its persistent RHI resources, imports them anew on each build and chooses its own invalidation policy. Keep graph handles within their build. To update history, call `TrackHistory` with the explicit write version of the next imported resource. RDG requires a writer and retains imported writes. Tracking a transient value or selecting an initial version fails the build. After every feature has run, the renderer rejects a history or required result superseded by a later write to the same allocation. It discards staged histories before submission.

The renderer sends one `OnSubmission` outcome per participating instance and frame, plus a provisional event when the executor queues work. `Frame()` is a renderer-local sequence number for matching these events.

| Event | Feature action |
| --- | --- |
| `eDiscarded` | Discard the staged change after preparation, invalid work or an abandoned build. |
| `eQueued` | Preserve the last accepted state and stage the new state for later frames in submission order. |
| `eAccepted` | Commit the matching change after native acceptance. |
| `eRejected` | Drop the rejected change. A failed queued handoff blocks subsequent work on that context. |

A bypassed feature receives no update. `Prepare` cannot advance history. `Render` polls completed handoffs before building the next graph. Call `renderer.Poll()` explicitly when frames stop, or `renderer.Poll(true)` to drain CPU handoffs at shutdown. A pending history prevents `RemoveView` until confirmation. Native acceptance alone does not permit recycling GPU storage. Use the submission's retirement requirements or the host's completed frame slots to determine when a resource may be reused. Destroy the renderer before its context.

## Reusable features and view data

Enable `ZENRENDER_BUILD_FEATURES=ON`, link `ZenRender::Features` and include `<ZenRender/Features/CopyTexture.h>`. Each function in `zen::rc::features` registers one implementation on the supplied registry and returns false on failure.

| Registration | Input ports | Output |
| --- | --- | --- |
| `RegisterTextureInput(registry)` | `image` holds a host `RHIResourcePtr<RHITexture>` | `color` imports the texture with preserved RDG state |
| `RegisterCopyTexture(registry)` | `source` selects a logical texture and `target` holds a host image | `color` selects the version written to the target |
| `RegisterDrawScene(registry, shader)` | `view` holds a `SceneView` and `target` holds a host image | `color` selects the cleared and drawn target |

The [copy test](../tests/FeatureTests.cpp) compares `AddCopyTexturePass` on an open graph with a configured `TextureInput` → `CopyTexture` pipeline. Both require distinct 2D color images of equal format and extent, one mip, one layer, one sample and matching transfer source/destination usage. For inputs produced outside RDG, use an application adapter to declare the actual import state and ensure producer completion and visibility.

The drawing feature requires both Scene and Features. Include `<ZenRender/Features/DrawScene.h>`. A `SceneView` borrows one packed vertex stream, one 16- or 32-bit unsigned index stream and a span of visible indexed triangle draws. The supplied descriptor-free vertex/fragment shader must reflect the vertex stride and a 64-byte vertex-stage push constant containing the column-major world-to-clip matrix. Each draw uses local indices with a base vertex. The host validates the actual index values when populating the buffer. The feature checks declared ranges against both streams without GPU readback. The pass clears one color attachment and draws in list order without a depth attachment. Material binding, scene traversal and visibility belong to the host.

## Replacing a shader

Include `<ZenRender/Renderer/ReloadableShader.h>` with Renderer enabled. The host owns file watching, compilation and RHI shader creation. A [build tool](../tools/Shader/README.md) can supply a dependency manifest. The renderer needs an immutable reflected shader from the same device.

```cpp
// With ZENRENDER_ENABLE_ASYNC_PIPELINES=ON, require the compute variant before publication.
ReloadableShader program(context, initialShader, [](RDGContext& owner, RHIShader* candidate) {
    return owner.TryPreparePipeline(RHIComputePipelineCreateInfo{candidate});
});
```

1. Check `program.Get()` for a valid initial shader. Call `BeginReload()` on the render owner before scheduling a change. Carry the nonzero generation token through compilation. A newer request cancels its predecessor.
2. On compilation failure call `Cancel(generation)`. Otherwise pass the new shader to `TryPublish(generation, candidate)` on the owner. The program checks the device, stage sequence, named bindings and access, block sizes, vertex layout, push constant size and stages, and specialization IDs, types and stages. The host checks details absent from the reflection contract, including member offsets and shader semantics.
3. Retry with the same token and candidate after `ePending` or `eBusy`. The optional [pipeline preparation](RDG.md#optional-asynchronous-preparation) callback must check every required variant and return `eReady` only once they are all usable. Without a callback the compatible shader publishes immediately. The reload mechanism never waits for compilation.
4. On `eFailed`, inspect the returned RHI error. The active shader and its cache entries remain usable. On `eReady`, use `program.Get()` in new builds. Replacing or abandoning a shader invalidates its own cached and pending variants. Recorded graphs and submitted command batches retain their references independently. Rebuild features that pinned a particular shader at registration to change their program.

Keep the context alive through destruction of the reload object. The [reload tests](../tests/ShaderReloadTests.cpp) cover replacement while the RHI worker is processing an earlier frame and a late failure during preparation.
