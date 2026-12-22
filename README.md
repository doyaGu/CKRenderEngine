# CKRenderEngine

CKRenderEngine implements the Virtools rendering layer: the
`CK2_3D` engine module, the public rasterizer library, a fixed-function
compatibility layer and two desktop rasterizers.

## Architecture

Both GPU rasterizers share the fixed-function implementation.

```text
CKSdlGpuRasterizer ─┐
                   ├─> CKFFPLib ─> CKRasterizerLib ─> CK2 / VxMath
CKGLRasterizer ────┘

CKNullRasterizer is implemented directly inside CKRasterizerLib.
```

- **CKRasterizerLib** owns the public `CKRasterizer` interface, common
  configuration and diagnostics, capability baselines, registration support,
  and the direct NULL implementation.
- **CKFFPLib** contains the shared CPU implementation for fixed-function state,
  validation, shader keys and constants, and vertex/index conversion. It does
  not own devices, native resources, submission, synchronization or presentation.
- **CKSdlGpuRasterizer** owns the complete concrete rasterizer context,
  including native resources, command submission, synchronization,
  presentation, shader packs and their offline build tools.
- **[CKGLRasterizer](src/CKRasterizer/CKGLRasterizer/README.md)** owns a desktop
  OpenGL context, GL objects, GLSL programs and asynchronous readbacks. SDL3
  supplies the window, context and entry points.

Enable either or both with `CKRE_BUILD_SDL_GPU_RASTERIZER` and
`CKRE_BUILD_GL_RASTERIZER`. With both disabled, NULL remains available.
Applications and scene captures can select `sdlgpu`, `opengl` or `null`.
The built-in drivers publish these stable keys in `VxDriverDesc::DriverName`.
Use `DriverDesc` for display and `Caps2D.Family` to identify the OpenGL family.
Runtime settings live in `src/CK2_3D.ini`.

Debug output, render counters, frame-cost sampling and log limits belong to each
`CKContext`. `CKSetRenderSettingsFile` selects its settings before creating render
contexts; `CKGetRenderDiagnostics` copies its counters. Read the snapshot on the
context's render thread or while rendering is idle. Contexts use separate default
log files; explicit `Debug.LogPath` values are opened for append. Unbound calls
keep their legacy fallback. Rasterizer providers borrow the engine's diagnostic
owner, so calls across module boundaries contribute to the same context. The
private rasterizer interface revision is `0x00090000`. Rebuild providers with
the renderer to include the backend identity in each driver descriptor.

Tests and reference provenance live in `tests/` and `tests/reference/`. The original `CKDX8Rasterizer.dll` is the visual oracle. The scene capture tool compares procedural scenes; GPU pixel gates require a real visible window for local acceptance.

## Widescreen compositions

The default context fits the 3D viewport to the camera. To fill the window
and preserve the authored interface, set these options before the first frame
on each new render context.

```cpp
render->ChangeCurrentRenderOptions(CK_RENDER_ADJUSTFOV | CK_RENDER_FIT2DTOCAMERA,
                                   CK_RENDER_USECAMERARATIO);
```

`CK_RENDER_ADJUSTFOV` preserves the vertical perspective field of view.
`CK_RENDER_FIT2DTOCAMERA` independently centers the largest rectangle with
the attached camera's aspect ratio (4:3 without a camera). Root homogeneous
entities and screen-relative 2D text use that layout. Child coordinates
remain relative to their parent. Absolute pixel coordinates, the camera
itself, and the window and viewport APIs retain their original meanings.

Use `Get2dRect()` for window-local layout or `Get2dRect(TRUE)` for
viewport-local layout. Include the rectangle's origin when converting
between pixels and normalized coordinates. Pass the original pointer
position to `Pick2D` so the layout offset is applied only once.

## Support scope

The instructions in this document describe CKRenderEngine's `sdl` branch. [NeMo2](https://github.com/doyaGu/NeMo2) builds and tests it on Windows, Linux, and macOS, including backend runtime gates for Direct3D 12, Vulkan and Metal.

The standalone `CMakePresets.json` currently provides Visual Studio 2022 presets for Windows x86 and x64 only. That narrower preset list does not limit the platform matrix supported by NeMo2.

## NeMo2 engine

```bash
git clone --recurse-submodules https://github.com/doyaGu/NeMo2.git
cd NeMo2
cmake --preset macos-arm64-runtime # choose the preset for your host
cmake --build --preset macos-arm64-runtime-stage-release
```

The staged renderer is installed under `build/<preset>/stage/RenderEngines/`.

## Standalone Windows presets

Run these commands from the CKRenderEngine repository root:

```powershell
cmake --preset renderengine-runtime-msvc-win32
cmake --build --preset renderengine-runtime-win32-release
```

Configure presets:

- `renderengine-runtime-msvc-win32`
- `renderengine-runtime-msvc-x64`
- `renderengine-static-msvc-win32`
- `renderengine-static-msvc-x64`
- `renderengine-tests-msvc-win32`
- `renderengine-tests-msvc-x64`

Build presets follow `renderengine-<mode>-<arch>-release`.

## Standalone manual build

A manual CMake build can be used on other CMake-supported hosts. From a NeMo2 `Source/RenderEngine` checkout, sibling CK2 and VxMath projects are discovered locally.

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCKRE_BUILD_TESTS=ON \
  -DCMAKE_PREFIX_PATH=/path/to/SDL3
cmake --build build
ctest --test-dir build --output-on-failure
```

Requirements include CMake 3.25+, SDL3 3.4.22+, a C++ toolchain, and CK2/VxMath from sibling projects, installed packages, or a configured Virtools SDK fallback. The SDL version requirement includes the Metal fence completion and ownership fixes needed to reuse GPU upload buffers safely.

OpenGL builds require Python 3.9+ to generate the GLSL 330 sources from
CKFFPLib. No external shader compiler is needed. For OpenGL testing, run
`ctest -j1 -R '^opengl_.*_pixel_tests$'` or use
`ckre_scene_capture --rasterizer opengl` with a desktop GL driver.

The SDL_gpu shader packs are checked in under
`src/CKRasterizer/CKSdlGpuRasterizer/shaders/generated/`; builds only verify
them. `shaders/compile_native_shaders.py` regenerates them with DXC, FXC and
SPIRV-Cross. Scene capture uses stb headers.

RenderEngine's standard `Runtime` installation owns configuration files, disabled
provider cleanup and runtime layout verification. This also applies to standalone
component installs and `cmake --install --prefix`. NeMo2's `stage`
invokes installation. Cleanup removes only known provider binaries inside an
isolated build prefix, including the retired `CKBgfxRasterizer`, preserves
configurations and other plugins, and refuses to modify stale binaries in
external prefixes. Use a fresh external prefix or remove the reported stale
plugin. `RasterizerInstallSelection` tests these rules.
Library naming is shared by cleanup and validation, including MinGW `lib*.dll`,
ELF `.so` and Mach-O `.dylib` names. Windows prefix comparisons ignore case while
preserving resolved-path containment checks.

## Versioning

CKRenderEngine is versioned independently. NeMo2 pins the renderer commit used by the engine.

## License

Apache License 2.0. See [LICENSE](LICENSE).
