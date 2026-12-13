# Composing features

Enable `ZENRENDER_BUILD_RENDERER` and link `ZenRender::Renderer`. Include `<ZenRender/Renderer/Renderer.h>`. This target depends only on [RDG](RDG.md) and its transitive dependencies.

For the [standard scene pipeline](RenderCore.md), link `ZenRender::RenderCore`. It adds the [scene composition](../Include/ZenRender/Renderer/ScenePipeline.h) and [renderer server](../Include/ZenRender/Renderer/RendererServer.h) alongside the general graph API in `ZenRender/Renderer/`.

## Authoring a pipeline

The [two-view example](../Example/TwoViews.cpp) compiles one graph for two views. Each call to `AddFeature<T>` looks up a native C++ feature by type. The first call registers its static `RenderFeatureType T::Type()`. Repeated instances share the contract and factory. Choose a distinct stable name for each step.

```cpp
using Image = RHIResourcePtr<RHITexture>;
RenderPipeline graph;
const RenderSource image = graph.AddInput<Image>("image");
const RenderSource target = graph.AddInput<Image>("target");
const RenderSource extra = graph.AddInput<Image>("extra");
const RenderSource enabled = graph.AddInput<bool>("enabled");
const RenderSource first{"First", "color"};
graph.results = {{"Second", "color"}};
const bool configured =
    graph.AddFeature<features::TextureInput>("Read", {{"image", image}})
    && graph.AddFeature<features::CopyTexture>("First", {{"source", {"Read", "color"}}, {"target", target}})
    && graph.AddFeature<features::CopyTexture>("Second", {{"source", first}, {"target", extra}},
                                                {}, enabled.port, {{"color", first}})
    && renderer.Configure(graph);
```

