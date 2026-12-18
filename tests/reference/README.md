# Render engine visual references

This directory contains portable inputs for rasterizer regression tests. The
original `CKDX8Rasterizer.dll` is the visual oracle.

## Versioned assets

- `caps-baseline.json` contains the legacy capability values used to generate
  `CKRasterizerCapsBaseline.generated.h`.
- `frames/oracle/<scene>.png` contains procedural reference frames. These
  fixtures do not contain game assets.
- `frames/golden/<platform>/<scene>.png` contains reviewed regression frames
  and a `baseline.json` recording their source revisions and hashes. The
  [golden frame notes](frames/golden/README.md) describe the shared DX8
  reference for `material_channels`.

Local captures, proprietary modules, machine details, process metadata and
acceptance records are intentionally not versioned.

## Sprite text

`sprites_text` draws `NeMo2 0123456789 CK2_3D` in white at weight 700 on a
transparent 400×48 sprite. The requested character height is 24 pixels.
The SDK build measures the point conversion with `VxGetFontInfo` and requires
a signed Win32 height of −24. At 96 DPI that takes 18 points. The NeMo2 build
uses −24 directly. The native scene and the four `present_*` variants still
exercise the platform font renderer.

The [DX8 frame](frames/oracle/sprites_text.png) and
[uncomposited input](inputs/sprites_text.bgra) came from the original x86
CK2, CK2_3D and CKDX8Rasterizer DLLs under Wine 11.0 on macOS. A Win32 capture
harness built the shared scene with Virtools SDK 2.1 revision
`3f4377c5937c77f60ea0eed5f9ef9ea3f784317c`. It used Arial Bold at 96 DPI,
read the native sprite surface after frame 1 and captured the 640×480
back buffer before presenting frame 5. Reading after presentation returned
a black frame on this swap chain. The input contains only tightly packed
BGRA8 glyph pixels and transparent black, in top-to-bottom row order.

To recapture both files, use the standalone x86 SDK build with the original
DLLs. Keep the output in a review directory.

```text
ckre_scene_capture.exe --native-window-handle --render-engine-dir <original-engines> --driver 0 --scene sprites_text --size 640x480 --frames 5 --no-present-last --export-sprite-text --out <review-directory>
```

Normal captures keep native font differences visible and use the reviewed
platform frames. For an independent check of upload, placement and blending,
`--sprite-text-input` replaces the caption surface after the native first
frame. The full image is compared with the DX8 frame at 2/255 and 99.5%
with no mask. Frame 1 cannot be used as a replay checkpoint.

```sh
ctest --test-dir <build> -j1 --output-on-failure \
  -R '^(SceneCaptureSpritesTextReference|scene_capture_(opengl|sdlgpu)_sprites_text_dx8)$'
```

## Spotlight

`lighting_spotlight` uses a white spotlight, unit distance attenuation and
a matte diffuse coefficient of 0.2. The inner cone factor saturates at one,
so the maximum RGB channel value is 51/255. A second black light switches
the modern shader to its packed light path without adding any light.
The outer angle stays at 45°.

| Frame | Inner angle | Exponent | Light upload | DX8 peak |
| --- | --- | --- | --- | --- |
| 1 | 0° | 1 | Inline | 51 |
| 5 | 20° | 1 | Inline | 51 |
| 30 | 0.6 rad | 1 | Packed | 51 |
| 120 | 0.6 rad | 2 | Packed | 51 |

The original x86 DLLs under Wine 11.0 on macOS rendered the shared scene
with the same SDK revision as the sprite text capture. To reproduce it,
start a fresh process for each frame number `N` and read the back buffer
before the last swap.

```text
ckre_scene_capture.exe --native-window-handle --render-engine-dir <original-engines> --driver 0 --scene lighting_spotlight --size 640x480 --frames N --no-present-last --out <review-directory-N>
```

The [five-frame reference](frames/oracle/lighting_spotlight.png) is frame 5.
The [120-frame run](frames/oracle/checkpoints) uses
`lighting_spotlight.frame-N.png` for each checkpoint and
`lighting_spotlight.png` for the final read of frame 120. For a focused
`tests/scene_capture_jit.py` run, add `--scenes lighting_spotlight` and
`--reference-dir tests/reference/frames/oracle/checkpoints`.
Both rasterizers compare at 2/255 per channel. On macOS, the OpenGL test
uses a one-pixel mask at (329,188) for the triangle coverage difference
observed on Apple Software Renderer at all four checkpoints on x64 and ARM64.
The remaining pixels and the diffuse peak check use the same limits.

```sh
ctest --test-dir <build> -j1 --output-on-failure \
  -R '^scene_capture_(opengl|sdlgpu)_lighting_spotlight_dx8$'
```

