#include "CKGLRasterizerContext.h"
#include "CKFFImage.h"
#include "CKFFTextureData.h"
#include "XUtil.h"

#include <cstring>

static GLenum Address(CK_ADDRESS_MODE mode)
{
    switch (mode) {
    case CKRST_ADDRESS_CLAMP:
        return GL_CLAMP_TO_EDGE;
    case CKRST_ADDRESS_BORDER:
        return GL_CLAMP_TO_BORDER;
    case CKRST_ADDRESS_MIRROR:
        return GL_MIRRORED_REPEAT;
    default:
        return GL_REPEAT;
    }
}

static int BlockSize(GLenum format)
{
    switch (format) {
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
        return 8;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
        return 16;
    default:
        return 0;
    }
}

static GLenum FaceTarget(GLenum target, int layer)
{
    return target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer : target;
}

GLuint CKGLRasterizerContext::Sampler(const CKSamplerDesc &desc)
{
    for (int i = 0; i < m_Samplers.Size(); ++i)
        if (!std::memcmp(&m_Samplers[i].Desc, &desc, sizeof(desc)))
            return m_Samplers[i].Name;
    GLuint name;
    m_GL.GenSamplers(1, &name);
    const bool linear = desc.MinFilter != CKRST_FILTER_NEAREST;
    GLenum filter = linear ? GL_LINEAR : GL_NEAREST;
    if (desc.MipFilter == CKRST_FILTER_NEAREST || desc.MipFilter == CKRST_FILTER_MIPNEAREST)
        filter = linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else if (desc.MipFilter != CKRST_FILTER_NONE)
        filter = linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    m_GL.SamplerParameteri(name, GL_TEXTURE_MIN_FILTER, filter);
    m_GL.SamplerParameteri(name, GL_TEXTURE_MAG_FILTER,
                           desc.MagFilter == CKRST_FILTER_NEAREST ? GL_NEAREST : GL_LINEAR);
    m_GL.SamplerParameteri(name, GL_TEXTURE_WRAP_S, Address(desc.AddressU));
    m_GL.SamplerParameteri(name, GL_TEXTURE_WRAP_T, Address(desc.AddressV));
    m_GL.SamplerParameteri(name, GL_TEXTURE_WRAP_R, Address(desc.AddressW));
    m_GL.SamplerParameterf(name, GL_TEXTURE_LOD_BIAS, desc.MipLodBias);
    m_GL.SamplerParameterf(name, GL_TEXTURE_MIN_LOD, float(desc.MinMipLevel));
    if (m_MaxAnisotropy > 1 && !desc.ShaderAnisotropy && desc.MinFilter == CKRST_FILTER_ANISOTROPIC) {
        const int anisotropy =
            desc.MaxAnisotropy ? XMin(int(desc.MaxAnisotropy), m_MaxAnisotropy) : m_MaxAnisotropy;
        m_GL.SamplerParameterf(name, GL_TEXTURE_MAX_ANISOTROPY_EXT, float(anisotropy));
    }
    const CKDWORD color = desc.BorderColor;
    const GLfloat border[] = {((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f,
                              (color & 255) / 255.f, (color >> 24) / 255.f};
    m_GL.SamplerParameterfv(name, GL_TEXTURE_BORDER_COLOR, border);
    if (desc.CompareFunc) {
        static constexpr GLenum funcs[] = {GL_ALWAYS,  GL_LESS,     GL_LEQUAL, GL_EQUAL, GL_GEQUAL,
                                           GL_GREATER, GL_NOTEQUAL, GL_NEVER,  GL_ALWAYS};
        m_GL.SamplerParameteri(name, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        m_GL.SamplerParameteri(name, GL_TEXTURE_COMPARE_FUNC, funcs[desc.CompareFunc]);
    }
    m_Samplers.PushBack({desc, name});
    return name;
}

void CKGLRasterizerContext::ApplyTextures(CKGLProgram &program, const CKFFTextureBindingSet &set)
{
    const auto layout = set.SamplerLayoutPlan.Layout;
    const int cube = CKFFSamplerTypeSlotBase(CKFF_SAMPLER_CUBE, layout);
    const int volume = CKFFSamplerTypeSlotBase(CKFF_SAMPLER_VOLUME, layout);
    for (int i = 0; i < 16; ++i) {
        if (!(program.SamplerMask & (1u << i)))
            continue;
        const auto &slot = set.NativeBindings[i];
        // A statically referenced sampler must have a complete texture of
        // its declared type even if the current material skips that stage.
        const auto *bound = (set.NativeSlotMask & (1u << i)) ? m_Textures.FindPtr(slot.Texture) : nullptr;
        const bool active = bound && bound->Name != CurrentSurface().Color;
        const auto &texture = active ? *bound : m_Padding[i < cube ? 0 : i < volume ? 1 : 2];
        if (texture.Name != m_Bound.Textures[i]) {
            m_GL.ActiveTexture(GL_TEXTURE0 + i);
            m_GL.BindTexture(texture.Target, texture.Name);
            m_Bound.Textures[i] = texture.Name;
        }
        int taps = slot.Sampler.ShaderAnisotropy ? XMin(16, int(slot.Sampler.MaxAnisotropy)) : 0;
        if (taps != program.AppliedTaps[i]) {
            m_GL.Uniform1i(program.Taps[i], taps);
            program.AppliedTaps[i] = taps;
        }
        auto desc = slot.Sampler;
        if (active && texture.Target == GL_TEXTURE_CUBE_MAP) {
            const auto &surface = CurrentSurface();
            if (program.CubeWidth != surface.Width || program.CubeHeight != surface.Height) {
                m_GL.Uniform4f(program.CubeBounds, 0, 0, float(surface.Width), float(surface.Height));
                program.CubeWidth = surface.Width;
                program.CubeHeight = surface.Height;
            }
            // Only use native filtering when the sampler represents the entire
            // requested footprint. Keep exact point taps for shader overrides.
            const bool nativeFootprint =
                texture.Levels > 1 && !(texture.Width & (texture.Width - 1)) && !desc.MinMipLevel &&
                !desc.MipLodBias && desc.MipFilter != CKRST_FILTER_NONE &&
                ((desc.MinFilter == CKRST_FILTER_ANISOTROPIC && desc.MagFilter == CKRST_FILTER_LINEAR &&
                  desc.MipFilter == CKRST_FILTER_ANISOTROPIC && taps > 1 && taps <= m_MaxAnisotropy) ||
                 (desc.MinFilter != CKRST_FILTER_ANISOTROPIC &&
                  desc.MagFilter != CKRST_FILTER_ANISOTROPIC));
            CKGLProgram::CubeState state{desc.MinFilter,  desc.MagFilter,   desc.MipFilter, texture.Levels,
                                         desc.MipLodBias, desc.MinMipLevel, nativeFootprint};
            if (program.Cubes[i] != state) {
                m_GL.Uniform4f(program.CubeFilter[i], float(state.Min), float(state.Mag), float(state.Mip),
                               float(state.Levels - 1));
                m_GL.Uniform4f(program.CubeLod[i], state.Bias, float(state.First),
                               float(state.NativeFootprint), 0.f);
                program.Cubes[i] = state;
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
        if (active && texture.Levels == 1)
            desc.MipFilter = CKRST_FILTER_NONE;
        if (program.ShadowBorder[i] >= 0) {
            GLfloat border[4] = {};
            if (active && texture.Levels == 1 && desc.CompareFunc && desc.MinFilter == desc.MagFilter &&
                (desc.MinFilter == CKRST_FILTER_LINEAR || desc.MinFilter == CKRST_FILTER_NEAREST)) {
                border[0] = float(desc.AddressU == CKRST_ADDRESS_BORDER);
                border[1] = float(desc.AddressV == CKRST_ADDRESS_BORDER);
                if (border[0] || border[1]) {
                    border[2] = float(desc.MinFilter == CKRST_FILTER_LINEAR);
                    border[3] = float((desc.BorderColor >> 16) & 255) / 255.f;
                }
            }
            if (std::memcmp(border, program.AppliedShadowBorder[i], sizeof(border))) {
                m_GL.Uniform4f(program.ShadowBorder[i], border[0], border[1], border[2], border[3]);
                std::memcpy(program.AppliedShadowBorder[i], border, sizeof(border));
            }
        }
        GLuint sampler = active ? Sampler(desc) : m_NeutralSampler;
        if (sampler != m_Bound.Samplers[i]) {
            m_GL.BindSampler(i, sampler);
            m_Bound.Samplers[i] = sampler;
        }
    }
}

CKBOOL CKGLRasterizerContext::CreateTexture(const CKTextureDesc *desc, CKDWORD *out)
{
    return StoreTexture(desc, nullptr, out);
}

CKBOOL CKGLRasterizerContext::ImportTexture(const CKTextureDesc *desc, const CKTextureImportDesc *source,
                                            CKDWORD *out)
{
    if (out)
        *out = 0;
    if (!source || source->Type != CKGL_TEXTURE_GUID || !source->Data ||
        source->DataSize != sizeof(CKGLTextureImportData))
        return FALSE;
    return StoreTexture(desc, static_cast<const CKGLTextureImportData *>(source->Data), out);
}

bool CKGLRasterizerContext::StoreTexture(const CKTextureDesc *desc, const CKGLTextureImportData *external,
                                         CKDWORD *out)
{
    if (out)
        *out = 0;
    Access access(*this);
    if (!access || !desc || !out)
        return false;
    CKTextureDesc data = *desc;
    data.Flags |= CKRST_TEXTURE_VALID;
    if (!data.Depth)
        data.Depth = 1;
    if (!data.MipMapCount)
        data.MipMapCount = 1;
    CKGLTexture texture;
    const bool cube = data.Flags & CKRST_TEXTURE_CUBEMAP;
    const bool volume = data.Flags & CKRST_TEXTURE_VOLUMEMAP;
    const bool depth = data.Flags & CKRST_TEXTURE_DEPTHSTENCIL;
    const bool render = data.Flags & CKRST_TEXTURE_RENDERTARGET;
    const unsigned samples = CKRSTTextureMSAASamples(data.Flags);
    const auto pixel = VxImageDesc2PixelFormat(data.Format);
    texture.Target = cube ? GL_TEXTURE_CUBE_MAP : volume ? GL_TEXTURE_3D : GL_TEXTURE_2D;
    texture.Width = data.Format.Width;
    texture.Height = data.Format.Height;
    texture.Depth = volume ? int(data.Depth) : 1;
    texture.GenerateMips = data.MipMapCount == CKRST_MIPMAP_GENERATE;
    texture.Borrowed = external != nullptr;
    int limit = cube ? m_MaxCubeSize : volume ? m_MaxVolumeSize : int(m_Caps.MaxTextureSize);
    if (texture.Width <= 0 || texture.Height <= 0 || texture.Width > limit || texture.Height > limit ||
        texture.Depth <= 0 || texture.Depth > limit ||
        (cube && (volume || texture.Width != texture.Height)) ||
        (depth && (cube || volume || texture.GenerateMips)) || (!depth && pixel == UNKNOWN_PF) ||
        (!volume && data.Depth != 1) ||
        (render && (texture.Width > m_MaxTargetSize || texture.Height > m_MaxTargetSize)) ||
        !SupportsSamples(samples) ||
        (data.Flags & CKRST_TEXTURE_MSAA_MASK) != CKRSTTextureMSAAFlag(samples) ||
        (samples > 1 && (external || cube || volume || !render || depth))) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return false;
    }
    int levels = 1;
    for (int extent = XMax(texture.Width, texture.Height, texture.Depth); extent > 1; extent >>= 1)
        ++levels;
    if (!texture.GenerateMips && data.MipMapCount > unsigned(levels))
        return false;
    texture.Levels = texture.GenerateMips ? levels : int(data.MipMapCount);
    if (depth)
        texture.Format = GL_DEPTH_COMPONENT24;
    else if (pixel == _16_V8U8)
        texture.Format = GL_RG8_SNORM;
    else if (pixel == _32_V16U16)
        texture.Format = GL_RG16_SNORM;
    else if (m_SupportsS3TC && !texture.GenerateMips && !volume && !render) {
        if (pixel == _DXT1)
            texture.Format = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
        if (pixel == _DXT3)
            texture.Format = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
        if (pixel == _DXT5)
            texture.Format = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    }
    if (external) {
        if (external->Context != m_GLContext || external->Target != texture.Target ||
            !m_GL.IsTexture(external->Name))
            return false;
        texture.Name = external->Name;
    } else
        m_GL.GenTextures(1, &texture.Name);
    m_GL.ActiveTexture(GL_TEXTURE0);
    m_Bound.Textures[0] = 0;
    m_GL.BindTexture(texture.Target, texture.Name);
    if (external) {
        if (!Check("bind external texture"))
            return false;
        GLint base = 0, last = 0;
        m_GL.GetTexParameteriv(texture.Target, GL_TEXTURE_BASE_LEVEL, &base);
        m_GL.GetTexParameteriv(texture.Target, GL_TEXTURE_MAX_LEVEL, &last);
        if (base || last < texture.Levels - 1)
            return false;
        // A partial chain needs an explicit limit on the host object. We
        // cannot mutate that limit, even for a single draw.
        if (texture.Levels > 1 && texture.Levels < levels && last != texture.Levels - 1)
            return false;
    } else
        m_GL.TexParameteri(texture.Target, GL_TEXTURE_MAX_LEVEL, texture.Levels - 1);
    for (int level = 0; level < texture.Levels; ++level) {
        int w = XMax(1, texture.Width >> level), h = XMax(1, texture.Height >> level);
        int layers = XMax(1, texture.Depth >> level);
        for (int face = 0; face < (cube ? 6 : 1); ++face) {
            GLenum side = FaceTarget(texture.Target, face);
            bool generated = false;
            if (external) {
                auto query = [&](GLenum field) {
                    GLint value = 0;
                    m_GL.GetTexLevelParameteriv(side, level, field, &value);
                    return value;
                };
                if (query(GL_TEXTURE_WIDTH) != w || query(GL_TEXTURE_HEIGHT) != h ||
                    query(GL_TEXTURE_INTERNAL_FORMAT) != int(texture.Format) ||
                    (volume && query(GL_TEXTURE_DEPTH) != layers))
                    return false;
            } else if (volume) {
                m_GL.TexImage3D(side, level, texture.Format, w, h, layers, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                                nullptr);
            } else if (int block = BlockSize(texture.Format)) {
                m_GL.CompressedTexImage2D(side, level, texture.Format, w, h, 0,
                                          ((w + 3) / 4) * ((h + 3) / 4) * block, nullptr);
            } else {
                m_GL.TexImage2D(side, level, texture.Format, w, h, 0, depth ? GL_DEPTH_COMPONENT : GL_RGBA,
                                GL_UNSIGNED_BYTE, nullptr);
            }
        }
    }
    CKDWORD handle = AllocateHandle();
    if (!Check("allocate texture") || !handle || !m_PublicResources.InsertTexture(handle, data)) {
        if (!external)
            m_GL.DeleteTextures(1, &texture.Name);
        return false;
    }
    m_Textures.Insert(handle, texture);
    *out = handle;
    return true;
}

void CKGLRasterizerContext::GenerateMips(CKGLTexture &texture)
{
    if (!texture.GenerateMips || texture.Levels <= 1)
        return;
    // GPU writes and copies invalidate the CPU upload history.
    texture.CubeBases.Clear();
    m_GL.ActiveTexture(GL_TEXTURE0);
    m_Bound.Textures[0] = 0;
    m_GL.BindTexture(texture.Target, texture.Name);
    m_GL.GenerateMipmap(texture.Target);
}

CKBOOL CKGLRasterizerContext::LoadTexture(CKDWORD handle, const VxImageDescEx &image, int mip,
                                          CKRST_CUBEFACE face, const CKRECT *region)
{
    Access access(*this);
    if (!access)
        return FALSE;
    auto it = m_Textures.Find(handle);
    if (it == m_Textures.End()) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    CKGLTexture &texture = *it;
    if (m_BackBufferTexture && texture.Name == m_BackBuffer.Color) {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    if (!image.Image || mip < 0 || mip >= texture.Levels || (mip && texture.GenerateMips))
        return FALSE;
    const int width = XMax(1, texture.Width >> mip), height = XMax(1, texture.Height >> mip);
    const int w = image.Width, h = image.Height;
    CKRECT rect = region ? *region : CKFFMakeRect(w, h);
    const int layers = texture.Target == GL_TEXTURE_CUBE_MAP ? 6 : XMax(1, texture.Depth >> mip);
    if (unsigned(face) >= unsigned(layers) || !CKFFValidateRect(&rect, width, height) ||
        rect.right - rect.left != w || rect.bottom - rect.top != h || size_t(w) * h > INT_MAX / 4)
        return FALSE;
    const auto src = VxImageDesc2PixelFormat(image);
    const auto dst = VxImageDesc2PixelFormat(m_PublicResources.FindTexture(handle)->Format);
    GLenum side = FaceTarget(texture.Target, face);
    bool generated = false;
    m_GL.ActiveTexture(GL_TEXTURE0);
    m_GL.BindTexture(texture.Target, texture.Name);
    m_Bound.Textures[0] = 0;
    if (int block = BlockSize(texture.Format)) {
        int bytes = ((w + 3) / 4) * ((h + 3) / 4) * block;
        if (src != dst || rect.left % 4 || rect.top % 4 || (w % 4 && rect.right != width) ||
            (h % 4 && rect.bottom != height) || (image.TotalImageSize > 0 && image.TotalImageSize < bytes))
            return FALSE;
        m_GL.CompressedTexSubImage2D(side, mip, rect.left, rect.top, w, h, texture.Format, bytes,
                                     image.Image);
    } else {
        GLenum format = GL_BGRA, type = GL_UNSIGNED_BYTE;
        XArray<CKBYTE> pixels;
        if (src == _DXT1 || src == _DXT2 || src == _DXT3 || src == _DXT4 || src == _DXT5) {
            if (!CKFFDecodeDXT(image, pixels))
                return FALSE;
        } else {
            const int row = w * (image.BitsPerPixel / 8);
            const ptrdiff_t pitch = image.BytesPerLine ? image.BytesPerLine : row;
            if (!row || (pitch < row && pitch > -row))
                return FALSE;
            if (dst == _16_V8U8 || dst == _32_V16U16 || texture.Format == GL_DEPTH_COMPONENT24) {
                if (texture.Format == GL_DEPTH_COMPONENT24) {
                    if (image.BitsPerPixel != 32)
                        return FALSE;
                    format = GL_DEPTH_COMPONENT;
                    type = GL_UNSIGNED_INT;
                } else {
                    if (src != dst)
                        return FALSE;
                    format = GL_RG;
                    type = dst == _16_V8U8 ? GL_BYTE : GL_SHORT;
                }
                pixels.Resize(row * h);
                for (int y = 0; y < h; ++y)
                    std::memcpy(pixels.Begin() + y * row, image.Image + y * pitch, row);
            } else if (src == _16_L6V5U5 || src == _32_X8L8V8U8) {
                if (src != dst)
                    return FALSE;
                format = GL_RGBA;
                CKFFUnpackBump(image, pitch, pixels);
            } else {
                VxImageDescEx input = image, output;
                input.BytesPerLine = int(pitch);
                pixels.Resize(w * h * 4);
                VxPixelFormat2ImageDesc(_32_ARGB8888, output);
                output.Width = w;
                output.Height = h;
                output.BytesPerLine = w * 4;
                output.Image = pixels.Begin();
                VxDoBlit(input, output);
            }
        }
        if (side == GL_TEXTURE_3D)
            m_GL.TexSubImage3D(side, mip, rect.left, rect.top, face, w, h, 1, format, type, pixels.Begin());
        else
            m_GL.TexSubImage2D(side, mip, rect.left, rect.top, w, h, format, type, pixels.Begin());
        if (texture.Target == GL_TEXTURE_CUBE_MAP && texture.GenerateMips && texture.Levels > 1 &&
            !texture.Borrowed && (dst == _32_ARGB8888 || dst == _32_ABGR8888) && !(width & (width - 1))) {
            // Keep the base for later patches. Never rebuild a GPU-written
            // face from a partial upload without a complete CPU copy.
            if (!texture.CubeBases.Size())
                texture.CubeBases.Resize(6);
            auto &base = texture.CubeBases[face];
            if (w == width && h == height)
                base.Swap(pixels);
            else if (base.Size())
                for (int y = 0; y < h; ++y)
                    std::memcpy(base.Begin() + ((y + rect.top) * width + rect.left) * 4,
                                pixels.Begin() + y * w * 4, w * 4);
            if (base.Size())
                generated = CKFFGenerateCubeMips(
                    base, width, texture.Levels, [&](int level, int extent, const XArray<CKBYTE> &data) {
                        m_GL.TexSubImage2D(side, level, 0, 0, extent, extent, format, type, data.Begin());
                        return true;
                    });
        }
    }
    if (!generated)
        GenerateMips(texture);
    if (!Check("upload texture"))
        return FALSE;
    ++m_FrameTextureUploads;
    return TRUE;
}
