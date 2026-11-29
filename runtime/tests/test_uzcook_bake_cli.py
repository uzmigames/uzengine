"""Shipping CLI boundaries and GPU scene-writeback preservation regression."""

import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


EXE = pathlib.Path(sys.argv.pop(1)).resolve()
FIXTURE = pathlib.Path(sys.argv.pop(1)).resolve()


class LightmapCookArguments(unittest.TestCase):
    def run_cook(self, *args):
        return subprocess.run(
            [str(EXE), *args], cwd=EXE.parent, capture_output=True,
            text=True, timeout=10,
        )

    def test_scene_required(self):
        result = self.run_cook("--bake-lightmaps")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("requires a .uzscene", result.stderr)

    def test_numeric_boundaries(self):
        for flag, values in [
            ("--atlas-size", ["0", "63", "4097", "-1", "512x", ""]),
            ("--samples", ["0", "65537", "-1", "256x", ""]),
        ]:
            for value in values:
                with self.subTest(flag=flag, value=value):
                    result = self.run_cook("--bake-lightmaps", "test.uzscene", flag, value)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("requires an integer", result.stderr)

    def test_modes_cannot_mix(self):
        result = self.run_cook("--bake-lightmaps", "test.uzscene", "--generate-lightmap-uvs")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Cook missing UV1 first", result.stderr)

    def test_missing_scene_fails_before_gpu_init(self):
        result = self.run_cook("--bake-lightmaps", "missing.uzscene")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Bake scene does not exist", result.stderr)

    def test_scene_must_be_inside_content_root(self):
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            scene = root / "test.uzscene"
            scene.write_text('{"entities":[]}')
            content = root / "content"
            content.mkdir()
            result = self.run_cook("--bake-lightmaps", str(scene), "--content-root", str(content))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("must be inside --content-root", result.stderr)

    def test_bake_preserves_original_bytes_and_replaces_existing_fields(self):
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            (root / "scenes").mkdir()
            shutil.copytree(FIXTURE.parent.parent / "meshes", root / "meshes")
            original = FIXTURE.read_bytes().replace(b"\n", b"\r\n")
            # Exercise nested arrays/objects, escaped quotes/braces, and numeric
            # spellings which a whole-document JSON dump would normalize.
            original = original.replace(
                b'"entities":',
                b'"preserve_me":{"text":"brace } and quote \\"","numbers":[1e-03,-0.0]},\r\n "entities":',
                1,
            )
            scene = root / "scenes" / "regression.uzscene"
            scene.write_bytes(original)
            args = [
                str(EXE), "--bake-lightmaps", str(scene),
                "--atlas-size", "512", "--samples", "1",
            ]
            for iteration in range(2):
                result = subprocess.run(
                    args, cwd=EXE.parent, capture_output=True, text=True, timeout=180,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                merged = scene.read_bytes()
                data = json.loads(merged)
                self.assertEqual(data["lightmapPath"], "scenes/regression_lightmap.uztexture")
                meshes = [e["components"]["mesh"] for e in data["entities"] if "mesh" in e["components"]]
                self.assertEqual(len(meshes), 6)
                self.assertTrue(all(m["lightmapped"] for m in meshes))
                self.assertTrue(all(len(m["lightmapScaleBias"]) == 4 for m in meshes))
                if iteration == 0:
                    stripped = re.sub(rb',"lightmapPath":"[^"]+"', b"", merged)
                    stripped = re.sub(rb',"lightmapScaleBias":\[[^\]]+\],"lightmapped":true', b"", stripped)
                    self.assertEqual(stripped, original)
                    first_merge = merged
                else:
                    self.assertEqual(merged, first_merge)


if __name__ == "__main__":
    unittest.main()
