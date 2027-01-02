#include "CKGLRasterizerContext.h"
#include "CKBuiltinShaderIdentity.h"
#include "CKGLShaders.h"
#include "CKGLProgramCache.h"
#include "XUtil.h"

#include <cstdio>
#include <cstring>

static uint64_t CacheKey(const XString &driver, const CKGLShaderSource &vertex, const CKGLShaderSource &fragment,
                  const CKGLShaderSource &geometry)
{
    uint64_t hash = 14695981039346656037ull;
    auto append = [&](const char *text) {
        while (*text)
            hash = (hash ^ static_cast<unsigned char>(*text++)) * 1099511628211ull;
    };
    auto appendShader = [&](const CKGLShaderSource &shader) {
        append(shader.Prefix);
        append(shader.Body);
    };

    // Preserve the separators in the on-disk cache key across source chunks.
    append(driver.CStr());
    hash *= 1099511628211ull;
    appendShader(vertex);
    hash *= 1099511628211ull;
    appendShader(fragment);
    hash *= 1099511628211ull;
    char abi[32];
    SDL_snprintf(abi, sizeof(abi), "%u/%u", unsigned(CKFF_SHADER_ABI_VERSION),
                 unsigned(CKFF_SHADER_NATIVE_INTERFACE_HASH));
    append(abi);
    hash *= 1099511628211ull;
    appendShader(geometry);
    return hash;
}

static bool LoadBinary(CKGLFunctions &gl, GLuint program, const XString &path, uint64_t key,
                const XArray<GLint> &formats)
{
    using namespace CKGLProgramCache;
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path.CStr(), &info) || info.type != SDL_PATHTYPE_FILE ||
        info.size <= sizeof(Header) || info.size > MaxBytes + sizeof(Header))
        return false;
    auto *file = SDL_IOFromFile(path.CStr(), "rb");
    if (!file)
        return false;
    XArray<unsigned char> data;
    data.Resize(int(info.size));
    const auto count = SDL_ReadIO(file, data.Begin(), data.Size());
    SDL_CloseIO(file);
    Header header;
    if (count != data.Size() || !Validate(data, key, header) || !formats.IsHere(GLint(header.Format)))
        return false;
    gl.ProgramBinary(program, header.Format, data.Begin() + sizeof(Header), GLsizei(header.Length));
    GLint success = GL_FALSE;
    gl.GetProgramiv(program, GL_LINK_STATUS, &success);
    return gl.GetError() == GL_NO_ERROR && success == GL_TRUE;
}

static void StoreBinary(CKGLFunctions &gl, GLuint program, const XString &path, uint64_t key)
{
    using namespace CKGLProgramCache;
    GLint capacity = 0;
    gl.GetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &capacity);
    if (capacity <= 0 || size_t(capacity) > MaxBytes)
        return;
    GLenum format = 0;
    GLsizei length = 0;
    XArray<unsigned char> data;
    data.Resize(int(sizeof(Header)) + capacity);
    gl.GetProgramBinary(program, capacity, &length, &format, data.Begin() + sizeof(Header));
    if (gl.GetError() != GL_NO_ERROR || length <= 0 || length > capacity)
        return;
    data.Resize(sizeof(Header) + length);
    Seal(data, key, format);
    XString temp;
    temp.Format("%s.%llu", path.CStr(), static_cast<unsigned long long>(SDL_GetPerformanceCounter()));
    if (!SDL_SaveFile(temp.CStr(), data.Begin(), data.Size()) || !SDL_RenamePath(temp.CStr(), path.CStr()))
        SDL_RemovePath(temp.CStr());
}

static bool Compile(CKGLFunctions &gl, GLuint program, GLenum stage, const CKGLShaderSource &source)
{
    const char *text[] = {source.Prefix, source.Body};
    const GLuint shader = gl.CreateShader(stage);
    if (!shader)
        return false;
    gl.ShaderSource(shader, 2, text, nullptr);
    gl.CompileShader(shader);
    GLint success;
    gl.GetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (success) {
        gl.AttachShader(program, shader);
    } else {
        char log[4096] = {};
        gl.GetShaderInfoLog(shader, sizeof(log), nullptr, log);
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "GLSL compilation failed: %s", log);
        SDL_SetError("GLSL compilation: %s", log);
    }
    gl.DeleteShader(shader);
    return success != GL_FALSE;
}

