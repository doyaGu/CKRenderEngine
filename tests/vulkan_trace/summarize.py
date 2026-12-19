"""Correlate Vulkan command timestamps with swapchain slots and thread scheduling."""
import argparse
import bisect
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


def correlate(meta, records, *, include_slot_qpc=False, include_cpu=False, include_cycles=False):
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
        last, previous = previous, row
        if last is None or not row["gpuBegin"] or row["gpuEnd"] < row["gpuBegin"]:
            continue
        prior = by_id.get(row["prior"])
        if not prior or not prior["gpuBegin"] or prior["gpuEnd"] < prior["gpuBegin"]:
            continue
        if not (0 < row["acquire"] <= row["ready"] <= row["acquired"] <= row["submit"]):
            continue

        # Match the actual reuse fence. Extra offscreen commands can make a
        # fixed lookback of N submissions point at an unrelated command buffer.
        sample = dict(
            qpc=row["presented"],
            interval=(row["presented"] - last["presented"]) * us,
            slot=(row["ready"] - row["acquire"]) * us,
            busy=int(row["signaled"] == 0),
            switches=(row["ready_switches"] - row["acquire_switches"]) & 0xffffffff,
            migrated=int(row["ready_cpu"] != row["acquire_cpu"]),
            acquire=(row["acquired"] - row["ready"]) * us,
            submit=(row["submitted"] - row["submit"]) * us,
            present=(row["presented"] - row["submitted"]) * us,
            gpu=(row["gpuEnd"] - row["gpuBegin"]) * period / 1000,
            priorGpu=(prior["gpuEnd"] - prior["gpuBegin"]) * period / 1000,
            priorStartDelay=(qpc(prior["gpuBegin"]) - prior["submit"]) * us,
            priorAge=(row["acquire"] - prior["submit"]) * us,
            remaining=max(0, qpc(prior["gpuEnd"]) - row["acquire"]) * us,
        )
        if include_slot_qpc:
            sample["slotQpc"] = row["acquire"]
        if include_cpu or include_cycles:
            sample["slotCpu"] = row["acquire_cpu"]
            sample["beforeSlot"] = (row["acquire"] - last["presented"]) * us
            sample["beforeSlotSwitches"] = (row["acquire_switches"] - last["presented_switches"]) & 0xffffffff
            sample["beforeSlotMigrated"] = int(row["acquire_cpu"] != last["presented_cpu"])
        if include_cycles:
            sample["frameSwitched"] = int(row["presented_switches"] != last["presented_switches"])
            for name, start, left, right in (
                ("interval", last, "presented", "presented"),
                ("beforeSlot", last, "presented", "acquire"),
                ("slot", row, "acquire", "ready"),
                ("submit", row, "submit", "submitted"),
                ("present", row, "submitted", "presented"),
            ):
                first, final = start[left + "_cycles"], row[right + "_cycles"]
                if not first or not final:
                    raise ValueError("Missing thread profiling sample")
                sample[name + "Cycles"] = (final - first) & 0xffffffffffffffff
        yield sample


def slot_cadence(rows, frequency, hz, threshold_us):
    """Measure concentration of slot entry times within a candidate cycle."""
    if not math.isfinite(hz) or hz <= 0 or not math.isfinite(threshold_us) or threshold_us < 0:
        raise ValueError("Expected a positive frequency and nonnegative wait threshold")
    origin = rows[0]["slotQpc"]

    def measure(group):
        if not group:
            return dict(samples=0, concentration=None)
        phases = [math.tau * (((row["slotQpc"] - origin) * hz / frequency) % 1) for row in group]
        length = math.hypot(sum(map(math.cos, phases)), sum(map(math.sin, phases)))
        return dict(samples=len(group), concentration=round(length / len(group), 4))

    return dict(hz=hz, thresholdUs=threshold_us, all=measure(rows),
                stalls=measure([row for row in rows if row["slot"] > threshold_us]))


def vblank_offsets(rows, frequency, blanks, threshold_us):
    """Signed time from the nearest verified wake-up, excluding missed refreshes."""
    if len(blanks) < 2 or any(a >= b for a, b in zip(blanks, blanks[1:])):
        raise ValueError("Expected at least two strictly increasing vertical blank timestamps")
    if not math.isfinite(threshold_us) or threshold_us < 0:
        raise ValueError("Expected a nonnegative wait threshold")
    tick = 1e6 / frequency
    period = statistics.median(b - a for a, b in zip(blanks, blanks[1:]))

    def offset(value):
        i = bisect.bisect_right(blanks, value)
        if not 0 < i < len(blanks):
            return None
        a, b = blanks[i - 1], blanks[i]
        if not 0.5 * period <= b - a <= 1.5 * period:
            return None
        closest = a if value - a <= b - value else b
        return (value - closest) * tick

    def offsets(samples):
        samples.sort()
        result = dict(samples=len(samples))
        if samples:
            for p in (5, 50, 95):
                result[f"p{p}"] = round(samples[math.ceil(p * len(samples) / 100) - 1], 3)
        return result

    slots, submits, waits, wakes = [], [], [], []
    stalls = 0
    for row in rows:
        start = row["slotQpc"]
        slot = offset(start)
        if slot is not None:
            slots.append(slot)
        if row["slot"] <= threshold_us:
            continue
        stalls += 1
        # Compare the three markers on the same set of matched waits.
        submit = offset(start - round(row["priorAge"] / tick))
        ready = offset(start + round(row["slot"] / tick))
        if None not in (submit, slot, ready):
            submits.append(submit)
            waits.append(slot)
            wakes.append(ready)
    return dict(periodUs=round(period * tick, 3), thresholdUs=threshold_us, stalls=stalls,
                allSlots=offsets(slots), priorSubmit=offsets(submits), slot=offsets(waits), ready=offsets(wakes))


