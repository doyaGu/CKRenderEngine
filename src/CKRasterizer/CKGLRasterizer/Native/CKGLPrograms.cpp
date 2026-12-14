#include "CKGLRasterizerContext.h"
#include "CKBuiltinShaderIdentity.h"
#include "CKGLShaders.h"
#include "CKGLProgramCache.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {

uint64_t CacheKey(const std::string &driver,
                  const std::string &vertex,
                  const std::string &fragment,
                  const std::string &geometry)
{
    uint64_t hash = 14695981039346656037ull;
    const auto abi =
        std::to_string(CKFF_SHADER_ABI_VERSION) + "/" + std::to_string(CKFF_SHADER_NATIVE_INTERFACE_HASH);
    for (auto *part : {&driver, &vertex, &fragment, &abi}) {
        for (unsigned char byte : *part)
            hash = (hash ^ byte) * 1099511628211ull;
        hash *= 1099511628211ull;
    }
    for (unsigned char byte : geometry)
        hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}

bool LoadBinary(CKGLFunctions &gl,
                GLuint program,
                const std::string &path,
                uint64_t key,
                const std::vector<GLint> &formats)
{
    using namespace CKGLProgramCache;
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path.c_str(), &info) || info.type != SDL_PATHTYPE_FILE ||
        info.size <= sizeof(Header) || info.size > MaxBytes + sizeof(Header))
        return false;
    auto *file = SDL_IOFromFile(path.c_str(), "rb");
    if (!file)
        return false;
    std::vector<unsigned char> data(size_t(info.size));
    const auto count = SDL_ReadIO(file, data.data(), data.size());
    SDL_CloseIO(file);
    Header header;
    if (count != data.size() || !Validate(data, key, header) ||
        std::find(formats.begin(), formats.end(), GLint(header.Format)) == formats.end())
        return false;
    gl.ProgramBinary(program, header.Format, data.data() + sizeof(Header), GLsizei(header.Length));
    GLint success = GL_FALSE;
    gl.GetProgramiv(program, GL_LINK_STATUS, &success);
    return gl.GetError() == GL_NO_ERROR && success == GL_TRUE;
}

void StoreBinary(CKGLFunctions &gl, GLuint program, const std::string &path, uint64_t key)
{
    using namespace CKGLProgramCache;
    GLint capacity = 0;
    gl.GetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &capacity);
    if (capacity <= 0 || size_t(capacity) > MaxBytes)
        return;
    GLenum format = 0;
    GLsizei length = 0;
    std::vector<unsigned char> data(sizeof(Header) + capacity);
    gl.GetProgramBinary(program, capacity, &length, &format, data.data() + sizeof(Header));
    if (gl.GetError() != GL_NO_ERROR || length <= 0 || length > capacity)
        return;
    data.resize(sizeof(Header) + length);
    Seal(data, key, format);
    const std::string temp = path + "." + std::to_string(SDL_GetPerformanceCounter());
    if (!SDL_SaveFile(temp.c_str(), data.data(), data.size()) ||
        !SDL_RenamePath(temp.c_str(), path.c_str()))
        SDL_RemovePath(temp.c_str());
}

bool Compile(CKGLFunctions &gl, GLuint program, GLenum stage, const std::string &source)
{
    const char *text = source.c_str();
    const GLuint shader = gl.CreateShader(stage);
    if (!shader)
        return false;
    gl.ShaderSource(shader, 1, &text, nullptr);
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
}

void CKGLRasterizerContext::BindProgram(GLuint program)
{
    if (m_Bound.Program == program)
        return;
    m_GL.UseProgram(program);
    m_Bound.Program = program;
}

