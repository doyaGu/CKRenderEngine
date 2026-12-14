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

inline CKBOOL CKGLImportTexture(CKRasterizerContext *Context,
                                const CKTextureDesc *Desc,
                                SDL_GLContext Owner,
                                uint32_t Name,
                                uint32_t Target,
                                CKDWORD *OutTexture)
{
    if (OutTexture)
        *OutTexture = 0;
    if (!Context || !Desc || !Owner || !Name || !OutTexture)
        return FALSE;
    CKGLTextureImportData data = {Owner, Name, Target};
    CKTextureImportDesc importDesc = {CKGL_TEXTURE_GUID, &data, sizeof(data)};
    return Context->ImportTexture(Desc, &importDesc, OutTexture);
}

#if defined(CKGL_RASTERIZER_STATIC)
void CKGLRasterizerGetInfo(CKRasterizerInfo *Info);
#endif
#endif
