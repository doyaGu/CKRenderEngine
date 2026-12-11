#ifndef CKGLRASTERIZER_H
#define CKGLRASTERIZER_H

#include "CKRasterizer.h"
#include <SDL3/SDL_video.h>

// The host keeps this context and its textures alive through CK teardown.
#define CKGL_CONTEXT_PROPERTY "CKRasterizer.OpenGL.context"
#define CKGL_TEXTURE_GUID CKGUID(0x612017cf, 0x45547d0e)

struct CKGLTextureImportData {
    SDL_GLContext Context;
    uint32_t Name;
    uint32_t Target;
};

inline CKBOOL CKGLImportTexture(CKRasterizerContext *context, const CKTextureDesc *desc,
                                SDL_GLContext owner, uint32_t name, uint32_t target,
                                CKDWORD *out)
{
    if (out)
        *out = 0;
    if (!context || !desc || !owner || !name || !out)
        return FALSE;
    CKGLTextureImportData data = {owner, name, target};
    CKTextureImportDesc source = {CKGL_TEXTURE_GUID, &data, sizeof(data)};
    return context->ImportTexture(desc, &source, out);
}

#ifdef CKGL_RASTERIZER_STATIC
void CKGLRasterizerGetInfo(CKRasterizerInfo *info);
#endif
#endif
