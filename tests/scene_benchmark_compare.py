"""Compare two builds of the same rasterizer using unpaced scene capture."""
import argparse
import json
import os
from pathlib import Path
import re
from statistics import median
import subprocess

from scene_benchmark_jit import distribution, identities, validate_frames


def capture(tool, scene, folder, reference, settings, args):
    folder.mkdir(parents=True)
    profile = folder / "profile.json"
    env = dict(os.environ, NEMO_USER_CONFIG_HOME=str(folder / "settings"))
    env.pop("CKRE_SETTINGS_FILE", None)
    command = [str(tool), "--render-engine-dir", str(tool.parent), "--rasterizer", args.rasterizer,
               "--scene", scene, "--size", args.size, "--frames", str(args.warmup + args.measured),
               "--profile-warmup", str(args.warmup), "--profile-json", str(profile), "--out", str(folder)]
    if settings.is_file():
        env["CKRE_SETTINGS_FILE"] = str(settings)
        command += ["--settings-ini", str(settings)]
    if folder != reference:
        command += ["--compare", str(reference), "--threshold", "2", "--min-pass", "1", "--require-all"]
    with (folder / "capture.log").open("w", encoding="utf-8") as log:
        subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=180)
    report = json.loads(profile.read_text(encoding="utf-8"))
    frames = validate_frames(report, args.warmup, args.measured)[args.warmup:]
    if (report["driverName"] != args.rasterizer or report["scene"] != scene or
            Path(report["renderEngineDll"]).resolve().parent != tool.parent or
            f'{report["requestedWidth"]}x{report["requestedHeight"]}' != args.size):
        raise ValueError(f"wrong backend, scene, engine or size in {profile}")
    if not report["allMeasuredFramesFocused"]:
        return None
    work = [(f["rasterizerStats"]["drawCalls"], f["rasterizerStats"]["primitives"]) for f in frames]
    if not any(draws for draws, _ in work):
        raise ValueError(f"no measured draws in {profile}")
    result = distribution([f["renderMilliseconds"] for f in frames])
    result["passesPerFrame"] = sum(f["rasterizerStats"]["passes"] for f in frames) / args.measured
    driver = report["driverName"]
    if driver == "sdlgpu":
        log = (folder / "capture.log").read_text(encoding="utf-8", errors="replace")
        drivers = set(re.findall(r"SDL_gpu ready: driver=(\S+)", log))
        requested = env.get("CKRE_SDL_GPU_DRIVER", "").lower()
        if len(drivers) != 1 or (requested not in ("", "auto") and requested not in drivers):
            raise ValueError(f"unexpected SDL GPU driver {drivers} in {folder}")
        driver = drivers.pop()
    target = (driver, report["drawableWidth"], report["drawableHeight"])
    return (target, work), result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True, help="original ckre_scene_capture executable")
    parser.add_argument("--candidate", type=Path, required=True, help="new ckre_scene_capture executable")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--rasterizer", choices=("webgpu", "opengl", "sdlgpu"), default="webgpu")
    parser.add_argument("--scenes", nargs="+", default=["composite_2d", "composite_3d"])
    parser.add_argument("--size", default="1920x1080")
    parser.add_argument("--warmup", type=int, default=300)
    parser.add_argument("--measured", type=int, default=1200)
    parser.add_argument("--repeats", type=int, default=4)
    parser.add_argument("--focus-retries", type=int, default=2,
                        help="retry only an unfocused capture, retaining the rejected profile")
    args = parser.parse_args()
    if args.focus_retries < 0:
        parser.error("--focus-retries must be nonnegative")
    tools = {"baseline": args.baseline.resolve(), "candidate": args.candidate.resolve()}
    out = args.out.resolve()
    if args.repeats < 2 or args.warmup < 0 or args.measured < 1:
        parser.error("need at least two repeats, nonnegative warmup and a positive measurement interval")
    if any(not scene.replace("_", "").isalnum() for scene in args.scenes):
        parser.error("invalid scene name")
    if not all(tool.is_file() for tool in tools.values()) or len(set(tools.values())) != 2:
        parser.error("provide two distinct scene capture executables with adjacent renderer libraries")
    if out.exists() and any(out.iterdir()):
        parser.error("--out must be empty")
    out.mkdir(parents=True, exist_ok=True)
    settings = tools["baseline"].parent / "CK2_3D.ini"

    def binaries():
        return {name: identities(tool, tool.parent) for name, tool in tools.items()}

    before = binaries()
    (out / "binaries.json").write_text(json.dumps(before, indent=2), encoding="utf-8")
    summary = {}
    for scene in args.scenes:
        reference = out / scene / "1" / "baseline"
        workload = None
        runs = {name: [] for name in tools}
        for i in range(args.repeats):
            for name in (reversed(tools) if i % 2 else tools):
                folder = out / scene / str(i + 1) / name
                for attempt in range(args.focus_retries + 1):
                    result = capture(tools[name], scene, folder, reference, settings, args)
                    if result is not None:
                        break
                    rejected = folder.with_name(f"{name}-unfocused-{attempt + 1}")
                    folder.rename(rejected)
                    print(f"Window lost focus, excluded {rejected}", flush=True)
                else:
                    raise ValueError(f"could not measure {folder} in the foreground")
                work, row = result
                if workload is not None and workload != work:
                    raise ValueError(f"driver, drawable size, draw or primitive counts changed in {folder}")
                workload = work
                runs[name].append(row)
                print(scene, i + 1, name, f'median {row["median"]:.4f} ms, p95 {row["p95"]:.4f} ms', flush=True)
        metrics = ("median", "p95", "p99", "passesPerFrame")
        results = {name: {k: median(row[k] for row in rows) for k in metrics} for name, rows in runs.items()}
        driver, width, height = workload[0]
        summary[scene] = dict(driver=driver, drawableSize=[width, height], runs=runs, medianOfRuns=results)
    if binaries() != before:
        raise ValueError("binaries or configuration changed during measurement")
    (out / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
