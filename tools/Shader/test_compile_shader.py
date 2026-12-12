"""Exercise real glslang compilation and output preservation."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest import mock

import compile_shader


class ShaderArtifacts(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(dir=Path.cwd(), prefix="shader tests ")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.include = self.root / "shared files"
        self.include.mkdir()
        self.source = self.root / "kernel.comp"
        self.source.write_text(
            '#version 460\n'
            '#extension GL_GOOGLE_include_directive : require\n'
            '#ifdef VULKAN\n'
            '#include "common.glsl"\n'
            '#endif\n'
            'layout(local_size_x = 1) in;\n'
            'layout(set=0,binding=0) buffer Output {uint outValue;};\n'
            'void main() { outValue = VALUE; }\n',
            encoding="utf-8",
        )
        self.nested = self.include / "inner constants.glsl"
        self.nested.write_text("#define VALUE 2u\n", encoding="utf-8")
        (self.include / "common.glsl").write_text('#include "inner constants.glsl"\n', encoding="utf-8")
        self.output = self.root / "artifacts" / "kernel.spv"
        self.sidecar = self.output.with_suffix(".spv.json")

    def build(self, *options):
        args = compile_shader.parser().parse_args([
            self.source.as_posix(), "-o", self.output.as_posix(), "-I", self.include.as_posix(),
            "--compiler", os.environ.get("GLSL_VALIDATOR", "glslangValidator"), *options,
        ])
        return compile_shader.compile_shader(args)

    def test_nested_dependency_and_include_search_order(self):
        first, reused = self.build()
        self.assertFalse(reused)
        binary = self.output.read_bytes()
        self.assertEqual(self.build(), (first, True))
        timestamp = self.nested.stat().st_mtime_ns
        self.nested.write_text("#define VALUE 3u\n", encoding="utf-8")
        os.utime(self.nested, ns=(timestamp, timestamp))
        second, reused = self.build()
        self.assertFalse(reused)
        self.assertNotEqual(first, second)
        self.assertNotEqual(binary, self.output.read_bytes())

        # This new source-local include takes precedence over the -I directory.
        shadow = self.root / "common.glsl"
        shadow.write_text("#define VALUE 4u\n", encoding="utf-8")
        third, reused = self.build()
        self.assertFalse(reused)
        self.assertNotEqual(second, third)
        manifest = json.loads(self.sidecar.read_text(encoding="utf-8"))
        self.assertEqual(set(manifest["inputs"]["dependencies"]), {self.source.name, shadow.name})
        self.nested.unlink()
        self.assertEqual(self.build(), (third, True))

    def test_relocated_tree_preserves_identity_and_debug_binary(self):
        first, _ = self.build("--debug-info", "--source-root", str(self.root))
        binary = self.output.read_bytes()
        original = self.root
        self.root = original / "relocated"
        self.include = shutil.copytree(self.include, self.root / "shared files")
        self.source = Path(shutil.copyfile(self.source, self.root / "kernel.comp"))
        self.output = self.root / "artifacts" / "kernel.spv"
        self.assertEqual(self.build("--debug-info", "--source-root", str(self.root)), (first, False))
        self.assertEqual(self.output.read_bytes(), binary)

    def test_variant_options_and_compiler_identity(self):
        # An empty body can be compiled for both graphics stages.
        self.source.write_text("#version 460\nvoid main() {}\n", encoding="utf-8")
        keys = set()
        variants = ([], ["--stage", "vert"], ["--stage", "frag"], ["--target-env", "spirv1.4"],
                    ["-DVARIANT=1"], ["--optimize-size"], ["--debug-info"], ["--entry-point", "renamed"])
        for options in variants:
            with self.subTest(options=options):
                identity, reused = self.build(*options)
                self.assertFalse(reused)
                self.assertNotIn(identity, keys)
                keys.add(identity)
        self.assertIn(b"renamed\0", self.output.read_bytes())
        manifest = json.loads(self.sidecar.read_text(encoding="utf-8"))
        compiler = manifest["inputs"]["compiler"]
        executable = Path(shutil.which(os.environ.get("GLSL_VALIDATOR", "glslangValidator")))
        self.assertEqual(compiler["sha256"], hashlib.sha256(executable.read_bytes()).hexdigest())
        # Simulate a compiler upgrade in place without modifying the installed SDK.
        with mock.patch.object(compile_shader, "compiler_identity", return_value={**compiler, "sha256": "0" * 64}):
            upgraded, reused = self.build("--entry-point", "renamed")
        self.assertFalse(reused)
        self.assertNotIn(upgraded, keys)

    def test_rebuilds_corrupt_outputs_and_preserves_last_good_shader_on_error(self):
        first, _ = self.build()
        good = self.output.read_bytes()
        self.output.write_bytes(good[:-4] + b"\0\0\0\0")
        self.assertEqual(self.build(), (first, False))
        self.assertEqual(self.output.read_bytes(), good)
        self.sidecar.write_bytes(b"{")
        self.assertEqual(self.build(), (first, False))
        metadata = self.sidecar.read_bytes()
        self.nested.write_text("#define VALUE unknownIdentifier\n", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "unknownIdentifier"):
            self.build()
        self.assertEqual(self.output.read_bytes(), good)
        self.assertEqual(self.sidecar.read_bytes(), metadata)


if __name__ == "__main__":
    unittest.main()
