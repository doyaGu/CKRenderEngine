import unittest

from summarize import correlate, cpu_breakdown, estimate_cycle_residuals, slot_cadence, summarize, vblank_offsets


class VulkanTimelineTest(unittest.TestCase):
    def setUp(self):
        # Large absolute timestamps exercise precision when subtracting the calibration origin.
        origin = 1700000000000000000
        self.meta = dict(frequency=10000000, period=1, gpu0=origin, gpu1=origin + 1000000,
                         qpc0=10000, qpc1=20000)
        self.prior = dict(id=1, prior=0, gpuBegin=origin + 300000, gpuEnd=origin + 350000,
                          presented=11500, submit=11000)
        self.current = dict(id=3, prior=1, acquire=13000, ready=13600, acquired=13650,
                            submit=13700, submitted=13800, presented=14000,
                            gpuBegin=origin + 500000, gpuEnd=origin + 520000,
                            acquire_switches=99, ready_switches=101, signaled=0,
                            acquire_cpu=3, ready_cpu=5)

    def test_offscreen_submission_between_presentations(self):
        records = [self.prior, dict(id=2, presented=0), self.current]
        row, = correlate(self.meta, records)
        self.assertEqual(row["interval"], 250)
        self.assertEqual(row["remaining"], 50)
        self.assertEqual(row["priorAge"], 200)
        self.assertEqual(row["priorStartDelay"], 200)
        self.assertEqual(row["priorGpu"], 50)
        self.assertEqual(row["gpu"], 20)
        self.assertEqual(row["slot"], 60)
        self.assertEqual(row["switches"], 2)
        self.assertEqual(row["migrated"], 1)

    def test_incomplete_query_or_missing_fence_is_not_a_zero_duration_sample(self):
        for change in (dict(gpuEnd=0), dict(prior=0), dict(ready=0)):
            self.assertEqual(list(correlate(self.meta, [self.prior, dict(self.current, **change)])), [])

    def test_bad_calibration(self):
        with self.assertRaises(ValueError):
            list(correlate(dict(self.meta, gpu1=0), []))

    def test_cadence_uses_slot_entry_not_presentation(self):
        row, = correlate(self.meta, [self.prior, self.current], include_slot_qpc=True)
        self.assertEqual(row["slotQpc"], self.current["acquire"])
        self.assertNotIn("slotQpc", summarize([row])["mean"])
        rows = [dict(slotQpc=2**55 + i * 5, slot=500 if i % 2 else 300) for i in range(16)]
        cadence = slot_cadence(rows, 1200, 120, 300)
        self.assertEqual(cadence["all"], dict(samples=16, concentration=0))
        self.assertEqual(cadence["stalls"], dict(samples=8, concentration=1))
        self.assertEqual(slot_cadence(rows, 1200, 60, 300)["stalls"]["concentration"], 0)
        self.assertIsNone(slot_cadence(rows, 1200, 120, 500)["stalls"]["concentration"])

    def test_invalid_cadence(self):
        for hz, threshold in [(0, 1), (120, -1), (float("nan"), 1), (120, float("inf"))]:
            with self.assertRaises(ValueError):
                slot_cadence([], 1200, hz, threshold)

    def test_vblank_excludes_gaps_and_outside_samples(self):
        blanks = [0, 1000, 2000, 3000, 5000, 6000]
        rows = [dict(slotQpc=t, slot=60, priorAge=20) for t in (-10, 1100, 3300, 6100)]
        rows.append(dict(slotQpc=2300, slot=50))
        result = vblank_offsets(rows, 10000000, blanks, 50)
        self.assertEqual(result["stalls"], 4)
        self.assertEqual(result["allSlots"]["samples"], 2)
        self.assertEqual(result["slot"]["samples"], 1)
        self.assertEqual(result["slot"]["p50"], 10)
        self.assertEqual(result["priorSubmit"]["p50"], -10)
        self.assertEqual(result["ready"]["p50"], -30)
        self.assertEqual(vblank_offsets(rows, 10000000, blanks, 60)["slot"], dict(samples=0))

    def test_invalid_vblank_recording(self):
        for blanks in ([], [10], [10, 10], [20, 10]):
            with self.assertRaises(ValueError):
                vblank_offsets([], 10000000, blanks, 0)

    def test_cpu_breakdown_uses_last_present_even_when_guarded_by_an_older_fence(self):
        previous = dict(id=2, presented=12500, gpuBegin=0, presented_cpu=3, presented_switches=99)
        row, = correlate(self.meta, [self.prior, previous, self.current], include_cpu=True)
        self.assertEqual(row["beforeSlot"], 50)
        self.assertEqual(row["slot"], 60)
        self.assertEqual(row["priorAge"], 200)
        self.assertNotIn("slotCpu", summarize([row])["mean"])
        groups = cpu_breakdown([row, dict(row, beforeSlot=350, beforeSlotSwitches=1),
                                dict(row, slotCpu=4, beforeSlotMigrated=1)])
        self.assertEqual(groups[0]["all"], dict(samples=2, p50=200, p99=350))
        self.assertEqual(groups[0]["sameCpuNoSwitch"], dict(samples=1, p50=50, p99=50))
        self.assertEqual(groups[1]["sameCpuNoSwitch"], dict(samples=0))

    def test_cycle_residuals_use_uninterrupted_reference_and_handle_counter_wrap(self):
        previous = dict(self.prior, presented_cycles=2**64 - 100, presented_switches=99, presented_cpu=3)
        current = dict(self.current, acquire_cycles=1400, ready_cycles=1500, submit_cycles=1600,
                       submitted_cycles=1701, presented_cycles=1800, presented_switches=101)
        row, = correlate(self.meta, [previous, current], include_cycles=True)
        switched = dict(row, beforeSlotSwitches=1, beforeSlotCycles=100)
        migrated = dict(row, beforeSlotMigrated=1, beforeSlotCycles=100)
        self.assertEqual(estimate_cycle_residuals([row, switched, migrated]),
                         dict(samples=1, cyclesPerUs=10, p01=10, p99=10))
        self.assertEqual(row["intervalResidual"], 60)
        self.assertEqual(row["slotResidual"], 50)
        self.assertAlmostEqual(row["submitResidual"], -.1)
        self.assertEqual(row["frameSwitched"], 1)
        self.assertEqual(switched["beforeSlotResidual"], 140)
        with self.assertRaises(ValueError):
            estimate_cycle_residuals([switched, migrated])
        with self.assertRaises(ValueError):
            list(correlate(self.meta, [previous, dict(current, ready_cycles=0)], include_cycles=True))

    def test_slowest_percent_uses_the_same_frames_for_all_fields(self):
        result = summarize([dict(interval=i, slot=100-i) for i in range(1, 101)])
        self.assertEqual(result["p99"], 99)
        self.assertEqual(result["slowestPercent"]["slot"], 0)


if __name__ == "__main__":
    unittest.main()
