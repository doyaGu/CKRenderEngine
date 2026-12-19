# Vulkan presentation timing on Windows

This tool prepares a separate profiling build of SDL 3.4.22. SDL_GPU does not
expose a Vulkan command buffer or query pool through its public interface.
The application and the production SDL package stay unchanged. The trace
adds queries and CPU probes, so measure final frame rates with the same
runtime built without tracing. To trace the [optional extended Vulkan
runtime](../../tools/sdl_vulkan/README.md), pass its generated source tree
to the profiler's preparation script.

Use an MSVC developer shell for the same architecture as the program.
Use a fresh output directory outside the SDL checkout. The GPU must expose
`VK_EXT_calibrated_timestamps`, QPC and device time domains, and 64-bit
graphics queue timestamps. Use one device per process, created, driven and
destroyed on the render thread. The output file is written at device shutdown.

```powershell
python -B prepare.py C:/src/SDL3-3.4.22 C:/scratch/trace-src
cmake -G Ninja -S C:/scratch/trace-src -B C:/scratch/trace-build -DCMAKE_BUILD_TYPE=Release -DSDL_LIBC=ON -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF
cmake --build C:/scratch/trace-build --target SDL3-shared
```

Put the resulting SDL3.dll next to a **private copy** of the test executable
and its dependencies. For example, in the private runtime directory use

```powershell
$env:CKRE_SDL_GPU_DRIVER = 'vulkan'
$env:CKRE_VK_TRACE = Join-Path $PWD 'gpu.csv'
./ckre_scene_capture.exe --render-engine-dir . --rasterizer sdlgpu --scene composite_3d --size 1920x1080 --frames 4500 --out capture
Remove-Item Env:CKRE_VK_TRACE
```

From this directory run

```powershell
python -B summarize.py C:/scratch/runtime/gpu.csv --csv C:/scratch/runtime/timeline.csv
python -B summarize.py C:/scratch/runtime/gpu.csv --cadence-hz 119 --cadence-hz 120 --cadence-hz 121 --stall-us 300
python -B summarize.py C:/scratch/runtime/gpu.csv --by-cpu
python -B test_summary.py
```

For a steady interval, compare the measured display frequency with adjacent
frequencies. The cadence report uses the first slot check (`slotQpc`), before
any blocking retry. It gives the mean resultant length of the phases for all
checks and for waits exceeding the threshold. Values near one indicate a
common phase, while zero means the phase vectors cancel. Small samples can
give high values by chance. Periodicity alone cannot establish a cause.

Use `--from-qpc` and `--to-qpc` to restrict a run to a steady window. Recording
stops at 131072 command buffers. Missing queries, startup frames without
a previous slot and non-presenting submissions have no presentation interval
in the summary. The raw trace retains them. `pending` counts SDL command buffers
still tracked before the current submit, including completed but unrecycled work.

## Comparing presentation waits with display refresh

On Windows, place the test window on the primary display. In another
terminal start a 64-bit Python collector just before the traced run.

```powershell
python -B vblank.py monitor.csv --seconds 60
python -B summarize.py gpu.csv --vblank-csv monitor.csv --stall-us 300
```

The collector samples QPC after D3DKMTWaitForVerticalBlankEvent returns.
Only wake-ups confirmed by D3DKMTGetScanLine are used. Signed offsets
in microseconds refer to the nearest observed wake-up. The tool excludes
intervals outside 0.5–1.5 times the median period and requires all three
markers of each long wait to have coverage. Check the matched sample count
against `stalls`. A narrow distribution relative to `allSlots` suggests
refresh-related scheduling. Wake-up latency and variable refresh affect
these measurements. They cannot identify which process owned a GPU queue.

## Interpreting the timeline

All summary durations use microseconds. `interval` measures consecutive
vkQueuePresentKHR returns. Application frame-end timestamps are preferable
for end-to-end benchmarks. `gpu` measures top-of-pipe to bottom-of-pipe in
the same command buffer. SDL reads the results on fence retirement without
waiting on the query. The two device/QPC calibration pairs bracket the run.
Their maximum deviations in nanoseconds are in `error0` and `error1`.

`prior` identifies the command buffer whose fence guarded this slot.
`priorStartDelay` runs from entry into vkQueueSubmit to the first device
timestamp. It includes submission, dependencies and queue scheduling.
`priorAge` is how long ago the CPU submitted that buffer when reusing the slot.
`remaining` estimates the positive interval from reuse to the prior GPU end.
The difference between `slot` and `remaining` may include fence signaling,
thread wake-up, SDL cleanup and calibration error. These are overlapping
intervals and cannot be added.

The seven CPU markers record QPC, thread cycles, Windows dispatch wait-reason
bitmap, cumulative context switches and CPU number using thread profiling.
`busy` reports the fence status sampled before the slot check. `switches`
and `migrated` describe the slot check only. A context switch alone cannot
identify the scheduler, compositor or driver component responsible for a stall.
`acquire`, `submit` and `present` time the Vulkan API calls separately.

With `--by-cpu`, `beforeSlot` spans the previous present return to the
first slot check, including the game loop and command recording. Groups
use the logical processor at the slot check. `sameCpuNoSwitch` requires
matching processor numbers and no observed context switch in that interval.
Interrupts, SMT contention and clock differences are still possible. Use
these groups on a single Windows processor group and compare sample counts
before interpreting tail percentiles.

Add `--thread-cycles` to compare each presentation interval with the
main thread's cycle delta. `cycleCalibration` uses the median cycles per
microsecond before the slot check among uninterrupted, same-CPU samples in
the requested QPC range. Check the sample count and P01/P99 spread first.
Each `Residual` field is elapsed time minus the corresponding cycle delta
divided by that rate. `frameSwitched` reports whether a context switch
occurred anywhere between consecutive presentations. Compare its mean and
the residuals for the slowest percent with those for all frames.

Residuals include blocking, descheduling, counter rate variation and
measurement error. Small negative estimates are retained. Large rate
variation limits the interpretation of individual samples. A residual
alone cannot distinguish preemption from a voluntary wait. The interval
includes the individual stages, which must not be added to it.
