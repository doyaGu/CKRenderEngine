#ifndef CKGLFUNCTIONS_H
#define CKGLFUNCTIONS_H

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

    bool Load()
    {
#define CKGL_OPTIONAL(type, name) name = reinterpret_cast<type>(SDL_GL_GetProcAddress("gl" #name));
#define CKGL_REQUIRED(type, name)                                                                          \
    CKGL_OPTIONAL(type, name)                                                                              \
    if (!name)                                                                                             \
        return SDL_SetError("OpenGL entry point gl" #name " is missing");
#include "CKGLFunctions.def"
#undef CKGL_OPTIONAL
#undef CKGL_REQUIRED
        // Proc addresses alone do not establish extension support.
        GLint major = 0;
        GetIntegerv(GL_MAJOR_VERSION, &major);
        if (major < 4) {
            BlendFuncSeparatei = nullptr;
            BlendEquationSeparatei = nullptr;
            if (!SDL_GL_ExtensionSupported("GL_ARB_draw_buffers_blend"))
                return true;
            BlendFuncSeparatei = reinterpret_cast<PFNGLBLENDFUNCSEPARATEIPROC>(
                SDL_GL_GetProcAddress("glBlendFuncSeparateiARB"));
            BlendEquationSeparatei = reinterpret_cast<PFNGLBLENDEQUATIONSEPARATEIPROC>(
                SDL_GL_GetProcAddress("glBlendEquationSeparateiARB"));
        }
        if (!BlendFuncSeparatei || !BlendEquationSeparatei)
            return SDL_SetError("Missing indexed OpenGL blend functions");
        return true;
    }

    // CK draws to attachment zero only. On basic 3.3 the blend factors
    // and equations are shared, while masks and enables are always indexed.
    void SetBlendEnabled(bool enabled) const
    {
        if (enabled)
            Enablei(GL_BLEND, 0);
        else
            Disablei(GL_BLEND, 0);
    }

    void SetBlendFactors(GLenum src, GLenum dst, GLenum srcAlpha, GLenum dstAlpha) const
    {
        if (BlendFuncSeparatei)
            BlendFuncSeparatei(0, src, dst, srcAlpha, dstAlpha);
        else
            BlendFuncSeparate(src, dst, srcAlpha, dstAlpha);
    }

    void SetBlendEquations(GLenum rgb, GLenum alpha) const
    {
        if (BlendEquationSeparatei)
            BlendEquationSeparatei(0, rgb, alpha);
        else
            BlendEquationSeparate(rgb, alpha);
    }

    void Toggle(GLenum feature, bool enabled) const
    {
        if (enabled)
            Enable(feature);
        else
            Disable(feature);
    }
};

#endif // CKGLFUNCTIONS_H
