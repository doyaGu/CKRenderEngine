#include "CKGLRasterizerContext.h"
#include "CKFFImage.h"
#include "CKFFTextureData.h"
#include <algorithm>
#include <cstring>

namespace {
GLenum Address(CK_ADDRESS_MODE mode)
{
    switch (mode) {
    case CKRST_ADDRESS_CLAMP: return GL_CLAMP_TO_EDGE;
    case CKRST_ADDRESS_BORDER: return GL_CLAMP_TO_BORDER;
    case CKRST_ADDRESS_MIRROR: return GL_MIRRORED_REPEAT;
    default: return GL_REPEAT;
    }
}

int BlockSize(GLenum format)
{
    switch (format) {
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT: return 8;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT: return 16;
    default: return 0;
    }
}

GLenum FaceTarget(GLenum target, int layer)
{
    return target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer : target;
}
}

GLuint CKGLRasterizerContext::Sampler(const CKSamplerDesc &d)
{
    for (auto &[desc, name] : samplers)
        if (!std::memcmp(&desc, &d, sizeof(d))) return name;
    GLuint name;
    gl.GenSamplers(1, &name);
    const bool linear = d.MinFilter != CKRST_FILTER_NEAREST;
    GLenum filter = linear ? GL_LINEAR : GL_NEAREST;
    if (d.MipFilter == CKRST_FILTER_NEAREST || d.MipFilter == CKRST_FILTER_MIPNEAREST)
        filter = linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else if (d.MipFilter != CKRST_FILTER_NONE)
        filter = linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    gl.SamplerParameteri(name, GL_TEXTURE_MIN_FILTER, filter);
    gl.SamplerParameteri(name, GL_TEXTURE_MAG_FILTER, d.MagFilter == CKRST_FILTER_NEAREST ? GL_NEAREST : GL_LINEAR);
    gl.SamplerParameteri(name, GL_TEXTURE_WRAP_S, Address(d.AddressU));
    gl.SamplerParameteri(name, GL_TEXTURE_WRAP_T, Address(d.AddressV));
    gl.SamplerParameteri(name, GL_TEXTURE_WRAP_R, Address(d.AddressW));
    gl.SamplerParameterf(name, GL_TEXTURE_LOD_BIAS, d.MipLodBias);
    gl.SamplerParameterf(name, GL_TEXTURE_MIN_LOD, float(d.MinMipLevel));
    if (anisotropy > 1 && !d.ShaderAnisotropy && d.MinFilter == CKRST_FILTER_ANISOTROPIC)
        gl.SamplerParameterf(name, GL_TEXTURE_MAX_ANISOTROPY_EXT,
                             d.MaxAnisotropy ? std::min(int(d.MaxAnisotropy), anisotropy) : anisotropy);
    const CKDWORD c = d.BorderColor;
    const GLfloat border[] = {((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f,
                              (c & 255) / 255.f, (c >> 24) / 255.f};
    gl.SamplerParameterfv(name, GL_TEXTURE_BORDER_COLOR, border);
    if (d.CompareFunc) {
        static constexpr GLenum funcs[] = {GL_ALWAYS, GL_LESS, GL_LEQUAL, GL_EQUAL, GL_GEQUAL,
                                           GL_GREATER, GL_NOTEQUAL, GL_NEVER, GL_ALWAYS};
        gl.SamplerParameteri(name, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        gl.SamplerParameteri(name, GL_TEXTURE_COMPARE_FUNC, funcs[d.CompareFunc]);
    }
    samplers.emplace_back(d, name);
    return name;
}

void CKGLRasterizerContext::ApplyTextures(Program &program, const CKFFTextureBindingSet &set)
{
    const auto layout = set.SamplerLayoutPlan.Layout;
    const int cube = CKFFSamplerTypeSlotBase(CKFF_SAMPLER_CUBE, layout);
    const int volume = CKFFSamplerTypeSlotBase(CKFF_SAMPLER_VOLUME, layout);
    for (int i = 0; i < 16; ++i) {
        if (!(program.samplerMask & (1u << i))) continue;
        const auto &slot = set.NativeBindings[i];
        // A statically referenced sampler must have a complete texture of
        // its declared type even if the current material skips that stage.
        const auto it = (set.NativeSlotMask & (1u << i)) ? textures.find(slot.Texture) : textures.end();
        const bool active = it != textures.end() && it->second.name != Current().color;
        const auto &t = active ? it->second : padding[i < cube ? 0 : i < volume ? 1 : 2];
        if (t.name != bound.textures[i]) {
            gl.ActiveTexture(GL_TEXTURE0 + i);
            gl.BindTexture(t.target, t.name);
            bound.textures[i] = t.name;
        }
        int taps = slot.Sampler.ShaderAnisotropy ? std::min(16, int(slot.Sampler.MaxAnisotropy)) : 0;
        if (taps != program.appliedTaps[i]) {
            gl.Uniform1i(program.taps[i], taps);
            program.appliedTaps[i] = taps;
        }
        auto desc = slot.Sampler;
        if (active && t.target == GL_TEXTURE_CUBE_MAP) {
            // Only use native filtering when the sampler represents the entire
            // requested footprint. Keep exact point taps for shader overrides.
            const bool nativeFootprint = t.levels > 1 && !(t.width & (t.width - 1)) &&
                !desc.MinMipLevel && !desc.MipLodBias && desc.MipFilter != CKRST_FILTER_NONE &&
                ((desc.MinFilter == CKRST_FILTER_ANISOTROPIC && desc.MagFilter == CKRST_FILTER_LINEAR &&
                  desc.MipFilter == CKRST_FILTER_ANISOTROPIC && taps > 1 && taps <= anisotropy) ||
                 (desc.MinFilter != CKRST_FILTER_ANISOTROPIC && desc.MagFilter != CKRST_FILTER_ANISOTROPIC));
            Program::CubeState state{desc.MinFilter, desc.MagFilter, desc.MipFilter,
                                     t.levels, desc.MipLodBias, desc.MinMipLevel, nativeFootprint};
            if (program.cubes[i] != state) {
                gl.Uniform4f(program.cubeFilter[i], state.min, state.mag, state.mip, state.levels - 1);
                gl.Uniform4f(program.cubeLod[i], state.bias, state.first, state.nativeFootprint, 0);
                program.cubes[i] = state;
            }
            if (nativeFootprint) {
                desc.AddressU = desc.AddressV = desc.AddressW = CKRST_ADDRESS_CLAMP;
                desc.ShaderAnisotropy = 0;
            } else {
                desc.MinFilter = desc.MagFilter = CKRST_FILTER_NEAREST;
                desc.MipFilter = CKRST_FILTER_LINEAR;
                desc.MipLodBias = 0;
                desc.MinMipLevel = 0;
            }
        }
        // A host texture may leave MAX_LEVEL at its GL default of 1000.
        // Sampling a single-level import must not require a full mip chain.
        if (active && t.levels == 1)
            desc.MipFilter = CKRST_FILTER_NONE;
        if (program.shadowBorder[i] >= 0) {
            std::array<GLfloat, 4> border = {};
            if (active && t.levels == 1 && desc.CompareFunc &&
                desc.MinFilter == desc.MagFilter &&
                (desc.MinFilter == CKRST_FILTER_LINEAR || desc.MinFilter == CKRST_FILTER_NEAREST)) {
                border = {float(desc.AddressU == CKRST_ADDRESS_BORDER),
                          float(desc.AddressV == CKRST_ADDRESS_BORDER),
                          float(desc.MinFilter == CKRST_FILTER_LINEAR),
                          float((desc.BorderColor >> 16) & 255) / 255.f};
                if (border[0] == 0.f && border[1] == 0.f)
                    border = {};
            }
            if (border != program.appliedShadowBorder[i]) {
                gl.Uniform4f(program.shadowBorder[i], border[0], border[1], border[2], border[3]);
                program.appliedShadowBorder[i] = border;
            }
        }
        GLuint sampler = active ? Sampler(desc) : neutralSampler;
        if (sampler != bound.samplers[i]) {
            gl.BindSampler(i, sampler);
            bound.samplers[i] = sampler;
        }
    }
}

CKBOOL CKGLRasterizerContext::CreateTexture(const CKTextureDesc *desc, CKDWORD *out)
{
    return StoreTexture(desc, nullptr, out);
}

CKBOOL CKGLRasterizerContext::ImportTexture(const CKTextureDesc *desc, const CKTextureImportDesc *source, CKDWORD *out)
{
    if (out) *out = 0;
    if (!source || source->Type != CKGL_TEXTURE_GUID || !source->Data ||
        source->DataSize != sizeof(CKGLTextureImportData)) return FALSE;
    return StoreTexture(desc, static_cast<const CKGLTextureImportData *>(source->Data), out);
}

bool CKGLRasterizerContext::StoreTexture(const CKTextureDesc *desc, const CKGLTextureImportData *external, CKDWORD *out)
{
    if (out) *out = 0;
    Access access(*this);
    if (!access || !desc || !out) return false;
    CKTextureDesc data = *desc;
    data.Flags |= CKRST_TEXTURE_VALID;
    if (!data.Depth) data.Depth = 1;
    if (!data.MipMapCount) data.MipMapCount = 1;
    Texture t;
    const bool cube = data.Flags & CKRST_TEXTURE_CUBEMAP;
    const bool volume = data.Flags & CKRST_TEXTURE_VOLUMEMAP;
    const bool depth = data.Flags & CKRST_TEXTURE_DEPTHSTENCIL;
    const bool render = data.Flags & CKRST_TEXTURE_RENDERTARGET;
    const unsigned samples = CKRSTTextureMSAASamples(data.Flags);
    const auto pixel = VxImageDesc2PixelFormat(data.Format);
    t.target = cube ? GL_TEXTURE_CUBE_MAP : volume ? GL_TEXTURE_3D : GL_TEXTURE_2D;
    t.width = data.Format.Width;
    t.height = data.Format.Height;
    t.depth = volume ? int(data.Depth) : 1;
    t.generate = data.MipMapCount == CKRST_MIPMAP_GENERATE;
    t.borrowed = external != nullptr;
    int limit = cube ? maxCube : volume ? maxVolume : int(caps.MaxTextureSize);
    if (t.width <= 0 || t.height <= 0 || t.width > limit || t.height > limit ||
        t.depth <= 0 || t.depth > limit || (cube && (volume || t.width != t.height)) ||
        (depth && (cube || volume || t.generate)) || (!depth && pixel == UNKNOWN_PF) ||
        (!volume && data.Depth != 1) || (render && (t.width > maxTarget || t.height > maxTarget)) ||
        !SupportsSamples(samples) || (data.Flags & CKRST_TEXTURE_MSAA_MASK) != CKRSTTextureMSAAFlag(samples) ||
        (samples > 1 && (external || cube || volume || !render || depth))) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return false;
    }
    int levels = 1;
    for (int extent = std::max({t.width, t.height, t.depth}); extent > 1; extent >>= 1) ++levels;
    if (!t.generate && data.MipMapCount > unsigned(levels)) return false;
    t.levels = t.generate ? levels : int(data.MipMapCount);
    if (depth) t.format = GL_DEPTH_COMPONENT24;
    else if (pixel == _16_V8U8) t.format = GL_RG8_SNORM;
    else if (pixel == _32_V16U16) t.format = GL_RG16_SNORM;
    else if (s3tc && !t.generate && !volume && !render) {
        if (pixel == _DXT1) t.format = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
        if (pixel == _DXT3) t.format = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
        if (pixel == _DXT5) t.format = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    }
    if (external) {
        if (external->Context != context || external->Target != t.target ||
            !gl.IsTexture(external->Name)) return false;
        t.name = external->Name;
    } else gl.GenTextures(1, &t.name);
    gl.ActiveTexture(GL_TEXTURE0);
    bound.textures[0] = 0;
    gl.BindTexture(t.target, t.name);
    if (external) {
        if (!Check("bind external texture")) return false;
        GLint base = 0, last = 0;
        gl.GetTexParameteriv(t.target, GL_TEXTURE_BASE_LEVEL, &base);
        gl.GetTexParameteriv(t.target, GL_TEXTURE_MAX_LEVEL, &last);
        if (base || last < t.levels - 1) return false;
        // A partial chain needs an explicit limit on the host object. We
        // cannot mutate that limit, even for a single draw.
        if (t.levels > 1 && t.levels < levels && last != t.levels - 1) return false;
    } else gl.TexParameteri(t.target, GL_TEXTURE_MAX_LEVEL, t.levels - 1);
    for (int level = 0; level < t.levels; ++level) {
        int w = std::max(1, t.width >> level), h = std::max(1, t.height >> level);
        int layers = std::max(1, t.depth >> level);
        for (int face = 0; face < (cube ? 6 : 1); ++face) {
            GLenum side = FaceTarget(t.target, face);
    bool generated = false;
            if (external) {
                auto query = [&](GLenum field) {
                    GLint value = 0;
                    gl.GetTexLevelParameteriv(side, level, field, &value);
                    return value;
                };
                if (query(GL_TEXTURE_WIDTH) != w || query(GL_TEXTURE_HEIGHT) != h ||
                    query(GL_TEXTURE_INTERNAL_FORMAT) != int(t.format) ||
                    (volume && query(GL_TEXTURE_DEPTH) != layers)) return false;
            } else if (volume) {
                gl.TexImage3D(side, level, t.format, w, h, layers, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            } else if (int block = BlockSize(t.format)) {
                gl.CompressedTexImage2D(side, level, t.format, w, h, 0, ((w+3)/4)*((h+3)/4)*block, nullptr);
            } else {
                gl.TexImage2D(side, level, t.format, w, h, 0, depth ? GL_DEPTH_COMPONENT : GL_RGBA,
                              GL_UNSIGNED_BYTE, nullptr);
            }
        }
    }
    CKDWORD handle = Allocate();
    if (!Check("allocate texture") || !handle || !m_PublicResources.InsertTexture(handle, data)) {
        if (!external) gl.DeleteTextures(1, &t.name);
        return false;
    }
    textures.emplace(handle, t);
    *out = handle;
    return true;
}

void CKGLRasterizerContext::GenerateMips(Texture &t)
{
    if (!t.generate || t.levels <= 1) return;
    // GPU writes and copies invalidate the CPU upload history.
    t.cubeBases.clear();
    gl.ActiveTexture(GL_TEXTURE0);
    bound.textures[0] = 0;
    gl.BindTexture(t.target, t.name);
    gl.GenerateMipmap(t.target);
}

CKBOOL CKGLRasterizerContext::LoadTexture(CKDWORD handle, const VxImageDescEx &image, int mip,
                                         CKRST_CUBEFACE face, const CKRECT *region)
{
    Access access(*this);
    if (!access) return FALSE;
    auto it = textures.find(handle);
    if (it == textures.end()) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    Texture &t = it->second;
    if (m_BackBufferTexture && t.name == native.color) {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    if (!image.Image || mip < 0 || mip >= t.levels || (mip && t.generate)) return FALSE;
    const int width = std::max(1, t.width >> mip), height = std::max(1, t.height >> mip);
    const int w = image.Width, h = image.Height;
    CKRECT r = region ? *region : CKFFMakeRect(w, h);
    const int layers = t.target == GL_TEXTURE_CUBE_MAP ? 6 : std::max(1, t.depth >> mip);
    if (unsigned(face) >= unsigned(layers) || !CKFFValidateRect(&r, width, height) ||
        r.right - r.left != w || r.bottom - r.top != h || size_t(w)*h > INT_MAX/4) return FALSE;
    const auto src = VxImageDesc2PixelFormat(image);
    const auto dst = VxImageDesc2PixelFormat(m_PublicResources.FindTexture(handle)->Format);
    GLenum side = FaceTarget(t.target, face);
    bool generated = false;
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(t.target, t.name);
    bound.textures[0] = 0;
    if (int block = BlockSize(t.format)) {
        int bytes = ((w+3)/4)*((h+3)/4)*block;
        if (src != dst || r.left % 4 || r.top % 4 || (w%4 && r.right != width) ||
            (h%4 && r.bottom != height) || (image.TotalImageSize > 0 && image.TotalImageSize < bytes)) return FALSE;
        gl.CompressedTexSubImage2D(side, mip, r.left, r.top, w, h, t.format, bytes, image.Image);
    } else {
        GLenum format = GL_BGRA, type = GL_UNSIGNED_BYTE;
        XArray<CKBYTE> pixels;
        if (src == _DXT1 || src == _DXT2 || src == _DXT3 || src == _DXT4 || src == _DXT5) {
            if (!CKFFDecodeDXT(image, pixels)) return FALSE;
        } else {
            const int row = w * (image.BitsPerPixel / 8);
            const ptrdiff_t pitch = image.BytesPerLine ? image.BytesPerLine : row;
            if (!row || (pitch < row && pitch > -row)) return FALSE;
            if (dst == _16_V8U8 || dst == _32_V16U16 || t.format == GL_DEPTH_COMPONENT24) {
                if (t.format == GL_DEPTH_COMPONENT24) {
                    if (image.BitsPerPixel != 32) return FALSE;
                    format = GL_DEPTH_COMPONENT;
                    type = GL_UNSIGNED_INT;
                } else {
                    if (src != dst) return FALSE;
                    format = GL_RG;
                    type = dst == _16_V8U8 ? GL_BYTE : GL_SHORT;
                }
                pixels.Resize(row*h);
                for (int y = 0; y < h; ++y)
                    std::memcpy(pixels.Begin() + y*row, image.Image + y*pitch, row);
            } else if (src == _16_L6V5U5 || src == _32_X8L8V8U8) {
                if (src != dst) return FALSE;
                format = GL_RGBA;
                CKFFUnpackBump(image, pitch, pixels);
            } else {
                VxImageDescEx input = image, output;
                input.BytesPerLine = int(pitch);
                pixels.Resize(w*h*4);
                VxPixelFormat2ImageDesc(_32_ARGB8888, output);
                output.Width = w;
                output.Height = h;
                output.BytesPerLine = w*4;
                output.Image = pixels.Begin();
                VxDoBlit(input, output);
            }
        }
        if (side == GL_TEXTURE_3D)
            gl.TexSubImage3D(side, mip, r.left, r.top, face, w, h, 1, format, type, pixels.Begin());
        else gl.TexSubImage2D(side, mip, r.left, r.top, w, h, format, type, pixels.Begin());
        if (t.target == GL_TEXTURE_CUBE_MAP && t.generate && t.levels > 1 && !t.borrowed &&
            (dst == _32_ARGB8888 || dst == _32_ABGR8888) && !(width & (width - 1))) {
            // Keep the base for later patches. Never rebuild a GPU-written
            // face from a partial upload without a complete CPU copy.
            if (t.cubeBases.empty()) t.cubeBases.resize(6);
            auto &base = t.cubeBases[face];
            if (w == width && h == height)
                base.Swap(pixels);
            else if (base.Size())
                for (int y = 0; y < h; ++y)
                    std::memcpy(base.Begin() + ((y + r.top) * width + r.left) * 4,
                                pixels.Begin() + y * w * 4, w * 4);
            if (base.Size())
                generated = CKFFGenerateCubeMips(base, width, t.levels,
                    [&](int level, int extent, const XArray<CKBYTE> &data) {
                        gl.TexSubImage2D(side, level, 0, 0, extent, extent, format, type, data.Begin());
                        return true;
                    });
        }
    }
    if (!generated) GenerateMips(t);
    if (!Check("upload texture")) return FALSE;
    ++m_FrameTextureUploads;
    return TRUE;
}