def cpu_breakdown(rows):
    """Separate time before the slot check from time blocked on the slot."""
    groups = {}
    for row in rows:
        groups.setdefault(row["slotCpu"], []).append(row)

    def distribution(group):
        times = sorted(row["beforeSlot"] for row in group)
        result = dict(samples=len(times))
        if times:
            result.update(p50=round(statistics.median(times), 3),
                          p99=round(times[math.ceil(len(times) * .99) - 1], 3))
        return result

    return [dict(cpu=cpu, all=distribution(group),
                 sameCpuNoSwitch=distribution(row for row in group
                                              if not row["beforeSlotSwitches"] and not row["beforeSlotMigrated"]))
            for cpu, group in sorted(groups.items())]


def estimate_cycle_residuals(rows):
    """Compare elapsed time to thread cycles at the observed uninterrupted rate."""
    rates = sorted(r["beforeSlotCycles"] / r["beforeSlot"] for r in rows
                   if not r["beforeSlotSwitches"] and not r["beforeSlotMigrated"]
                   and r["beforeSlot"] > 0 and r["beforeSlotCycles"] > 0)
    if not rates:
        raise ValueError("No uninterrupted samples for thread cycle calibration")
    rate = statistics.median(rates)
    for row in rows:
        for name in ("interval", "beforeSlot", "slot", "submit", "present"):
            # Preserve negative values to expose drift and marker overhead.
            row[name + "Residual"] = row[name] - row[name + "Cycles"] / rate
    return dict(samples=len(rates), cyclesPerUs=round(rate, 3),
                p01=round(rates[math.ceil(len(rates) * .01) - 1], 3),
                p99=round(rates[math.ceil(len(rates) * .99) - 1], 3))


def summarize(rows):
    if not rows:
        raise ValueError("No complete presentations with a matching reuse fence in this interval")
    ranked = sorted(rows, key=lambda row: row["interval"])
    tail = ranked[-math.ceil(len(rows) / 100):]

    def means(group):
        return {k: round(statistics.mean(row[k] for row in group), 3)
                for k in group[0] if k not in ("qpc", "slotQpc", "slotCpu")}

    return dict(samples=len(rows), p99=ranked[math.ceil(len(rows) * .99) - 1]["interval"],
                mean=means(rows), slowestPercent=means(tail))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--from-qpc", type=int, default=0)
    parser.add_argument("--to-qpc", type=int, default=2**64 - 1)
    parser.add_argument("--cadence-hz", type=float, action="append", default=[],
                        help="Test a candidate frequency for periodic swapchain waits (repeatable)")
    parser.add_argument("--stall-us", type=float, default=300, help="Slot wait threshold for cadence analysis")
    parser.add_argument("--vblank-csv", type=Path, help="Concurrent vblank.py recording")
    parser.add_argument("--by-cpu", action="store_true", help="Group pre-acquire durations by logical processor")
    parser.add_argument("--thread-cycles", action="store_true",
                        help="Estimate elapsed time unaccounted for by thread cycles")
    parser.add_argument("--csv", type=Path, help="Optional per-presentation timeline")
    args = parser.parse_args()
    meta, records = load(args.trace)
    rows = [r for r in correlate(meta, records, include_slot_qpc=bool(args.cadence_hz or args.vblank_csv),
                                  include_cpu=args.by_cpu, include_cycles=args.thread_cycles)
            if args.from_qpc <= r["qpc"] <= args.to_qpc]
    if args.thread_cycles:
        calibration = estimate_cycle_residuals(rows)
    result = summarize(rows)
    if args.thread_cycles:
        result["cycleCalibration"] = calibration
    if args.by_cpu:
        result["beforeSlotByCpu"] = cpu_breakdown(rows)
    if args.cadence_hz:
        result["cadence"] = [slot_cadence(rows, int(meta["frequency"]), hz, args.stall_us)
                             for hz in args.cadence_hz]
    if args.vblank_csv:
        with args.vblank_csv.open(encoding="utf-8-sig", newline="") as stream:
            blanks = [int(row["qpc"]) for row in csv.DictReader(stream) if row["blank"] == "1"]
        result["vblank"] = vblank_offsets(rows, int(meta["frequency"]), blanks, args.stall_us)
    if args.csv:
        if any(path and args.csv.resolve() == path.resolve() for path in (args.trace, args.vblank_csv)):
            parser.error("Timeline and input files must have distinct paths")
        with args.csv.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
