import unittest

from summarize import correlate, summarize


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

    def test_slowest_percent_uses_the_same_frames_for_all_fields(self):
        result = summarize([dict(interval=i, slot=100-i) for i in range(1, 101)])
        self.assertEqual(result["p99"], 99)
        self.assertEqual(result["slowestPercent"]["slot"], 0)


if __name__ == "__main__":
    unittest.main()
