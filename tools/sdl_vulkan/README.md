# Optional Vulkan runtime for SDL 3.4.22

Stock SDL limits each window to three frames in flight. Use this build
when GPU traces show repeated slot waits aligned with desktop refresh
even though the previous command buffer spends little time executing.
See the [timing tools](../../tests/vulkan_trace/README.md) for measurement.
Check both frame intervals and input latency on the target display.

Run the following from this directory in a developer shell matching the
Player architecture. Supply an unmodified SDL 3.4.22 source tree. The
script checks the version and patch locations before making a separate
copy, and refuses an existing destination.

```powershell
python -B prepare.py C:/src/SDL3-3.4.22 C:/scratch/sdl-vk-src
cmake -G Ninja -S C:/scratch/sdl-vk-src -B C:/scratch/sdl-vk-build -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF -DCMAKE_INSTALL_PREFIX=C:/scratch/sdl-vk
cmake --build C:/scratch/sdl-vk-build
cmake --install C:/scratch/sdl-vk-build
```

On Windows, configure a separate Ballanced build with
`-DSDL3_DIR=C:/scratch/sdl-vk/cmake` and stage it normally. Include the
SDL license from the source tree when distributing the modified runtime.
For a local comparison copy the installed SDL3.dll beside a private copy
of the executable. Keep the original SDK intact.

The modified library advertises `CKRE.vulkan.max_frames=8` on the Vulkan
device. It increases both per-window arrays and their creation, retirement
and destruction loops. Other drivers retain the SDL API limit. SDL still
clamps the swapchain image count to the surface limits. Each additional
1920×1080 RGBA8 image alone requires about 7.9 MiB before alignment.
The renderer matches its pending submission limit to the negotiated
depth only for window presentation on its own Vulkan device.

The Vulkan driver also reuses graphics descriptor sets within a render
pass. On a pipeline switch it checks each cached set layout independently.
Texture, sampler and uniform buffer changes still invalidate their sets.
The next draw binds all four sets with the new pipeline layout and current
dynamic offsets, even when no descriptors need writing. A vertex buffer
change alone only rebinds the vertex buffers. This optimization also runs
at depth 3, so use the previous extended runtime at the same depth when
measuring its effect separately from the queue change.

With an immediate-capable Vulkan surface, run `test_sdl_gpu_pixels` with
`CKRE_SDL_GPU_DRIVER=vulkan` and `CKRE_TEST_EXPECT_IMMEDIATE_FRAMES=8`.
The test wraps the ring and returns to VSync. Repeat with
`CKRE_SDL_GPU_VULKAN_IMMEDIATE_FRAMES=3` and an expectation of 3 to
compare queue depths on the same runtime. With stock SDL, requesting 8
and expecting 3 checks the fallback.