bool CKGLRasterizerContext::Link(CKGLProgram &program,
                                 const std::string &vertex,
                                 const std::string &fragment,
                                 const std::string &geometry)
{
    const Uint64 start = SDL_GetTicksNS();
    const uint64_t key =
        m_SupportsProgramBinaries ? CacheKey(m_Fingerprint, vertex, fragment, geometry) : 0;
    const auto path =
        m_SupportsProgramBinaries ? m_CacheDirectory + "/" + std::to_string(key) + ".bin" : "";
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
            (!geometry.empty() && !Compile(m_GL, name, GL_GEOMETRY_SHADER, geometry)) ||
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
    for (unsigned i = 0; i < std::size(CKGLShaders::Attributes); ++i) {
        const auto *attribute = CKGLShaders::Attributes[i];
        const GLint location = m_GL.GetAttribLocation(name, attribute);
        if (location >= 0 && unsigned(location) != i)
            return SDL_SetError("Invalid GLSL attribute location for %s (%d)", attribute, location);
    }
    GLint activeBlocks = 0;
    m_GL.GetProgramiv(name, GL_ACTIVE_UNIFORM_BLOCKS, &activeBlocks);
    for (unsigned i = 0; i < CKRST_BLOCK_COUNT; ++i) {
        const auto block = m_GL.GetUniformBlockIndex(name, ("Block" + std::to_string(i)).c_str());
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
    for (int i = 0; i < 16; ++i) {
        program.CubeFilter[i] =
            m_GL.GetUniformLocation(name, ("cubeFilter[" + std::to_string(i) + "]").c_str());
        program.CubeLod[i] = m_GL.GetUniformLocation(name, ("cubeLod[" + std::to_string(i) + "]").c_str());
        program.Taps[i] = m_GL.GetUniformLocation(name, ("taps[" + std::to_string(i) + "]").c_str());
        program.ShadowBorder[i] =
            m_GL.GetUniformLocation(name, ("shadowBorder[" + std::to_string(i) + "]").c_str());
        GLint slot = m_GL.GetUniformLocation(name, ("tex" + std::to_string(i)).c_str());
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

CKGLProgram *CKGLRasterizerContext::SelectProgram(bool positionT,
                                                  bool clip,
                                                  const CKFFTextureBindingSet &textures,
                                                  const CKFFShaderKey *drawKey,
                                                  bool shaderScissor,
                                                  bool shaderTriangleClip)
{
    const auto &plan = textures.SamplerLayoutPlan;
    unsigned layout = plan.Layout;
    if (!plan.CompareSamplerCount && textures.NativeSlotMask < 4)
        layout = 3 + (textures.NativeSlotMask >= 2 ? 2 : textures.NativeSlotMask);
    const bool apple = m_Fingerprint.rfind("Apple|", 0) == 0;
    const auto cube =
        apple && drawKey
            ? CKFFSelectCubeProgram(*drawKey, m_FFP.GetRenderState(VXRENDERSTATE_TEXTUREPERSPECTIVE) != 0)
            : CKFFCubeProgram::General;
    const unsigned key = (unsigned(shaderTriangleClip) << 15) | (unsigned(shaderScissor) << 14) |
                         (unsigned(cube) << 12) | (layout << 8) | (plan.CompareSamplerCount << 2) |
                         (unsigned(clip) << 1) | unsigned(positionT);
    auto existing = m_Programs.find(key);
    if (existing != m_Programs.end())
        return &existing->second;

    using namespace CKGLShaders;
    const char *sources[] = {Layout0, Layout1, Layout2, Simple0, Simple1, Simple2};
    const std::string version = "#version 330 core\n";
    const auto vertexPrefix = version + "#define CKFF_VS_CLIP_DISTANCE " + (clip ? "1\n" : "0\n");
    const auto vertex = vertexPrefix + (shaderTriangleClip ? "#define CKGL_CLIP_TRIANGLES 1\n" : "") +
                        (positionT ? PositionT : Vertex);
    const char *cubeLod = apple ? "#define CKGL_APPLE_CUBE_LOD 1\n" : "";
    const char *coverage = cube == CKFFCubeProgram::Compact     ? "#define CKFF_CUBE_COMPACT 1\n"
                           : cube == CKFFCubeProgram::NoDiscard ? "#define CKFF_CUBE_NO_DISCARD 1\n"
                                                                : "";
    const char *scissor = shaderScissor ? "#define CKGL_SHADER_SCISSOR 1\n" : "";
    const auto fragment = version + cubeLod + coverage + scissor + "#define COMPARE_COUNT " +
                          std::to_string(plan.CompareSamplerCount) + "\n" + sources[layout] + Fragment;
    CKGLProgram program;
    const auto geometry = shaderTriangleClip ? vertexPrefix + ClipTriangles : std::string();
    if (!Link(program, vertex, fragment, geometry))
        return nullptr;
    return &m_Programs.emplace(key, program).first->second;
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
        if (!stream.Name)
            m_GL.GenBuffers(1, &stream.Name);
        m_GL.BindBuffer(GL_ARRAY_BUFFER, stream.Name);
        stream.Capacity = std::max<size_t>(1024 * 1024, reserve);
        m_GL.BufferData(GL_ARRAY_BUFFER, stream.Capacity, nullptr, GL_STREAM_DRAW);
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
        unsigned char block[1024] = {};
        if (bytes > sizeof(block) || size_t(value.Bytes.Size()) > bytes)
            return false;
        if (!value.Bytes.IsEmpty())
            std::memcpy(block, value.Bytes.Begin(), value.Bytes.Size());
        const auto offset = Upload(stream, block, bytes, m_UniformAlignment);
        m_GL.BindBufferRange(GL_UNIFORM_BUFFER, i, stream.Name, offset, bytes);
        m_Bound.Revisions[i] = value.Change;
        m_Bound.ValidBlocks |= 1u << i;
    }
    return true;
}
