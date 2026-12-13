# Recording and submitting a graph

## Device and graph lifetime

Create one `zen::rc::RDGContext` per initialized `zen::RHICommandListExecutor`. Check `IsValid()` before use. The context borrows the executor and claims its single destruction listener. A competing registration fails. Use one render-owner thread to build, submit and poll. The RHI worker receives retained commands. Destruction callbacks enqueue stable resource IDs for cleanup on the owner.

Create a graph with `RenderGraph graph(context, "name")`. Use the same context for staging, offscreen and presented work sharing resource state. Before shutdown, stop threads releasing device resources, release graphs and extracted owners, then destroy the context before the executor. Keep frame slots, callback targets and presentation surfaces alive until their last handoff has been processed. Shutdown drains outstanding submission callbacks. Device teardown remains responsible for uncertain native work.

## One build

1. Call `Begin()`. It expires handles from previous builds. Import long-lived resources with `graph.GetResourceManager()` and create graph-local resources there. A handle includes graph and build identity. Use direct handles for declaration-order dependencies, or assign explicit versions with `CreateVersion` when a later declaration supplies a producer. Mixing versioning styles for one allocation is invalid.
2. Supply an RHI shader with `SetShader` and bind its reflected parameters. The graph retains that shader and imported resources. A host that supplies `RDGContextOptions::resolveShader` can use named programs. Replacing a named shader requires rebuilding the declaration. Descriptors must remain valid until their AddPass call. Callbacks and their borrowed CPU data must remain valid through every recording, including replay.
3. Declare the actual uses of each pass, including indirect arguments and attachments. A shader write can leave bytes untouched. Claim full coverage only if every declared element is initialized even when dispatch dimensions or indirect counts change. Counted streams require the matching emitted-element contract at both ends. A declaration of initial state describes data already ordered by the host. For independent external writes, arrange completion, visibility and ownership before submission. Host-written imports require coherent memory or a flush and no overlapping GPU use.
4. Add command callbacks through the restricted encoder. Only enable `allowCulling` if every effect is represented by a declared write. Writes to imports, requested extractions, explicit side effects and required final states keep work live. Marking a temporary writer cullable lets the compiler remove its allocation and PSO when the sole consumer disappears.
5. Check `End()`. Inspect `graph.GetResult()` on failure. `context.Prepare(graph)` can warm a closed build without publishing outputs. An optional `RDGSubmitOptions::beforeRecord` hook can flush uploads after preparation. State changes refresh the plan. A previously accepted upload survives a later failure.
6. Call `context.Submit(graph, viewport, options)` or `context.Submit(graph)`. Each execution consumes a fresh plan. Replay a successfully closed build while its inputs and callback captures remain valid. `Reset()` releases declarations while pending tickets still protect submitted resources.

See [the complete compute example](../Example/ComputeReadback.cpp) for shader creation, a live producer, the observable copy and byte verification.

## Submission and recovery

| Status | Meaning and caller action |
| --- | --- |
| `eInvalid` | Check the graph diagnostic. Fix declaration, preparation or recording errors, then call `Begin()` and redeclare. |
| `eDeclined` | No new work accepted. A pending viewport recreation can decline before preparation, leaving an otherwise valid graph closed. Rebuild after a resize or backbuffer replacement. A synchronous RHI rejection records `eSubmissionRejected` in the graph. Call `Begin()` and redeclare before retrying it. |
| `eQueued` | The RHI worker has ownership. Retain the result and poll the context. Earlier queued state is provisional. |
| `eAccepted` | Native submission was successful. The GPU can still be using the resources. |
| `eBlocked` | Stop dependent work and tear down the affected device. Preserve its error and any accepted queue serials. Never replay an accepted prefix. |

`IsSubmitted()` covers queued and accepted work. `Wait()` returns a reference owned by the result or its ticket. Check `batch.submission`, `batch.cause`, `batch.requiredSerials` and presentation information. The wait resolves CPU submission processing. Call `context.Poll()` on the owner to publish successful extractions and retire provisional history in order. A late rejection withholds outputs and blocks dependent work. Use `context.WaitForCompletion(result)` before reading back GPU data. It waits only for the required serials and polls the context. For asynchronous reuse, merge every `result.Retirement()` into the corresponding host requirement. Never replace older unresolved tickets with a later ticket.

The host controls `BeginFrame`. A queued presentation closes the native frame on the worker. The host closes an inline presentation or an offscreen frame with `EndFrame`. `SetFrameNumber` supplies the frame identity for captures and pipeline retry backoff. Hosts with frame slots can pass stable `RDGFrameRetirement` storage with that call. Before reusing a slot, confirm its submission, resolve all tickets and check GPU completion for every queue. Release its pending references only then, or after draining the device at teardown. Without host slots, the executor handles deferred releases.

