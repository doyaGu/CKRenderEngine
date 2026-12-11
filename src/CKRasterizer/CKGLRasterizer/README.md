# CKGLRasterizer

CKGLRasterizer implements the Virtools rasterizer interface using desktop
OpenGL 3.3 Core and GLSL 330. Use a 4.1 Core context on macOS. SDL3 provides
the window, context management and function addresses. The driver compiles
embedded shaders, so runtime installations need no shader tools.

## Host integration

Enable `CKRE_BUILD_GL_RASTERIZER`. Load the shared library from
`RenderEngines` or link `CKGLRasterizerStatic` and register
`CKGLRasterizerGetInfo`. Initialize SDL video and request the profile before
creating the window.

```cpp
SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#ifdef __APPLE__
SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
#else
SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
#endif
SDL_Window *window = SDL_CreateWindow("Scene", 1280, 720, SDL_WINDOW_OPENGL);
```

Check each call for failure. Pass the SDL window to the engine and select
the OpenGL driver. Create, render and release on the SDL main thread. Release
the rasterizer context before destroying the SDL window. Each context loads
its own function table and owns its native objects and shader cache.

To lend the renderer an existing GL context, set a pointer property on the
window before creating the rasterizer context.

```cpp
SDL_SetPointerProperty(SDL_GetWindowProperties(window),
                       CKGL_CONTEXT_PROPERTY, hostContext);
```

The host retains ownership. Keep the context alive until teardown. The
rasterizer restores host bindings and rendering state on leaving a scene,
presenting an overlay or completing a standalone resource operation. Keep
host GL commands outside those scopes.

Use `CKGLImportTexture` from [CKGLRasterizer.h](CKGLRasterizer.h) with the
owning context, texture name, GL target and a matching CK description.
Allocate all declared levels and faces before import. A compatible renderable
2D texture can be passed to `SetBackBufferTexture`. In that mode presentation
submits work and leaves composition and swapping to the host. Resize detaches
the back buffer. Release the CK handle before deleting the host texture.
Finish pending readback callbacks before freeing their user data. Shutdown
reports cancellation once per outstanding request, even if the GL context
cannot be rebound. During a callback, `BeginShutdown` and `DestroyContext`
return `FALSE` for that context. Retry after the callback returns.

## Runtime configuration

```ini
<CK2_3D>
    <OpenGL>
        Debug = 0
        ProgramCache = 1
    </OpenGL>
</CK2_3D>
```

Explicit entries override `CKRE_GL_DEBUG` and `CKRE_GL_PROGRAM_CACHE` in the
context's settings. The binary cache uses `CKGLCache` in the user directory
when the driver advertises binary formats. A change in the driver, shader
sources or shader ABI invalidates the key. Rejected binaries fall back to
source compilation.

## Shaders and verification

The `ckgl_shaders` build target uses Python 3.9+ to combine the shared
CKFFPLib shader expressions, constant layouts and sampler definitions with
GLSL sampling functions. The generated header stays in the build tree.
For offline validation run `python3 -B shaders/generate.py /tmp/CKGLShaders.h
--validate glslangValidator` from this directory. The validator is optional.

With tests enabled, run `ctest -j1 -R '^opengl_.*_pixel_tests$'` in the build
tree. For a visible window, run `opengl_ffp_pixel_tests --visible`. You can
combine `--visible` with `--interop` or `--readbacks` for focused checks.
Select `--rasterizer opengl` in `ckre_scene_capture` for strict GL selection.
Numeric `--driver N` selection also creates a GL window when the resolved
driver is OpenGL. The capture report includes the selected driver name.
