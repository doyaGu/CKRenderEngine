#pragma once
#include "CKGLFunctions.h"

// Only borrowed contexts need a snapshot. A scene holds one snapshot across
// draws. Resource operations outside a scene acquire their own short scope.
struct CKGLState {
    static constexpr GLenum Features[] = {
        GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST,
        GL_DEPTH_CLAMP, GL_MULTISAMPLE, GL_SAMPLE_ALPHA_TO_COVERAGE, GL_DITHER,
        GL_FRAMEBUFFER_SRGB, GL_RASTERIZER_DISCARD, GL_PRIMITIVE_RESTART,
        GL_POLYGON_OFFSET_FILL, GL_SAMPLE_COVERAGE, GL_COLOR_LOGIC_OP,
        GL_SAMPLE_MASK, GL_TEXTURE_CUBE_MAP_SEAMLESS,
        GL_CLIP_DISTANCE0, GL_CLIP_DISTANCE1, GL_CLIP_DISTANCE2, GL_CLIP_DISTANCE3,
        GL_CLIP_DISTANCE4, GL_CLIP_DISTANCE5, GL_CLIP_DISTANCE6, GL_CLIP_DISTANCE7
    };
    static constexpr GLenum PixelStore[] = {
        GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS,
        GL_PACK_SWAP_BYTES, GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS,
        GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SWAP_BYTES, GL_UNPACK_IMAGE_HEIGHT, GL_UNPACK_SKIP_IMAGES
    };
    GLboolean enabled[sizeof(Features) / sizeof(GLenum)], color[4], depth;
    GLint pixel[sizeof(PixelStore) / sizeof(GLenum)];
    GLint program, vao, draw, read, renderbuffer, array, uniform, pack, unpack, active;
    GLint viewport[4], scissor[4], polygon[2], front, cull, provoking, depthFunc;
    GLint sourceRGB, destRGB, sourceAlpha, destAlpha, blendRGB, blendAlpha;
    GLfloat range[2];
    struct Stencil {
        GLint func, ref, mask, write, fail, zfail, pass;
    } stencil[2];
    struct Unit { GLint two, cube, volume, sampler; } units[16];
    struct Block { GLint name; GLint64 start, size; } blocks[14];

    void Save(const CKGLFunctions &gl);
    void Restore(const CKGLFunctions &gl) const;
    static void Prepare(const CKGLFunctions &gl);
};