The [native Windows probe](../../tools/d3d8_spot_probe/README.md) records
two separate driver-sensitive observations, inner-cone amplification with
hardware vertex processing and triangle coverage at (311,188). Keep native
Windows captures separate when investigating either difference.

## Cube maps

Vulkan on llvmpipe compares the fully generated vertex and fragment
pipeline against the interpreter with one masked pixel at (450,210) in
frame 90 of `cube_mip_dynamic`. Both x64 and ARM64 show the identical
checker intensity difference at this silhouette pixel. Fragment-only JIT,
the other checkpoints and comparisons against an external reference keep
checking that pixel.

Direct3D 12 WARP has a separate one-pixel mask at (320,371) in frame 90.
It applies only to the two internal WARP JIT comparisons. Comparisons
against external references still check that pixel.

The pixel is on the checker texture's +Z face. The 2× anisotropic filter
uses native sampling when the distance to the face edge exceeds the
sampling footprint margin. On x64, switching the vertex shader in the JIT
pipeline changes that distance by about 0.000153 base-level texels, enough
to cross the threshold. The red and blue channels are 171 with JIT off or
fragment-only JIT on x86 and x64, and 163 with full JIT. On ARM64, JIT off
and full JIT give 163, while fragment-only JIT gives 171.

Forcing the native path produced 163 in all three modes on x64 and ARM64.
Forcing the explicit path produced 171 with two taps at mip levels 2 and 3.
The mask keeps this measured sampling difference local to the parity test.
[WARP x64 capture](https://github.com/doyaGu/NeMo2/actions/runs/49171899924) ·
[WARP ARM64 capture](https://github.com/doyaGu/NeMo2/actions/runs/49172349021)

The [static sphere](frames/oracle/cube_face_filter.png) shows six solid
faces at frame 5. The [dynamic captures](frames/oracle/checkpoints) use the
same x86 DLLs, Wine 11.0 and SDK revision as the spotlight captures. A small
Win32 harness compiled `ScenesRtt.cpp` and `SceneUtil.cpp` from `c0e16bf7`
with the SDK headers. Each image came from a fresh 640×480 run through frame
N, read with `DumpToMemory` before the final swap. The unsuffixed files in
`checkpoints` contain frame 120. The solid and checker spheres use identical
geometry and motion.

The original D3D8 trace shows that the material's anisotropic minification
state block writes `D3DTSS_MAXANISOTROPY = 2` after the application's request
for 8. The material now applies this setting to cube textures. A caller can
still set the sampler limit after binding. Each uploaded power-of-two 32-bit
color face uses the original integer mip reduction, including 127 for the
first black/white checker average.

The dynamic mip tests run at 640×480 and 1920×1080. The 120-frame runs
check the six filter checkpoints, including nearest minification with
linear magnification at frame 30. The 420-frame runs check the viewport
edges (149, 202, 383 at 640×480 and 228, 355 at 1920×1080) and grazing
reflections (400, 405, 413, 416 at 1920×1080 and 420 at both sizes).
The [software captures](https://github.com/doyaGu/NeMo2/actions/runs/50174797815)
show differences at point texel, face and filter transitions. The internal
comparison uses [exact color pairs](pairs) for WARP fragment and full JIT
at 1920x1080 and for llvmpipe full JIT at both sizes. The latter matched
across [x64](https://github.com/doyaGu/NeMo2/actions/runs/50243157793)
and [ARM64](https://github.com/doyaGu/NeMo2/actions/runs/50243171301). Each row records the capture label, x, y,
interpreter RGBA and JIT RGBA in hexadecimal. Unsuffixed images are the
final captures and use the last frame number. A row matches only when both colors match exactly. The
tool reports the number of matches. All other pixels must still pass the
2/255 threshold, including at these coordinates if either color changes.
External comparisons and hardware drivers never use these files.

These tests use the original seam validator and do not replay the trilinear
golden input. SDL_GPU also compares fragment-only and full JIT against the
precompiled path at every new checkpoint, without masks. In particular,
frame 5 at 1920×1080 checks point texel selection and frames 202 and 228
check reflection rounding in the DXBC companion vertex shader. Set
`CKRE_SDL_GPU_DRIVER` to `vulkan` or `direct3d12` to exercise each installed
driver. Repeat with `CKRE_SDL_GPU_FF_JIT=0` for the precompiled path.

```sh
bin/material_tests --cube
bin/ff_native_fragment_jit_tests --cube
bin/VertexCacheOptimizerTopologyTest --gtest_filter='*EqualMissCandidatesFollowLegacyIncidenceOrder'
ctest -j1 --output-on-failure -R '^((opengl|sdl_gpu|webgpu)_cube_pixel_tests|scene_capture_(opengl|sdlgpu|webgpu)_cube_mip_dynamic.*)$'
```

For the separate strict DX8 comparison, select `cube_filter_dynamic` or
`cube_mip_dynamic` and run one backend at a time.

```sh
bin/ckre_scene_capture --render-engine-dir <engines> --rasterizer opengl \
  --scene cube_mip_dynamic --size 640x480 --frames 120 --capture-frames 1,5,30,60,90,120 \
  --out <review-directory> --compare <engine-source>/tests/reference/frames/oracle/checkpoints \
  --require-all --threshold 2 --min-pass 1
```

The table counts pixels exceeding 2/255 at 640×480 on an Apple M5 Pro.
The comparison uses every pixel. Both rasterizers match the static sphere
exactly. Both moving scenes still fail the strict comparison.

| Frame | Solid, OpenGL | Solid, SDL_GPU Metal | Checker, OpenGL | Checker, SDL_GPU Metal |
| --- | ---: | ---: | ---: | ---: |
| 1 | 1 | 1 | 34 | 30 |
| 5 | 0 | 0 | 10 | 10 |
| 30 | 1 | 1 | 10 | 10 |
| 60 | 1 | 1 | 1 | 1 |
| 90 | 3 | 28 | 8 | 50 |
| 120 | 4 | 41 | 4 | 69 |
| Total | 10 | 72 | 67 | 170 |
| Previous total (`a8a5d0cd`) | 10 | 72 | 67 | 173 |
| Earlier total (`473d1b49`) | 10 | 158 | 67 | 276 |
| Earlier total (`ca753e5a`) | 16 | 209 | 2035 | 2431 |
| Earlier total (`30981025`) | 26 | 213 | 3986 | 4775 |
| Earlier total (`d9143813`) | 1245 | 1245 | 10642 | 10015 |

Triangle order affects the implicit derivatives used for mip selection.
The original CK2_3D vertex-cache scorer compares a vertex's local incidence
slot with the candidate's global face index. Restoring that comparison
reduced the Metal checker total to 2844. Sampling the original direction
with the nearest mip sampler then reduced frame 1 from 330 to 135 and
frame 30 from 304 to 86. Bias, minimum mip overrides, exact face ties
and linear magnification still use explicit texel selection on SDL_GPU.

At frame 1 the solid sphere selects a different face at (266,189). Frames
30 and 60 each differ at one silhouette pixel. The checker exposes further
differences at triangle edges. In an OpenGL primitive-ID capture before
the compact shader change, 456 of the 461 outliers at frame 5 belonged to
2×2 pixel groups spanning more than one triangle. Changing the set of
live fragment inputs changed which triangles shared derivatives on this
GPU. Keeping just diffuse and the transformed cube coordinate reduced
frame 5 to 10 outliers on both backends with the same index order.
Shifting the sample center by 1/256 pixel along either axis increased the
error. Keep the existing pixel-center convention.

In the anisotropic phase, the Wine captures contain 560 mixed face colors
at frame 90 and 681 at frame 120. Two samples can land on different faces.
Each sample still filters within its own face. The procedural check allows
a mixed pixel only during anisotropic filtering and only when distinct
face colors are visible within three pixels. The strict image comparison
still counts these pixels. Computing the two-tap footprint at the quad
center when it lies on the same face reduced the Metal checker counts
from 157 and 160 to 109 and 116.

Extending the Metal projection across faces, orienting the offset from the
first endpoint of the major axis and using the measured diagonal scale
reduced the checker counts to 51 and 71. Against `473d1b49`, 70 and 56
pixels now match, while 12 and 11 newly exceed the threshold. The first
four checkpoints are unchanged. Of the 122 remaining outliers at frames
90 and 120, 69 also differ in the solid scene and 53 occur only with the
checker. The latter include differences in intensity within a single face.

Of those 53 checker-only differences, 48 used the explicit tap path.
For 18 of the same-color pixels, even the nearest value in the range
between the two sampled mip contributions was outside the threshold.
Changing the blend weight alone cannot reproduce those pixels.
Checking the Metal sampling footprint along each face axis keeps native
filtering when both contributing mips fit. The remaining checker-only
counts are 22 at frame 90 and 28 at frame 120. The solid comparison has
the same outliers as before.

Keep these captures separate from native Windows measurements.

## Comparing a build

Build with `CKRE_BUILD_TOOLS=ON`, then run the scene-capture tool against a
staged render-engine directory:

```text
bin/ckre_scene_capture --render-engine-dir <staged RenderEngines> --rasterizer sdlgpu \
    --scene all --frames 5 --out tests/reference/frames/local \
    --compare tests/reference/frames/oracle
```

Per-scene thresholds are reported by `--list-scenes`; `--threshold` and
`--min-pass` override them. `frames/local/` is scratch output and must remain
untracked.

To refresh the capability header after an authorized baseline update, run:

```text
python tools/gen_caps_baseline_header.py tests/reference/caps-baseline.json \
    src/CKRasterizer/CKRasterizerLib/CKRasterizerCapsBaseline.generated.h
```
