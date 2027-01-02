#ifndef CKGLINTERNAL_H
#define CKGLINTERNAL_H

#include "CKGLFunctions.h"
#include "CKRasterizer.h"
#include "CKFFDrawTypes.h"
#include "CKFFShaderInterface.h"
#include "XArray.h"
#include "XClassArray.h"
#include "XNHashTable.h"

struct CKGLSampler {
    CKSamplerDesc Desc;
    GLuint Name;
};

struct CKGLShaderSource {
    const char *Prefix;
    const char *Body;
    CKGLShaderSource(const char *prefix = "", const char *body = "") : Prefix(prefix), Body(body) {}
};

struct CKGLTexture {
    GLuint Name = 0;
    GLenum Target = GL_TEXTURE_2D;
    GLenum Format = GL_RGBA8;
    int Width = 0;
    int Height = 0;
    int Depth = 1;
    int Levels = 1;
    bool Borrowed = false;
    bool GenerateMips = false;
    XClassArray<XArray<CKBYTE>> CubeBases{};
};

struct CKGLSurface {
    GLuint FBO = 0;
    GLuint Color = 0;
    GLuint Depth = 0;
    GLuint Multisample = 0;
    GLuint Resolve = 0;
    int Width = 0;
    int Height = 0;
    int Samples = 1;
    bool Owned = false;
    bool Dirty = false;

    GLuint ReadFBO() const { return Resolve ? Resolve : FBO; }
};

struct CKGLProgram {
    GLuint Name = 0;
    GLint Quantize = -1;
    GLint Scissor = -1;
    GLint Taps[16] = {};
    int AppliedTaps[16] = {};
    GLint CubeFilter[16] = {};
    GLint CubeLod[16] = {};
    GLint CubeBounds = -1;
    int CubeWidth = 0;
    int CubeHeight = 0;
    GLint ShadowBorder[16] = {};
    GLfloat AppliedShadowBorder[16][4] = {};

    struct CubeState {
        CK_FILTER_MODE Min;
        CK_FILTER_MODE Mag;
        CK_FILTER_MODE Mip;
        int Levels;
        float Bias;
        CKDWORD First;
        bool NativeFootprint;

        bool operator!=(const CubeState &other) const
        {
            return Min != other.Min || Mag != other.Mag || Mip != other.Mip || Levels != other.Levels ||
                   Bias != other.Bias || First != other.First || NativeFootprint != other.NativeFootprint;
        }
    } Cubes[16] = {};

    unsigned Blocks = 0;
    unsigned SamplerMask = 0;
};

struct CKGLVertexArray {
    GLuint Name = 0;
    GLuint VertexBuffer = 0;
    GLuint IndexBuffer = 0;
    size_t Offset = 0;
    CKVertexElementDesc Elements[20] = {};
    CKVertexLayoutDesc Layout = {};
};

struct CKGLUploadStream {
    GLuint Name = 0;
    size_t Capacity = 0;
    size_t Used = 0;
};

struct CKGLUploadPage {
    CKGLUploadStream Vertices;
    CKGLUploadStream Indices;
    CKGLUploadStream Constants;
    CKBYTE *MappedConstants = nullptr;
    GLsync Fence = nullptr;
    CKQWORD Submission = 0;
};

struct CKGLReadback {
    GLuint Buffer = 0;
    GLsync Fence = nullptr;
    CKRECT Rect = {};
    bool Cropped = false;
    CKReadbackCallback Callback;
    void *User;
};

struct CKGLBindings {
    GLuint Program = 0;
    GLuint VAO = 0;
    GLuint Framebuffer = 0;
    GLuint Textures[16] = {};
    GLuint Samplers[16] = {};
    CKQWORD Revisions[CKRST_BLOCK_COUNT] = {};
    unsigned ValidBlocks = 0;
    CKFFPipelineState Pipeline;
    bool ValidPipeline = false;
    float MinDepth = -1.f;
    float MaxDepth = -1.f;
    int Clips = -1;
};

#endif // CKGLINTERNAL_H