This uses the [copy features](#reusable-features-and-view-data) and assumes an initialized source. The executable clears a texture first. With `enabled` false, `Second` forwards the written version from `First`. Set `RenderStep::disabled` to force the bypass for every frame. Both routes require a compatible source for every output.

`RenderPipeline::Validate(diagnostic, availableCapabilities)` checks the definition without creating features or requiring a device. `Renderer::Configure` uses the same compiler. Check its status and inspect `GetDiagnostic().instance`, `.port` and `.message` on failure. A validation visitor can inspect each retained native instance with its resolved defaults and determine whether a step is conditional, produces a requested result directly, or feeds a result transitively. Dynamic gates consider both routes.

The compiler orders steps by data dependencies. A feature can opt into `allowCulling` if an unused output means it can skip all work. Leave it off for observable side effects such as presentation, captures and history updates. A subgraph retains its internal side effects. RDG independently chooses the live GPU passes from their actual resource accesses.

## Explicit registration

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

A source with an empty instance names a host input. The other sources name logical outputs. Each gated step declares one alternate source per output. Both paths participate in setup validation. In this example a disabled filter forwards the producer's color to the presentation feature. The [two-view exercise](../Tests/RendererExercise.cpp) provides the complete implementations.

Call `renderer.Configure(pipeline, registry, availableCapabilities)` with the capabilities the host has actually enabled. This overload uses the supplied registry in place of `pipeline.registry`. For native factories that require live shaders or services, populate `pipeline.registry` directly and use `renderer.Configure(pipeline)`. The editor can enumerate `registry.Types()` and use `input.Accepts(source)` for compatible pins. Numeric defaults may specify inclusive minimum and maximum values. The compiler checks their range, finite values, parameter types, required inputs, known formats, gates, results and cycles.

## Saving and reopening a graph

```cpp
std::string bytes;
std::string error;
RenderDiagnostic diagnostic;
RenderPipeline draft;
const bool ready = graph.Save(bytes, error)
                && draft.Load(bytes, graph.registry, error)
                && draft.Validate(diagnostic);
```

Write `bytes` in binary mode. The `ZRFG` schema uses little-endian scalars and length-prefixed identifiers. Version 2 stores the graph's inputs, step type and instance names, connections, gates, bypasses, settings, requested results, capabilities and subgraph definitions. The loader accepts version 1 flat graphs, assigning empty subgraphs, no parameter bindings or ranges, and `disabled = false`. A later save writes version 2. Loading rejects unknown versions, truncation, trailing data, invalid encodings and unregistered boundary types without replacing the destination. Files are limited to `RenderPipeline::kMaxAssetBytes` (8 MiB), 65,536 aggregate list entries and 4,096 bytes per identifier.

The application supplies the registry when loading. It can reopen an incomplete draft for repair and validate before installation. Files contain stable identifiers only. Factories, live values, runtime histories and editor layout stay outside the asset. Built-in boundary types include `bool`, `uint32_t`, `float`, `NameID`, `RHIResourcePtr<RHITexture>`, `RDGTexture` and `RDGBuffer`. Register custom boundary types on both ends with a stable ID, for example `graph.registry.RegisterHost<SceneView>("SceneView")`. Root inputs are host values. Nested boundaries can also carry textures and buffers.

## Subgraphs

Add a `RenderSubgraph` to `graph.subgraphs` and use its name as the type of one or more `RenderStep` instances. Its `inputs` and `outputs` declare typed boundary pins. An empty source instance inside the group names one of its inputs. Each entry in `results` maps an output pin to an internal source. A subgraph result can be transient. Only the root results require persistent writes.

```cpp
RenderSubgraph copy;
copy.name = "Blit";
copy.inputs = {RenderPort::Texture("source"), RenderPort::Host<Image>("target")};
copy.outputs = {RenderPort::Texture("color")};
copy.steps = {{"Write", "CopyTexture", {{"source", {{}, "source"}}, {"target", {{}, "target"}}}}};
copy.results = {{"color", {"Write", "color"}}};
graph.subgraphs.push_back(std::move(copy));
graph.steps[1].type = "Blit";  // Replaces First in the authoring example.
```

Expose settings through `RenderSubgraph::defaults`. To drive a child parameter from the group, set the child's `RenderParameter::exposed` to the group parameter name. Each instance can override the defaults independently. The compiler validates resolved values at both boundaries, rejects recursive definitions, and limits expansion to 32 nested groups, 4,096 steps and 65,536 slots. A slash separates path components and is reserved in instance names. A pass from the example above has `RDGDebugPass::featureInstance == "First/Write"`. The snapshot also preserves any custom `instanceLabel` and records the view ID. All children build into the same RDG workload.

## Reconfiguring live views

Install edits on the render owner between frames, after embedded graphs have finished recording commands that borrow feature state. Wait for any required GPU retirement before releasing application resources. A pending history callback prevents replacement. Use `Poll()` to resolve completed handoffs. Configuration builds all replacement views before transferring ownership. A validation or factory failure leaves the current views, features and accepted histories intact.

By default a valid replacement constructs fresh feature objects. To reuse compatible state, the host may provide a nonempty `RenderFeatureType::historyKey` on a feature and every native producer that feeds it. Change that key whenever a factory capture, service lifetime or output contract changes. A key is a native promise and is never read from an asset. The renderer additionally checks instance paths, port contracts, resolved settings, gate, bypass and transitive input bindings. It conservatively resets disabled instances and conditional steps inside groups. Resizing, camera cuts and per-frame input changes still require the feature's own invalidation policy.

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

Use `renderer.Build(graph, stableViewId, inputs)` between `graph.Begin()` and `graph.End()` on the same RDG context. The host may add passes before and after the call. It owns preparation, submission, polling, history updates and reset. A renderer used only this way allocates no standalone graph. The [host graph test](../Tests/RendererTests.cpp) shows preparation and a single submission.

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
| `RegisterTexturedScene(registry, shader, sampler)` | `view`, `target`, `albedo` sampled by the fragment shader | `color` selects the shaded target |
| `RegisterSceneGBuffer(registry, shader, sampler)` | `view`, `target` for extent, `albedo` | Transient linear RGBA8 `baseColor` and RGBA16F `normal` with signed world-space XYZ and coverage in W |
| `RegisterSceneLighting(registry, shader, sampler)` | `target`, `baseColor`, `normal` at matching extents | `color` selects the full-screen lighting result |

The [copy test](../Tests/FeatureTests.cpp) compares `AddCopyTexturePass` on an open graph with a configured `TextureInput` → `CopyTexture` pipeline. Both require distinct 2D color images of equal format and extent, one mip, one layer, one sample and matching transfer source/destination usage. For inputs produced outside RDG, use an application adapter to declare the actual import state and ensure producer completion and visibility.

The drawing feature requires both Scene and Features. Include `<ZenRender/Features/DrawScene.h>`. A `SceneView` borrows one packed vertex stream, one 16- or 32-bit unsigned index stream and a span of visible indexed triangle draws. The supplied descriptor-free vertex/fragment shader must reflect the vertex stride and a 64-byte vertex-stage push constant containing the column-major world-to-clip matrix. Each draw uses local indices with a base vertex. The host validates the actual index values when populating the buffer. The feature checks declared ranges against both streams without GPU readback. The pass clears one color attachment and draws in list order without a depth attachment. Material binding, scene traversal and visibility belong to the host.

The [scene example](../Example/SceneRendering.cpp) supplies a packed stream, a 2×2 texture and application-owned shaders. It checks triangle coverage and all checkerboard texels, then compares forward and deferred shading under the same directional light. The sample renders an ordered mesh with no depth attachment. It demonstrates the small Scene and Features targets independently of the full RenderCore pipeline.

## Replacing a shader

Include `<ZenRender/Renderer/ReloadableShader.h>` with Renderer enabled. The host owns file watching, compilation and RHI shader creation. A [build tool](../Tools/Shader/README.md) can supply a dependency manifest. The renderer needs an immutable reflected shader from the same device.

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

Keep the context alive through destruction of the reload object. The [reload tests](../Tests/ShaderReloadTests.cpp) cover replacement while the RHI worker is processing an earlier frame and a late failure during preparation.