void CKGLRasterizerContext::BindProgram(GLuint program)
{
    if (m_Bound.Program == program)
        return;
    m_GL.UseProgram(program);
    m_Bound.Program = program;
}

bool CKGLRasterizerContext::Link(CKGLProgram &program, const CKGLShaderSource &vertex,
                                 const CKGLShaderSource &fragment, const CKGLShaderSource &geometry)
{
    const Uint64 start = SDL_GetTicksNS();
    const uint64_t key =
        m_SupportsProgramBinaries ? CacheKey(m_Fingerprint, vertex, fragment, geometry) : 0;
    XString path;
    if (m_SupportsProgramBinaries)
        path.Format("%s/%llu.bin", m_CacheDirectory.CStr(), static_cast<unsigned long long>(key));
    GLuint name = m_GL.CreateProgram();
    if (!name)
        return false;
    bool cached = m_SupportsProgramBinaries && LoadBinary(m_GL, name, path, key, m_BinaryFormats);
    CKGLProgram candidate;
    if (cached && !ConfigureProgram(candidate, name)) {
        // A linked binary may still expose an incompatible shader interface.
        m_GL.DeleteProgram(name);
        if (m_DeviceLost)
            return false;
        name = m_GL.CreateProgram();
        if (!name)
            return false;
        candidate = {};
        SDL_ClearError();
        cached = false;
    }
    if (!cached) {
        if (!Compile(m_GL, name, GL_VERTEX_SHADER, vertex) ||
            (*geometry.Body && !Compile(m_GL, name, GL_GEOMETRY_SHADER, geometry)) ||
            !Compile(m_GL, name, GL_FRAGMENT_SHADER, fragment)) {
            m_GL.DeleteProgram(name);
            return false;
        }
        if (m_SupportsProgramBinaries)
            m_GL.ProgramParameteri(name, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        m_GL.LinkProgram(name);
        GLint success;
        m_GL.GetProgramiv(name, GL_LINK_STATUS, &success);
        if (!success) {
            char log[4096] = {};
            m_GL.GetProgramInfoLog(name, sizeof(log), nullptr, log);
            m_GL.DeleteProgram(name);
            SDL_LogError(SDL_LOG_CATEGORY_RENDER, "GLSL link failed: %s", log);
            return SDL_SetError("GLSL link: %s", log);
        }
        if (!ConfigureProgram(candidate, name)) {
            m_GL.DeleteProgram(name);
            return false;
        }
        if (m_SupportsProgramBinaries)
            StoreBinary(m_GL, name, path, key);
    }
    program = candidate;
    if (m_DebugEnabled)
        SDL_Log("OpenGL program %s in %.2f ms", cached ? "loaded" : "compiled",
                double(SDL_GetTicksNS() - start) / 1e6);
    return true;
}

bool CKGLRasterizerContext::ConfigureProgram(CKGLProgram &program, GLuint name)
{
    for (unsigned i = 0; i < SDL_arraysize(CKGLShaders::Attributes); ++i) {
        const auto *attribute = CKGLShaders::Attributes[i];
        const GLint location = m_GL.GetAttribLocation(name, attribute);
        if (location >= 0 && unsigned(location) != i)
            return SDL_SetError("Invalid GLSL attribute location for %s (%d)", attribute, location);
    }
    char uniformName[48];
    auto indexedName = [&](const char *format, unsigned index) {
        SDL_snprintf(uniformName, sizeof(uniformName), format, index);
        return uniformName;
    };
    GLint activeBlocks = 0;
    m_GL.GetProgramiv(name, GL_ACTIVE_UNIFORM_BLOCKS, &activeBlocks);
    for (unsigned i = 0; i < CKRST_BLOCK_COUNT; ++i) {
        const auto block = m_GL.GetUniformBlockIndex(name, indexedName("Block%u", i));
        if (block == GL_INVALID_INDEX)
            continue;
        const auto &desc = CKFFConstantBlockInfo(CKFFConstantBlock(i));
        GLint size = 0;
        m_GL.GetActiveUniformBlockiv(name, block, GL_UNIFORM_BLOCK_DATA_SIZE, &size);
        if (unsigned(size) != desc.Count * (desc.Mat4 ? 64u : 16u)) {
            return SDL_SetError("Invalid GLSL uniform layout for %s (%d bytes)", desc.Name, size);
        }
        m_GL.UniformBlockBinding(name, block, i);
        program.Blocks |= 1u << i;
        --activeBlocks;
    }
    if (activeBlocks)
        return SDL_SetError("Unexpected GLSL uniform blocks");
    BindProgram(name);
    program.CubeBounds = m_GL.GetUniformLocation(name, "cubeBounds");
    for (int i = 0; i < 16; ++i) {
        program.CubeFilter[i] = m_GL.GetUniformLocation(name, indexedName("cubeFilter[%u]", i));
        program.CubeLod[i] = m_GL.GetUniformLocation(name, indexedName("cubeLod[%u]", i));
        program.Taps[i] = m_GL.GetUniformLocation(name, indexedName("taps[%u]", i));
        program.ShadowBorder[i] = m_GL.GetUniformLocation(name, indexedName("shadowBorder[%u]", i));
        GLint slot = m_GL.GetUniformLocation(name, indexedName("tex%u", i));
        if (slot >= 0) {
            m_GL.Uniform1i(slot, i);
            program.SamplerMask |= 1u << i;
        }
    }
    program.Quantize = m_GL.GetUniformLocation(name, "quantize");
    program.Scissor = m_GL.GetUniformLocation(name, "ckScissor");
    if (!Check("configure program")) {
        BindProgram(0);
        return false;
    }
    program.Name = name;
    return true;
}

CKGLProgram *CKGLRasterizerContext::SelectProgram(bool positionT, bool clip,
                                                  const CKFFTextureBindingSet &textures,
                                                  const CKFFShaderKey *drawKey, bool shaderScissor,
                                                  bool shaderTriangleClip)
{
    const auto &plan = textures.SamplerLayoutPlan;
    unsigned layout = plan.Layout;
    if (!plan.CompareSamplerCount && textures.NativeSlotMask < 4)
        layout = 3 + (textures.NativeSlotMask >= 2 ? 2 : textures.NativeSlotMask);
    const bool apple = m_Fingerprint.StartsWith("Apple|");
    const auto cube =
        apple && drawKey
            ? CKFFSelectCubeProgram(*drawKey, m_FFP.GetRenderState(VXRENDERSTATE_TEXTUREPERSPECTIVE) != 0)
            : CKFFCubeProgram::General;
    const unsigned key = (unsigned(shaderTriangleClip) << 15) | (unsigned(shaderScissor) << 14) |
                         (unsigned(cube) << 12) | (layout << 8) | (plan.CompareSamplerCount << 2) |
                         (unsigned(clip) << 1) | unsigned(positionT);
    if (auto *existing = m_Programs.FindPtr(key))
        return existing;

    using namespace CKGLShaders;
    const char *sources[] = {Layout0, Layout1, Layout2, Simple0, Simple1, Simple2};
    const char *version = "#version 330 core\n";
    XString vertexPrefix(version);
    vertexPrefix += "#define CKFF_VS_CLIP_DISTANCE ";
    vertexPrefix += clip ? "1\n" : "0\n";
    XString vertexDefines(vertexPrefix);
    if (shaderTriangleClip)
        vertexDefines += "#define CKGL_CLIP_TRIANGLES 1\n";
    const CKGLShaderSource vertex{vertexDefines.CStr(), positionT ? PositionT : Vertex};
    const char *cubeLod = apple ? "#define CKGL_APPLE_CUBE_LOD 1\n" : "";
    const char *coverage = cube == CKFFCubeProgram::Compact     ? "#define CKFF_CUBE_COMPACT 1\n"
                           : cube == CKFFCubeProgram::NoDiscard ? "#define CKFF_CUBE_NO_DISCARD 1\n"
                                                                : "";
    const char *scissor = shaderScissor ? "#define CKGL_SHADER_SCISSOR 1\n" : "";
    XString fragmentPrefix;
    fragmentPrefix.Format("%s%s%s%s#define COMPARE_COUNT %u\n%s", version, cubeLod, coverage, scissor,
                          unsigned(plan.CompareSamplerCount), sources[layout]);
    const CKGLShaderSource fragment{fragmentPrefix.CStr(), Fragment};
    const CKGLShaderSource geometry =
        shaderTriangleClip ? CKGLShaderSource{vertexPrefix.CStr(), ClipTriangles} : CKGLShaderSource{};
    CKGLProgram program;
    if (!Link(program, vertex, fragment, geometry))
        return nullptr;
    auto &cached = m_Programs[key];
    cached = program;
    return &cached;
}

bool CKGLRasterizerContext::BindConstants(const CKGLProgram &program, const CKFFConstantSet &constants)
{
    auto *page = PageForDraw();
    if (!page)
        return false;
    auto &stream = page->Constants;
    // Reserve enough for one complete set before binding its first range.
    // Replacing storage in the middle of a draw would invalidate earlier ranges.
    const size_t reserve = CKRST_BLOCK_COUNT * (1024 + size_t(m_UniformAlignment));
    if (stream.Used + reserve > stream.Capacity) {
        // Immutable storage cannot be orphaned in place. Deleting a mapped
        // buffer drops the mapping, while earlier draws retain its storage.
        if (page->MappedConstants) {
            m_GL.DeleteBuffers(1, &stream.Name);
            stream.Name = 0;
            page->MappedConstants = nullptr;
        }
        if (!stream.Name)
            m_GL.GenBuffers(1, &stream.Name);
        m_GL.BindBuffer(GL_ARRAY_BUFFER, stream.Name);
        stream.Capacity = XMax<size_t>(1024 * 1024, reserve);
        if (m_GL.BufferStorage) {
            constexpr GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
            m_GL.BufferStorage(GL_ARRAY_BUFFER, stream.Capacity, nullptr, flags);
            page->MappedConstants =
                static_cast<CKBYTE *>(m_GL.MapBufferRange(GL_ARRAY_BUFFER, 0, stream.Capacity, flags));
            if (!page->MappedConstants) {
                m_GL.DeleteBuffers(1, &stream.Name);
                stream = {};
                return SDL_SetError("OpenGL uniform buffer mapping failed");
            }
        } else {
            m_GL.BufferData(GL_ARRAY_BUFFER, stream.Capacity, nullptr, GL_STREAM_DRAW);
        }
        stream.Used = 0;
        m_Bound.ValidBlocks = 0;
    }
    for (unsigned i = 0; i < CKRST_BLOCK_COUNT; ++i) {
        if (!(program.Blocks & (1u << i)))
            continue;
        const auto &value = constants[i];
        if ((m_Bound.ValidBlocks & (1u << i)) && m_Bound.Revisions[i] == value.Change)
            continue;
        const auto &desc = CKFFConstantBlockInfo(CKFFConstantBlock(i));
        const size_t bytes = desc.Count * (desc.Mat4 ? 64 : 16);
        // Unused tails (lights, clip planes and texture stages) are omitted by the FFP.
        CKBYTE scratch[1024];
        const size_t size = value.Bytes.Size();
        if (bytes > sizeof(scratch) || size > bytes)
            return false;
        // PageForDraw waits for the page's fence before rewinding Used.
        const size_t offset =
            (stream.Used + m_UniformAlignment - 1) / m_UniformAlignment * m_UniformAlignment;
        auto *block = page->MappedConstants ? page->MappedConstants + offset : scratch;
        if (size)
            std::memcpy(block, value.Bytes.Begin(), size);
        if (size < bytes)
            std::memset(block + size, 0, bytes - size);
        if (page->MappedConstants)
            stream.Used = offset + bytes;
        else
            Upload(stream, block, bytes, m_UniformAlignment);
        m_GL.BindBufferRange(GL_UNIFORM_BUFFER, i, stream.Name, offset, bytes);
        m_Bound.Revisions[i] = value.Change;
        m_Bound.ValidBlocks |= 1u << i;
    }
    return true;
}
