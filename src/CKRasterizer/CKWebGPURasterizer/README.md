# CKWebGPURasterizer

This C++20 rasterizer implements the CK rasterizer context on the WebGPU C API.
The dynamic entry point is `CKRasterizerGetInfo`. A static host registers
`CKWebGPURasterizerGetInfo`. The driver name is `webgpu`.

## Build

Desktop builds leave `CKRE_BUILD_WEBGPU_RASTERIZER` off by default. Choose
one SDK per build directory. Match its architecture to Player and SDL 3.4.22.
The following commands run from Ballanced with Ninja in a compiler environment.

```sh
cmake -S . -B build/wgpu -G Ninja -DCMAKE_BUILD_TYPE=Release -DCKRE_BUILD_WEBGPU_RASTERIZER=ON -DCKRE_WEBGPU_ROOT=/path/to/wgpu-native -DCKRE_BUILD_TESTS=ON
cmake --build build/wgpu --target stage
```

* The default provider uses the [wgpu-native v29.0.1.1 release](https://github.com/gfx-rs/wgpu-native/releases/tag/v29.0.1.1).
  Extract the matching package with its `include`, `lib` and
  `wgpu-native-meta` directories intact. CMake checks the release tag when
  present. The Windows MSVC package supplies `wgpu_native.dll.lib` and
  `wgpu_native.dll`. The shared runtime is needed even for static CK builds.
* For Dawn add `-DCKRE_WEBGPU_PROVIDER=dawn` and set `CKRE_WEBGPU_ROOT` to
  the Dawn installation prefix containing the CMake package for
  `dawn::webgpu_dawn`. Match its compiler and C++ runtime. The Windows x64
  package tested at revision `bc30df8a89b76d564b9574ec643d438cff5c5da0`
  used VS 2026 and `-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL`.
  For D3D12, set `CKRE_WEBGPU_DXC_DIR` to a directory containing compatible
  `dxcompiler.dll` and `dxil.dll` if SDK discovery fails. Verify redistribution
  terms for the SDK, its dependencies and DXC before packaging.
* Under Emscripten, the provider is `emdawnwebgpu`. The port is applied to
  both compilation and linking. Ballanced supplies the static Player preset.

Use `-DBALLANCE_BUILD_STATIC=ON` to link the rasterizer into Player. For
WebGPU alone also set `CKRE_BUILD_GL_RASTERIZER` and
`CKRE_BUILD_SDL_GPU_RASTERIZER` to `OFF`. Standalone NeMo2 accepts
`-DNEMO_MODULES=CKWebGPURasterizer`. Player and `ckre_scene_capture` accept
`--rasterizer webgpu`. Player accepts `Rasterizer = webgpu` in Player.ini.
Automatic selection tries the compiled drivers in SDL_GPU, OpenGL, WebGPU
order on driver or context failure.

## Rendering and lifetime

The context owns the queue, surface, render passes and caches. CKFFPLib
prepares geometry, tracks resource use and builds the fixed-function shader
IR. CKJitWGSL emits linked vertex and fragment entry points with compact
varyings. The program cache holds up to 256 entries and each program keeps
up to 128 material bind groups. Uniform offsets use the device alignment.
The screen shader handles presentation, post-processing, clears, scaled
copies and mip generation. The virtual back buffer remains readable after
presentation. Sample counts are 1 and 4.

For a host-owned device, set the SDL window pointer property
`CKWEBGPU_DEVICE_PROPERTY` to a live `CKWebGPUHostDevice` before creating the
context. Supply a matching instance, adapter and device from the same provider.
Keep the property valid for subsequent creations or clear it after creation.
The context takes its own references. The host manages device-loss callbacks
on devices it creates.

Use `CKWebGPUImportTexture(ctx, &desc, device, texture, &handle)`. The host
must identify the actual creating device. The context checks the supplied
identity, dimensions, mip count, format, sample count and usages. For a
color back buffer use a single-level, single-sample BGRA8Unorm or RGBA8Unorm
2D texture of the drawable size, with `TextureBinding | CopySrc | RenderAttachment`
and `CKRST_TEXTURE_RENDERTARGET`. Include `CopyDst` for uploads. Bind the handle
with `SetBackBufferTexture` between frames. This suppresses window presentation.
Resize or bind zero to return to the window. Release the CK handle when done.
Do not destroy the host texture while the context uses it.

`RequestReadback` captures a snapshot into a padded staging buffer. Callbacks
receive tightly packed BGRA rows, in request order. Copy callback data before
returning. Closing the context fails outstanding requests once each.
`CopyToMemoryBuffer` waits for a mapped snapshot outside an open frame.

## Tests

With `CKRE_BUILD_TESTS=ON`, build `ShaderJitWGSLTest`. The static rasterizer
also enables `webgpu_ffp_pixel_tests` and the dynamic build provides
`scene_capture_webgpu_golden` when the scene capture tool is enabled.
Set `CKRE_TEST_WEBGPU_RUNTIME=OFF` to omit GPU tests on build-only machines.
For desktop GPU tests run from an interactive session with the provider
runtime on the loader path.

```powershell
$env:CKRE_RUN_GPU_RUNTIME_TESTS = "1"
ctest --test-dir build/wgpu -C Release -R 'webgpu|ShaderJitWGSL|RasterizerInstall' --output-on-failure
```

The golden test uses the shared scenes and reviewed references with the
existing channel tolerance of 2 and minimum matching fraction of 99.5%.

## Comparing performance

Build two Release copies of `ckre_scene_capture` and the engine plugins with
the same SDK and compiler. Keep each executable beside its own libraries.
From the RenderEngine root, run the following with an empty output directory.

```powershell
python -B tests/scene_benchmark_compare.py --baseline build/before/bin/ckre_scene_capture.exe `
    --candidate build/after/bin/ckre_scene_capture.exe --out build/webgpu-comparison
```

Use `--rasterizer opengl` or `--rasterizer sdlgpu` for the other backends.
For SDL_GPU, set `CKRE_SDL_GPU_DRIVER` to pin the native driver. The comparison
checks the active driver and drawable size across runs. An unfocused capture
is retained separately and retried up to `--focus-retries` times (default 2).

Keep the capture window focused. Each of the two composite scenes runs four
pairs at 1920x1080, reversing the order on alternate pairs. Each process uses
the baseline settings, warms up for 300 frames and measures 1200 frames.
The script checks per-frame draw and primitive counts and compares every
capture to the first baseline image with a channel tolerance of 2 and a
required match of 100%. Use the separate golden test for reference images.
`summary.json` reports the median across runs of each timing statistic in
milliseconds. Timings include presentation and GPU backpressure in
`CKRenderContext::Render`. They exclude simulation and do not isolate GPU time.

The interop pixel test also checks submission behavior without a timing
threshold. Transient vertices, indices and uniforms are packed per stream
until submission or rollover. A full attachment clear starts the draw pass.
An update to a persistent buffer only forces submission when pending draws
still read that buffer.
