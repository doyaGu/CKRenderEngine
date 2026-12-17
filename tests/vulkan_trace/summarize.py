"""Correlate Vulkan command timestamps with swapchain slots and thread scheduling."""
import argparse
import csv
import json
import math
import statistics
from pathlib import Path


def load(path):
    with path.open(encoding="utf-8", newline="") as stream:
        header = csv.reader(stream)
        meta = dict(zip(next(header), next(header)))
        records = [{k: int(v) for k, v in row.items()} for row in csv.DictReader(stream)]
    return meta, records


def correlate(meta, records):
    frequency = int(meta["frequency"])
    gpu0, gpu1 = int(meta["gpu0"]), int(meta["gpu1"])
    qpc0, qpc1 = int(meta["qpc0"]), int(meta["qpc1"])
    period = float(meta["period"])
    if frequency <= 0 or gpu1 <= gpu0 or qpc1 <= qpc0 or period <= 0:
        raise ValueError("Invalid start/end calibration")
    us = 1e6 / frequency
    slope = (qpc1 - qpc0) / (gpu1 - gpu0)

    def qpc(gpu):
        return qpc0 + (gpu - gpu0) * slope

    previous = None
    by_id = {}
    for row in records:
        by_id[row["id"]] = row
        if not row["presented"]:
            continue
        start, previous = previous, row["presented"]
        if start is None or not row["gpuBegin"] or row["gpuEnd"] < row["gpuBegin"]:
            continue
        prior = by_id.get(row["prior"])
        if not prior or not prior["gpuBegin"] or prior["gpuEnd"] < prior["gpuBegin"]:
            continue
        if not (0 < row["acquire"] <= row["ready"] <= row["acquired"] <= row["submit"]):
            continue

        # Match the actual reuse fence. Extra offscreen commands can make a
        # fixed lookback of N submissions point at an unrelated command buffer.
        yield dict(
            qpc=previous,
            interval=(previous - start) * us,
            slot=(row["ready"] - row["acquire"]) * us,
            busy=int(row["signaled"] == 0),
            switches=row["ready_switches"] - row["acquire_switches"],
            migrated=int(row["ready_cpu"] != row["acquire_cpu"]),
            acquire=(row["acquired"] - row["ready"]) * us,
            submit=(row["submitted"] - row["submit"]) * us,
            present=(previous - row["submitted"]) * us,
            gpu=(row["gpuEnd"] - row["gpuBegin"]) * period / 1000,
            priorGpu=(prior["gpuEnd"] - prior["gpuBegin"]) * period / 1000,
            priorStartDelay=(qpc(prior["gpuBegin"]) - prior["submit"]) * us,
            priorAge=(row["acquire"] - prior["submit"]) * us,
            remaining=max(0, qpc(prior["gpuEnd"]) - row["acquire"]) * us,
        )


def summarize(rows):
    if not rows:
        raise ValueError("No complete presentations with a matching reuse fence in this interval")
    ranked = sorted(rows, key=lambda row: row["interval"])
    tail = ranked[-math.ceil(len(rows) / 100):]

    def means(group):
        return {k: round(statistics.mean(row[k] for row in group), 3) for k in group[0] if k != "qpc"}

    return dict(samples=len(rows), p99=ranked[math.ceil(len(rows) * .99) - 1]["interval"],
                mean=means(rows), slowestPercent=means(tail))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--from-qpc", type=int, default=0)
    parser.add_argument("--to-qpc", type=int, default=2**64 - 1)
    parser.add_argument("--csv", type=Path, help="Optional per-presentation timeline")
    args = parser.parse_args()
    meta, records = load(args.trace)
    rows = [r for r in correlate(meta, records) if args.from_qpc <= r["qpc"] <= args.to_qpc]
    result = summarize(rows)
    if args.csv:
        if args.csv.resolve() == args.trace.resolve():
            parser.error("Timeline and input trace must have distinct paths")
        with args.csv.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
