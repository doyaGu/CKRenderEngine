#pragma once

#include <SDL3/SDL.h>
#define SDL_OPENGL_1_FUNCTION_TYPEDEFS
#include <SDL3/SDL_opengl.h>

// Function addresses belong to the current context, including on Windows.
struct CKGLFunctions {
#define CKGL_REQUIRED(type, name) type name = nullptr;
#define CKGL_OPTIONAL CKGL_REQUIRED
#include "CKGLFunctions.def"
#undef CKGL_OPTIONAL
#undef CKGL_REQUIRED

    bool Load() {
#define CKGL_OPTIONAL(type, name) name = reinterpret_cast<type>(SDL_GL_GetProcAddress("gl" #name));
#define CKGL_REQUIRED(type, name) CKGL_OPTIONAL(type, name) \
        if (!name) return SDL_SetError("OpenGL entry point gl" #name " is missing");
#include "CKGLFunctions.def"
#undef CKGL_OPTIONAL
#undef CKGL_REQUIRED
        return true;
    }

    void Toggle(GLenum feature, bool enabled) const {
        if (enabled) Enable(feature);
        else Disable(feature);
    }
};
