# GLSL artifact compiler

This optional build tool uses Python 3.10 or newer and the Vulkan SDK's `glslangValidator`.
It runs independently of RDG. From the ZenRender checkout, build the readback example's shader with

```sh
python tools/Shader/compile_shader.py examples/WritePattern.comp -o build/WritePattern.comp.spv --target-env vulkan1.2
```

Use one output path per variant and serialize writers to the same path. Each path stores one SPIR-V binary
and a `.spv.json` sidecar. A successful run prints JSON with `artifact_id`, `output` and `reused`.
On compilation failure the command exits nonzero and keeps the previous shader.

The source suffix determines the stage unless overridden with `--stage`. Ray stages default to SPIR-V 1.4
and the remaining stages default to SPIR-V 1.3. Use `--target-env` to override this choice. Ordered
`-I` paths and `-DNAME=VALUE` definitions, `--optimize-size` and `--debug-info` pass through to glslang.
`--entry-point` renames the exported GLSL `main` function. Keep `main` for the current ZenRHI backend.
`--compiler` selects a specific glslangValidator executable.

## Reuse and reloading

The artifact ID hashes the compiler binary and version, source and include paths, ordered options,
target, stage, entry point, preprocessed source and contents of the active dependencies.
Pass `--source-root` to select the checkout root for debug information and sidecar paths. The default
is the shader's own directory. A moved checkout with the same relative paths can reuse its outputs.
Include directories on a different Windows drive use absolute paths. Every lookup runs the preprocessor to catch
include search order changes. On a miss the tool also checks glslang's compile-time dependency file and
checks the inputs again before replacing the output.

A file watcher can resolve `inputs.dependencies` against the same root to identify affected variants. Also monitor
directory changes that could introduce higher-priority includes. After a successful run, check the new
`artifact_id` and verify the binary against `spirv_sha256` before loading it. Each file is replaced
atomically, with the binary last. A mismatch forces a rebuild on the next invocation.

The host owns shader creation, reflection through ZenRHI and the decision to switch to a replacement shader.
Keep the old shader available through its last recorded use. The artifact ID identifies build inputs.
RDG warmup uses compiled module content and shader specialization, and its live cache uses RHI object identity.

## Tests

Run the independent CTest suite from the ZenRender checkout.

```sh
cmake -S tools/Shader -B build/shader-tests
ctest --test-dir build/shader-tests -L unit --output-on-failure
```
