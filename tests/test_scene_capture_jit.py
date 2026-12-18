"""Exercise external-reference gates without requiring a GPU or Virtools DLLs."""
import contextlib
import io
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import scene_capture_jit


class SceneCaptureReferenceTest(unittest.TestCase):
    def run_capture(self, external=True, off_exit=0, off_comparisons=None, scene="test_scene", lit_draws=0,
                    off_failed_pixels=0, off_max_diff=1, driver="vulkan", requests=1, gpu="", extra=()):
        with tempfile.TemporaryDirectory() as directory:
            # The tool resolves its paths: macOS adds /private, Windows expands 8.3 names.
            root = Path(directory).resolve()
            reference = root / "reference"
            reference.mkdir()
            output = root / "captures"
            args = ["scene_capture_jit.py", "--tool", str(root / "tool"),
                    "--engine-dir", str(root), "--out", str(output), "--drivers", driver]
            if external:
                args += ["--reference-dir", str(reference)]
            args.extend(extra)
            captures = []

            def run(command, **kwargs):
                if "--list-scenes" in command:
                    return subprocess.CompletedProcess(command, 0, scene + " oracle=yes\n")
                captures.append(command)
                enabled = kwargs["env"]["CKRE_SDL_GPU_FF_JIT"] == "1" and driver != "metal"
                stats = ("FFJIT_STATS ready=1 selected=1" if enabled else "FFJIT_STATS ready=0 selected=0") + f" requests={requests}"
                if enabled and kwargs["env"]["CKRE_SDL_GPU_FF_VERTEX_JIT"] == "1":
                    stats += f" lit={lit_draws}"
                frames = command[command.index("--capture-frames") + 1].split(",")
                count = len(frames) + 1 if enabled or off_comparisons is None else off_comparisons
                comparisons = ""
                if "--compare" in command:
                    names = [scene] + [f"{scene}.frame-{frame}" for frame in frames]
                    for index, name in enumerate(names[:count]):
                        failed = off_failed_pixels if not enabled and index == 0 else 0
                        maximum = off_max_diff if not enabled and index == 0 else 1
                        comparisons += (f"[{name}] pass {100 * (1 - failed / 307200):.6f}% "
                                        f"(threshold 2, min 100.00%, max diff {maximum}, "
                                        f"failed pixels {failed}, masked 0) {'FAIL' if failed else 'OK'}\n")
                return subprocess.CompletedProcess(command, 0 if enabled else off_exit,
                                                   f"SDL_gpu ready: gpu={gpu}\n" + stats + "\n" + comparisons)

            with patch("sys.argv", args), patch.object(scene_capture_jit.subprocess, "run", side_effect=run), contextlib.redirect_stdout(io.StringIO()):
                code = scene_capture_jit.main()
            rows = json.loads((output / "results.json").read_text())
            return code, captures, rows, reference, output

    def test_external_reference_checks_all_three_modes(self):
        code, captures, rows, reference, _ = self.run_capture()
        self.assertEqual(code, 0)
        self.assertEqual(len(captures), 3)
        for command, row in zip(captures, rows):
            self.assertEqual(command[command.index("--compare") + 1], str(reference))
            self.assertEqual(command[command.index("--threshold") + 1], "2")
            self.assertEqual(command[command.index("--min-pass") + 1], "1")
            self.assertIn("--require-all", command)
            self.assertEqual(row["reference"], str(reference))
            self.assertEqual(row["comparisons"], 5)

    def test_off_mode_oracle_failure_fails_the_run(self):
        code, _, rows, _, _ = self.run_capture(off_exit=5)
        self.assertEqual(code, 1)
        self.assertIn("capture/compare exit 5", rows[0]["issues"])

    def test_report_retains_single_pixel_failure_evidence(self):
        code, _, rows, _, _ = self.run_capture(off_exit=5, off_failed_pixels=1, off_max_diff=11)
        self.assertEqual(code, 1)
        self.assertEqual(rows[0]["max_channel_diff"], 11)
        self.assertEqual(rows[0]["image_comparisons"][0],
                         dict(image="test_scene", max_channel_diff=11, failed_pixels=1, masked_pixels=0))
        self.assertEqual(len(rows[0]["image_comparisons"]), 5)
        self.assertTrue(all(image["failed_pixels"] == 0 for image in rows[0]["image_comparisons"][1:]))
        self.assertIn("capture/compare exit 5", rows[0]["issues"])

    def test_missing_off_mode_checkpoint_fails_the_run(self):
        code, _, rows, _, _ = self.run_capture(off_comparisons=4)
        self.assertEqual(code, 1)
        self.assertIn("expected final image and all scene checkpoints", rows[0]["issues"])

    def test_dynamic_cube_requires_every_filter_checkpoint(self):
        for scene in ("cube_filter_dynamic", "cube_mip_dynamic"):
            code, captures, rows, _, _ = self.run_capture(scene=scene, lit_draws=1)
            self.assertEqual(code, 0)
            self.assertTrue(all(row["comparisons"] == 7 for row in rows))
            self.assertTrue(all(command[command.index("--capture-frames") + 1] == "1,5,30,60,90,120" for command in captures))
            code, _, rows, _, _ = self.run_capture(scene=scene, lit_draws=1, off_comparisons=6)
            self.assertEqual(code, 1)
            self.assertIn("expected final image and all scene checkpoints", rows[0]["issues"])

    def test_cube_parity_runs_all_late_frames_without_legacy_masks(self):
        checkpoints = "228,355,400,405,413,416,420"
        code, captures, rows, _, _ = self.run_capture(
            external=False, scene="cube_mip_dynamic", lit_draws=1, driver="direct3d12",
            gpu="Microsoft Basic Render Driver", extra=("--size", "1920x1080", "--capture-frames", checkpoints))
        self.assertEqual(code, 0)
        self.assertEqual([row["comparisons"] for row in rows], [0, 8, 8])
        for command in captures:
            self.assertEqual(command[command.index("--size") + 1], "1920x1080")
            self.assertEqual(command[command.index("--frames") + 1], "420")
            self.assertEqual(command[command.index("--capture-frames") + 1], checkpoints)
            self.assertNotIn("--mask-dir", command)

    def test_exact_pairs_are_limited_to_internal_software_cube_checkpoints(self):
        for driver, gpu, expected in (
            ("vulkan", "llvmpipe (LLVM 22.1.2, 128 bits)", [None, None, "llvmpipe-on.txt"]),
            ("direct3d12", "Microsoft Basic Render Driver", [None, "warp-fragment.txt", "warp-on.txt"]),
            ("direct3d12", "hardware", [None, None, None]),
        ):
            for external in (False, True):
                for size, suffix in (("640x480", "-640"), ("1920x1080", "")):
                    code, captures, _, _, _ = self.run_capture(
                        external=external, scene="cube_mip_dynamic", lit_draws=1, driver=driver, gpu=gpu,
                        extra=("--size", size))
                    self.assertEqual(code, 0)
                    files = [Path(cmd[cmd.index("--pixel-pairs") + 1]) if "--pixel-pairs" in cmd else None
                             for cmd in captures]
                    names = [n.replace(".txt", suffix + ".txt") if n and not external else None for n in expected]
                    self.assertEqual([p.name if p else None for p in files], names)
                    self.assertTrue(all(p.is_file() for p in files if p))

    def test_default_keeps_same_engine_parity(self):
        code, captures, rows, _, output = self.run_capture(external=False)
        self.assertEqual(code, 0)
        self.assertNotIn("--compare", captures[0])
        self.assertIsNone(rows[0]["reference"])
        for command in captures[1:]:
            self.assertEqual(command[command.index("--compare") + 1], str(output / "vulkan" / "off"))

    def test_software_cube_masks_apply_only_to_affected_internal_jit_modes(self):
        for driver, gpu, expected in (
            ("vulkan", "llvmpipe (LLVM 22.1.2, 128 bits)", [None, None, "llvmpipe-vertex-jit"]),
            ("direct3d12", "Microsoft Basic Render Driver", [None, "warp-vertex-jit", "warp-vertex-jit"]),
            ("direct3d12", "a hardware renderer", [None, None, None]),
        ):
            for external in (False, True):
                code, captures, _, _, _ = self.run_capture(
                    external=external, scene="cube_mip_dynamic", lit_draws=1, driver=driver, gpu=gpu)
                self.assertEqual(code, 0)
                masks = [Path(command[command.index("--mask-dir") + 1]).name if "--mask-dir" in command else None
                         for command in captures]
                self.assertEqual(masks, [None, None, None] if external else expected)

    def test_metal_checks_every_interpreter_checkpoint_without_compilation(self):
        code, captures, rows, _, _ = self.run_capture(driver="metal", scene="clipping_3d")
        self.assertEqual(code, 0)
        self.assertEqual(len(captures), 3)
        self.assertTrue(all(row["comparisons"] == 5 for row in rows))
        self.assertTrue(all(row["stats"]["selected"] == 0 for row in rows))

    def test_no_draw_requests_cannot_pass(self):
        code, _, rows, _, _ = self.run_capture(requests=0)
        self.assertEqual(code, 1)
        self.assertTrue(all("missing JIT execution evidence" in row["issues"] for row in rows))

    def test_reference_cannot_be_overwritten_by_capture(self):
        for reference in ("out", "out/vulkan/off", "."):
            args = ["scene_capture_jit.py", "--tool", "unused", "--engine-dir", ".",
                    "--out", "out", "--reference-dir", reference]
            with patch("sys.argv", args), patch.object(scene_capture_jit.subprocess, "run") as run, contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    scene_capture_jit.main()
                self.assertEqual(error.exception.code, 2)
                run.assert_not_called()

    def test_lit_scene_parity_requires_generated_lighting(self):
        for scene in ("lighting_spotlight", "material_channels", "fog_linear", "fog_exp",
                      "fog_exp2", "texgen_envmap", "rtt_2d", "rtt_cube", "cube_face_filter",
                      "cube_filter_dynamic", "cube_mip_dynamic"):
            for draws in (0, 1):
                with self.subTest(scene=scene, lit_draws=draws):
                    code, _, rows, _, _ = self.run_capture(scene=scene, lit_draws=draws)
                    self.assertEqual(code, int(draws == 0))
                    self.assertEqual(rows[0]["issues"], [])
                    self.assertEqual(rows[1]["issues"], [])
                    self.assertEqual(rows[2]["issues"], [] if draws else ["no generated lit vertex draw"])


if __name__ == "__main__":
    unittest.main()
