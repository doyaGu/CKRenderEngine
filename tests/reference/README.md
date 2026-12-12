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
