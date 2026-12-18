"""Scene-level JIT parity using CK2 objects and the dynamic render engine.

Only the standard library is required. The capture tool writes/compares PNGs.
Assets, captures and machine-specific reports belong in the build directory.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tool", required=True, type=Path)
    parser.add_argument("--engine-dir", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--reference-dir", type=Path,
                        help="compare every mode, including off, against these external scene PNGs")
    parser.add_argument("--drivers", default="direct3d12,vulkan")
    parser.add_argument("--scenes", default="all")
    parser.add_argument("--size", default="640x480")
    parser.add_argument("--capture-frames", help="comma-separated frame numbers, ending at the final frame")
    args = parser.parse_args()
    if args.capture_frames is not None:
        if not re.fullmatch(r"[1-9]\d*(,[1-9]\d*)*", args.capture_frames):
            parser.error("expected positive frame numbers")
        frames = [int(frame) for frame in args.capture_frames.split(",")]
        if frames != sorted(set(frames)):
            parser.error("frame numbers must be strictly increasing")
    tool, engine, output = args.tool.resolve(), args.engine_dir.resolve(), args.out.resolve()
    reference = args.reference_dir.resolve() if args.reference_dir else None
    if reference and (reference == output or output in reference.parents or reference in output.parents):
        parser.error("external reference and output directories must not overlap")
    if reference and not reference.is_dir():
        parser.error("external reference directory does not exist")
    listing = subprocess.run([str(tool), "--list-scenes"], check=True, capture_output=True, text=True).stdout
    scenes = re.findall(r"^(\w+)\s+oracle=", listing, re.MULTILINE)
    if args.scenes != "all":
        wanted = args.scenes.split(",")
        if any(scene not in scenes for scene in wanted):
            parser.error("unknown scene")
        scenes = wanted
    if not scenes:
        parser.error("capture tool listed no scenes")
    output.mkdir(parents=True, exist_ok=True)
    results = []
    for driver in args.drivers.split(","):
        # Metal uses the precompiled interpreter. Exercise every requested mode
        # and compare all checkpoints, verifying that Metal compiles no JIT shaders.
        compiled = driver != "metal"
        cube_edge_masks = {}
        cube_pairs = {}
        for mode in ("off", "fragment", "on"):
            folder = output / driver / mode
            folder.mkdir(parents=True, exist_ok=True)
            for scene in scenes:
                checkpoints = "1,5,30,60,90,120" if scene in ("cube_filter_dynamic", "cube_mip_dynamic") else "1,5,30,120"
                checkpoints = args.capture_frames or checkpoints
                last_frame = checkpoints.rsplit(",", 1)[-1]
                env = os.environ.copy()
                env.update(CKRE_SDL_GPU_DRIVER=driver, CKRE_SDL_GPU_FF_JIT_CACHE="0",
                           CKRE_SDL_GPU_FF_JIT="0" if mode == "off" else "1",
                           CKRE_SDL_GPU_FF_VERTEX_JIT="0" if mode == "fragment" else "1",
                           CKRE_SDL_GPU_FF_JIT_STATS="1")
                command = [str(tool), "--render-engine-dir", str(engine), "--rasterizer", "sdlgpu",
                           "--scene", scene, "--frames", last_frame, "--frame-delay-ms", "16",
                           "--capture-frames", checkpoints,
                           "--size", args.size, "--hidden", "--out", str(folder)]
                compare_dir = reference
                if compare_dir is None and mode != "off":
                    compare_dir = output / driver / "off"
                if compare_dir is not None:
                    command += ["--compare", str(compare_dir), "--threshold", "2",
                                "--min-pass", "1", "--require-all"]
                    if reference is None and scene == "cube_mip_dynamic" and mode in cube_edge_masks:
                        mask_dir = Path(__file__).parent / "reference" / "masks" / cube_edge_masks[mode]
                        command += ["--mask-dir", str(mask_dir)]
                    if reference is None and scene == "cube_mip_dynamic" and mode in cube_pairs:
                        pairs = Path(__file__).parent / "reference" / "pairs" / cube_pairs[mode]
                        command += ["--pixel-pairs", str(pairs)]
                try:
                    run = subprocess.run(command, env=env, stdout=subprocess.PIPE,
                                         stderr=subprocess.STDOUT, text=True, errors="replace",
                                         timeout=240 if int(last_frame) >= 420 else 90)
                    text, code = run.stdout, run.returncode
                except subprocess.TimeoutExpired as error:
                    text, code = str(error), -1
                if (mode == "off" and scene == "cube_mip_dynamic" and args.size == "1920x1080"
                        and checkpoints in ("1,5,30,60,90,120", "228,355,400,405,413,416,420")):
                    if driver == "vulkan" and "gpu=llvmpipe (" in text:
                        cube_pairs["on"] = "llvmpipe-on.txt"
                    elif driver == "direct3d12" and "gpu=Microsoft Basic Render Driver" in text:
                        cube_pairs.update(fragment="warp-fragment.txt", on="warp-on.txt")
                if (mode == "off" and scene == "cube_mip_dynamic" and args.size == "640x480"
                        and checkpoints in ("1,5,30,60,90,120", "149,202,383,420")
                        and driver == "vulkan" and "gpu=llvmpipe (" in text):
                    cube_pairs["on"] = "llvmpipe-on-640.txt"
                # Reviewed software masks only describe the original capture.
                if (mode == "off" and scene == "cube_mip_dynamic" and args.size == "640x480"
                        and checkpoints == "1,5,30,60,90,120"):
                    if driver == "vulkan" and "gpu=llvmpipe (" in text:
                        cube_edge_masks["on"] = "llvmpipe-vertex-jit"
                    elif driver == "direct3d12" and "gpu=Microsoft Basic Render Driver" in text:
                        cube_edge_masks.update(fragment="warp-vertex-jit", on="warp-vertex-jit")
                (folder / (scene + ".log")).write_text(text, encoding="utf-8")
                rows = re.findall(r"FFJIT_STATS ([^\r\n]+)", text)
                stats = dict((name, int(value)) for name, value in re.findall(r"(\w+)=(\d+)", rows[-1])) if rows else {}
                issues = []
                if code: issues.append(f"capture/compare exit {code}")
                if not stats or not stats.get("requests", 0): issues.append("missing JIT execution evidence")
                if any(stats.get(name, 0) for name in ("compile_failed", "vertex_failed", "pipeline_failed")):
                    issues.append("shader or pipeline creation failed")
                if mode == "off" or not compiled:
                    if stats.get("selected", 0) or stats.get("compile_queued", 0): issues.append("reference used JIT")
                elif not stats.get("ready", 0):
                    issues.append("no ready JIT pipeline was drawn")
                if mode != "on" and (stats.get("positiont", 0) or stats.get("unlit", 0) or stats.get("lit", 0) or stats.get("tween", 0) or stats.get("blend", 0) or stats.get("clip", 0) or stats.get("pad", 0)):
                    issues.append("disabled vertex JIT was drawn")
                if compiled and mode == "on" and scene in ("composite_2d", "composite_3d"):
                    required = "positiont" if scene == "composite_2d" else "unlit"
                    if not stats.get(required, 0): issues.append(f"no generated {required} vertex draw")
                if compiled and mode == "on" and scene in ("composite_3d", "opaque_lit", "lighting_dynamic",
                                             "lighting_attenuation", "lighting_spotlight", "tween_3d",
                                             "skinning_3d", "material_channels", "fog_linear", "fog_exp",
                                             "fog_exp2", "texgen_envmap", "rtt_2d", "rtt_cube",
                                             "cube_face_filter", "cube_filter_dynamic", "cube_mip_dynamic") and not stats.get("lit", 0):
                    issues.append("no generated lit vertex draw")
                if compiled and mode == "on" and scene == "tween_3d":
                    if not stats.get("tween", 0) or not stats.get("unlit", 0):
                        issues.append("no generated tween/unlit vertex draw")
                if compiled and mode == "on" and scene == "skinning_3d":
                    if not stats.get("blend", 0) or not stats.get("unlit", 0):
                        issues.append("no generated matrix-blend/unlit vertex draw")
                if compiled and mode == "on" and scene == "clipping_3d":
                    for field in ("clip", "positiont", "unlit", "lit", "tween", "blend"):
                        if not stats.get(field, 0): issues.append(f"no generated {field} draw in clipping scene")
                maxima = [int(x) for x in re.findall(r"max diff (\d+)", text)]
                image_comparisons = [dict(image=name, max_channel_diff=int(maximum),
                                          failed_pixels=int(failed), masked_pixels=int(masked))
                    for name, maximum, failed, masked in re.findall(
                        r"^\[([^\]\r\n]+)\] pass [^\r\n]*max diff (\d+), failed pixels (\d+), masked (\d+)\)",
                        text, re.MULTILINE)]
                record = dict(driver=driver, mode=mode, scene=scene, exit=code, stats=stats,
                              reference=str(compare_dir) if compare_dir else None,
                              comparisons=len(maxima), max_channel_diff=max(maxima, default=None),
                              image_comparisons=image_comparisons, issues=issues)
                if compare_dir is not None and len(maxima) != 1 + len(checkpoints.split(",")):
                    issues.append("expected final image and all scene checkpoints")
                results.append(record)
                (output / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
                print(f"{driver}/{mode}/{scene}: {'FAIL ' + '; '.join(issues) if issues else 'PASS'}", flush=True)
    return int(any(result["issues"] for result in results))


if __name__ == "__main__":
    raise SystemExit(main())