## Pipeline warmup

The `ZenRender::RDG` target includes the [pipeline cache](../Source/Pipeline/). Its public types live in [PipelineWarmup.h](../Include/ZenRender/Pipeline/PipelineWarmup.h) and [PipelineCacheMetrics.h](../Include/ZenRender/Pipeline/PipelineCacheMetrics.h).

The context shares one bounded graphics, compute and ray tracing cache between explicit warmup and live graph preparation. Returned PSO pointers are borrowed. Retain a reference to keep a PSO beyond a later cache mutation. Use `GetPipelineCacheMetrics()` for hit, miss, eviction and preparation timing counters.

Enable `SetPipelineWarmupCollection(true, configuration)` with an application-defined fingerprint of compatible settings. Export into a byte vector and save only on `eSuccess`. The database is bounded to 4 MiB. Write a temporary file in the same directory and atomically replace the old file after a successful write. On a later launch, size-check input before reading it and pass the bytes, the current device's candidate shaders and the same fingerprint to `ImportPipelineWarmup`. Match by shader content across devices. Missing shaders and unsupported descriptions can be skipped. Continue cold on invalid, stale or unavailable optional data. A required pipeline failure still fails graph preparation. Keep the backend's opaque native pipeline snapshot in a separate file and supply its seed before device creation.

Version 2 of the warmup database stores the render rectangle whenever either the viewport or scissor is static. Supply a positive extent for these variants. With both states dynamic, a resize can reuse the same pipeline. Version 1 databases return `eUnsupportedVersion` because they lack the baked rectangle. Rebuild them through normal collection.

### Optional asynchronous preparation

The default build uses synchronous creation. Configure ZenRender with `-DZENRENDER_ENABLE_ASYNC_PIPELINES=ON` and a ZenRHI build that provides `RHIPipelineTicket` to enable `RDGContext::TryPreparePipeline`. The API accepts a compute, graphics or ray-tracing creation description. Graphics requests can include the same specialization map used by the live pass.

Call on the render owner before the variant is needed. Threaded execution uses the existing ordered RHI worker. Driver compilation can still delay later submissions on that worker. Inline execution finishes creation during the call. Neither path needs a GPU wait to prepare a pipeline.

| Result | Host action |
| --- | --- |
| `ePending` | Poll later with the same shader and description. Repeated requests share one job. |
| `eReady` | The pipeline is resident. The live graph can reuse it while it remains cached. |
| `eBusy` | The worker queue or the context's 32 pending slots are full. Poll admitted requests and retry later. |
| `eFailed` | Inspect `error`. Keep the active shader on a failed reload. A failed optional request allows a fresh live attempt. |

Poll every admitted variant or explicitly invalidate it. A live pass that reaches a pending variant waits only for that CPU job. Use `InvalidateShaderPipelines(shader)` to discard a superseded candidate or retire the old shader after recording has moved to its replacement. It cancels work keyed by that shader's stable ID and defers release of resident pipelines. `InvalidatePipelines()` clears all variants. Commands already recorded keep their own references through submission and GPU completion.

The [compute readback example](../Example/ComputeReadback.cpp) exercises cancellation, preparation and live reuse in both execution modes when the option is enabled.

## Inspection and migration

Set `RDGSubmitOptions::capture` to a live `RDGDebugSnapshot` for one call. A successful recording publishes a pointer-free snapshot. Its queued flag describes handoff at capture time. Follow each pass's `retainedBy` to an observable root. Inspect version and content records with dependency reasons to distinguish data flow from storage ordering or layout transitions. Group nodes by generation and node ID, with optional instance labels for repeated work.

Opt into detailed timing through `GetMetrics()`. Enable transfer details and check omitted counts before comparing samples. Synthetic state transitions and extractions appear among transfer nodes. Recorded draw, dispatch and ray commands are CPU declarations. Effective indirect work stays unknown without GPU data. Keep preparation, recording, submission, GPU timings and resource budgets separate.

Engine users replace the old RenderCore graph includes with `<ZenRender/RDG/RDGContext.h>` and construct graphs with `device.GetRDGContext()`. Continue to use the host frame and upload APIs for engine workloads. For a new standalone client use direct RHI shaders and typed resources. Headers in `Detail/` are private. Tests that seed prior queue accesses can use [RDG/TestSupport/SubmissionHistory.h](../Include/ZenRender/RDG/TestSupport/SubmissionHistory.h) with the `TestSupport` component.
