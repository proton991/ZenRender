"""Compile one GLSL variant with glslangValidator and verify reuse by content."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


STAGES = ("vert", "frag", "geom", "comp", "rgen", "rmiss", "rchit", "rahit", "rcall")
TARGETS = tuple(f"spirv1.{n}" for n in range(7)) + tuple(f"vulkan1.{n}" for n in range(5))


def file_digest(path: Path, *, spirv: bool = False) -> str:
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        if spirv:
            header = stream.read(20)
            if len(header) < 20 or header[:4] != b"\x03\x02\x23\x07" or os.fstat(stream.fileno()).st_size % 4:
                raise ValueError(f"Invalid SPIR-V output {path}")
            sha.update(header)
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(block)
    return sha.hexdigest()


def invoke(compiler: Path, options: list[str], *, root: Path | None = None) -> bytes:
    result = subprocess.run([str(compiler), *options], cwd=root, capture_output=True)
    if result.returncode:
        message = (result.stdout + result.stderr).decode(errors="replace").strip()
        raise RuntimeError(message or f"{compiler} failed with exit code {result.returncode}")
    if result.stderr:
        sys.stderr.write(result.stderr.decode(errors="replace"))
    return result.stdout


def compiler_identity(compiler: Path) -> dict:
    return {
        "sha256": file_digest(compiler),
        "version": invoke(compiler, ["--version"]).decode().replace("\r\n", "\n").strip(),
    }


def source_path(path: Path, root: Path) -> str:
    # Use the same logical names for debug information, #line records and keys.
    # Windows paths on a different volume have no relative representation.
    if path.anchor != root.anchor:
        return path.as_posix()
    return Path(os.path.relpath(path, root)).as_posix()


def inputs(compiler: Path, root: Path, source: str, options: list[str], target: str, entry: str) -> dict:
    # glslang disallows -V with -E. Mirror -V's VULKAN=100 definition for
    # discovery, then check discovery against the actual -V depfile on misses.
    # Re-running discovery also sees newly created, higher-priority includes.
    text = invoke(compiler, ["-E", "-DVULKAN=100", *options, source], root=root)
    files = {source}
    for match in re.finditer(rb'^#line\s+\d+\s+"([^"\r\n]+)"', text, re.MULTILINE):
        files.add(source_path((root / match[1].decode()).resolve(strict=True), root))
    return {
        "schema": 1,
        "compiler": compiler_identity(compiler),
        "source": source,
        "target": target,
        "entry_point": entry,
        "options": options,
        "preprocessed_sha256": hashlib.sha256(text).hexdigest(),
        "dependencies": {path: file_digest(root / path) for path in sorted(files)},
    }


def compiled_dependencies(depfile: Path, root: Path) -> set[str]:
    # glslang escapes drive colons, spaces and '#' for Make. Its input paths
    # use forward slashes on Windows because the invocation uses as_posix().
    rule = depfile.read_text(encoding="utf-8").replace("\\\n", " ")
    _, separator, names = rule.partition(": ")
    if not separator:
        raise ValueError("Missing compiler dependency rule")
    paths = set()
    for token in re.findall(r"(?:\\.|[^\s\\])+", names):
        name = re.sub(r"\\(.)", r"\1", token).replace("$$", "$")
        paths.add(source_path((root / name).resolve(strict=True), root))
    return paths


def metadata_bytes(manifest: dict, binary: Path) -> bytes:
    record = {**manifest, "spirv_sha256": file_digest(binary, spirv=True)}
    return (json.dumps(record, indent=2, sort_keys=True) + "\n").encode()


def reusable(output: Path, sidecar: Path, manifest: dict) -> bool:
    try:
        expected = metadata_bytes(manifest, output)
        with sidecar.open("rb") as stream:
            return stream.read(len(expected) + 1) == expected
    except (OSError, ValueError):
        return False


def compile_shader(args: argparse.Namespace) -> tuple[str, bool]:
    executable = shutil.which(args.compiler)
    if not executable:
        raise FileNotFoundError(f"Cannot find GLSL compiler {args.compiler}")
    compiler = Path(executable).resolve(strict=True)
    path = args.source.resolve(strict=True)
    root = args.source_root.resolve(strict=True) if args.source_root else path.parent
    source = source_path(path, root)
    stage = args.stage or path.suffix[1:]
    if stage not in STAGES:
        raise ValueError("Specify --stage for a shader without a recognized stage suffix")
    if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", args.entry_point):
        raise ValueError("Expected a GLSL identifier for --entry-point")
    options = ["-S", stage]
    options.extend("-I" + source_path(directory.resolve(), root) for directory in args.include)
    for definition in args.define:
        if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*(?:=[^\r\n]*)?", definition):
            raise ValueError(f"Expected NAME or NAME=VALUE for -D, got {definition!r}")
        options.append("-D" + definition)
    if args.optimize_size:
        options.append("-Os")
    if args.debug_info:
        options.append("-g")
    target = args.target_env or ("spirv1.4" if stage.startswith("r") else "spirv1.3")
    snapshot = inputs(compiler, root, source, options, target, args.entry_point)
    artifact_id = hashlib.sha256(json.dumps(snapshot, sort_keys=True).encode()).hexdigest()
    manifest = {"artifact_id": artifact_id, "inputs": snapshot}
    output = args.output.absolute()
    sidecar = output.with_name(output.name + ".json")
    protected = {(root / name).resolve() for name in snapshot["dependencies"]}
    protected.add(compiler)
    for destination in (output, sidecar):
        path = destination.resolve()
        if path in protected:
            raise ValueError(f"Refusing to overwrite input {path}")
    if reusable(output, sidecar, manifest):
        return artifact_id, True

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".shader-", dir=output.parent) as directory:
        temp = Path(directory)
        binary = temp / "shader.spv"
        depfile = temp / "shader.d"
        entry = ["--source-entrypoint", "main", "-e", args.entry_point] if args.entry_point != "main" else []
        messages = invoke(compiler, [
            "--quiet", "--target-env", target, "-V", *options, *entry, source,
            "-o", binary.as_posix(), "--depfile", depfile.as_posix(),
        ], root=root)
        if messages:
            sys.stderr.write(messages.decode(errors="replace"))
        if compiled_dependencies(depfile, root) != set(snapshot["dependencies"]):
            raise ValueError("Compiler and preprocessor resolved different dependencies")
        if inputs(compiler, root, source, options, target, args.entry_point) != snapshot:
            raise ValueError("Shader inputs changed during compilation")
        metadata = temp / "manifest.json"
        metadata.write_bytes(metadata_bytes(manifest, binary))
        # Publish the shader last. A crash between replacements leaves the old
        # shader intact and the mismatched sidecar will force a rebuild.
        os.replace(metadata, sidecar)
        os.replace(binary, output)
    return artifact_id, False


def parser() -> argparse.ArgumentParser:
    options = argparse.ArgumentParser(description=__doc__)
    options.add_argument("source", type=Path)
    options.add_argument("-o", "--output", type=Path, required=True)
    options.add_argument("--compiler", default="glslangValidator")
    options.add_argument("--source-root", type=Path, help="Base for stable paths, defaults to the source directory")
    options.add_argument("--stage", choices=STAGES, help="Defaults to the source extension")
    options.add_argument("--target-env", choices=TARGETS, help="Defaults to spirv1.4 for ray stages and spirv1.3 otherwise")
    options.add_argument("--entry-point", default="main", help="Name exported for the GLSL main function")
    options.add_argument("-I", "--include", type=Path, action="append", default=[])
    options.add_argument("-D", "--define", action="append", default=[])
    options.add_argument("--optimize-size", action="store_true")
    options.add_argument("--debug-info", action="store_true")
    return options


def main() -> int:
    args = parser().parse_args()
    try:
        artifact_id, reused = compile_shader(args)
    except (OSError, RuntimeError, ValueError) as error:
        print(error, file=sys.stderr)
        return 1
    print(json.dumps({"artifact_id": artifact_id, "reused": reused, "output": str(args.output)}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
