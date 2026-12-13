#include "CKGLRasterizerContext.h"
#include "CKBuiltinShaderIdentity.h"
#include "CKGLShaders.h"
#include "CKGLProgramCache.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
uint64_t CacheKey(const std::string &driver, const std::string &vertex, const std::string &fragment,
                  const std::string &geometry)
{
    uint64_t hash = 14695981039346656037ull;
    const auto abi = std::to_string(CKFF_SHADER_ABI_VERSION) + "/" +
                     std::to_string(CKFF_SHADER_NATIVE_INTERFACE_HASH);
    for (auto *part : {&driver, &vertex, &fragment, &abi}) {
        for (unsigned char byte : *part)
            hash = (hash ^ byte) * 1099511628211ull;
        hash *= 1099511628211ull;
    }
    for (unsigned char byte : geometry)
        hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}

bool LoadBinary(CKGLFunctions &gl, GLuint program, const std::string &path, uint64_t key,
                const std::vector<GLint> &formats)
{
    using namespace CKGLProgramCache;
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path.c_str(), &info) || info.type != SDL_PATHTYPE_FILE ||
        info.size <= sizeof(Header) || info.size > MaxBytes + sizeof(Header)) return false;
    auto *file = SDL_IOFromFile(path.c_str(), "rb");
    if (!file) return false;
    std::vector<unsigned char> data(size_t(info.size));
    const auto count = SDL_ReadIO(file, data.data(), data.size());
    SDL_CloseIO(file);
    Header header;
    if (count != data.size() || !Validate(data, key, header) ||
        std::find(formats.begin(), formats.end(), GLint(header.format)) == formats.end()) return false;
    gl.ProgramBinary(program, header.format, data.data() + sizeof(Header), GLsizei(header.length));
    GLint success = GL_FALSE;
    gl.GetProgramiv(program, GL_LINK_STATUS, &success);
    return gl.GetError() == GL_NO_ERROR && success == GL_TRUE;
}

void StoreBinary(CKGLFunctions &gl, GLuint program, const std::string &path, uint64_t key)
{
    using namespace CKGLProgramCache;
    GLint capacity = 0;
    gl.GetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &capacity);
    if (capacity <= 0 || size_t(capacity) > MaxBytes) return;
    GLenum format = 0;
    GLsizei length = 0;
    std::vector<unsigned char> data(sizeof(Header) + capacity);
    gl.GetProgramBinary(program, capacity, &length, &format, data.data() + sizeof(Header));
    if (gl.GetError() != GL_NO_ERROR || length <= 0 || length > capacity) return;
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
    if (!shader) return false;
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
    if (bound.program == program) return;
    gl.UseProgram(program);
    bound.program = program;
}

bool CKGLRasterizerContext::Link(Program &program, const std::string &vertex, const std::string &fragment,
                                const std::string &geometry)
{
    const Uint64 start = SDL_GetTicksNS();
    const uint64_t key = binaries ? CacheKey(fingerprint, vertex, fragment, geometry) : 0;
    const auto path = binaries ? cacheDirectory + "/" + std::to_string(key) + ".bin" : "";
    GLuint name = gl.CreateProgram();
    if (!name) return false;
    bool cached = binaries && LoadBinary(gl, name, path, key, binaryFormats);
    Program candidate;
    if (cached && !ConfigureProgram(candidate, name)) {
        // A linked binary may still expose an incompatible shader interface.
        gl.DeleteProgram(name);
        if (lost) return false;
        name = gl.CreateProgram();
        if (!name) return false;
        candidate = {};
        SDL_ClearError();
        cached = false;
    }
    if (!cached) {
        if (!Compile(gl, name, GL_VERTEX_SHADER, vertex) ||
            (!geometry.empty() && !Compile(gl, name, GL_GEOMETRY_SHADER, geometry)) ||
            !Compile(gl, name, GL_FRAGMENT_SHADER, fragment)) {
            gl.DeleteProgram(name);
            return false;
        }
        if (binaries) gl.ProgramParameteri(name, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        gl.LinkProgram(name);
        GLint success;
        gl.GetProgramiv(name, GL_LINK_STATUS, &success);
        if (!success) {
            char log[4096] = {};
            gl.GetProgramInfoLog(name, sizeof(log), nullptr, log);
            gl.DeleteProgram(name);
            SDL_LogError(SDL_LOG_CATEGORY_RENDER, "GLSL link failed: %s", log);
            return SDL_SetError("GLSL link: %s", log);
        }
        if (!ConfigureProgram(candidate, name)) {
            gl.DeleteProgram(name);
            return false;
        }
        if (binaries) StoreBinary(gl, name, path, key);
    }
    program = candidate;
    if (debug) SDL_Log("OpenGL program %s in %.2f ms", cached ? "loaded" : "compiled",
                       double(SDL_GetTicksNS() - start) / 1e6);
    return true;
}

bool CKGLRasterizerContext::ConfigureProgram(Program &program, GLuint name)
{
    for (unsigned i = 0; i < std::size(CKGLShaders::Attributes); ++i) {
        const auto *attribute = CKGLShaders::Attributes[i];
        const GLint location = gl.GetAttribLocation(name, attribute);
        if (location >= 0 && unsigned(location) != i)
            return SDL_SetError("Invalid GLSL attribute location for %s (%d)", attribute, location);
    }
    GLint activeBlocks = 0;
    gl.GetProgramiv(name, GL_ACTIVE_UNIFORM_BLOCKS, &activeBlocks);
    for (unsigned i = 0; i < CKRST_BLOCK_COUNT; ++i) {
        const auto block = gl.GetUniformBlockIndex(name, ("Block" + std::to_string(i)).c_str());
        if (block == GL_INVALID_INDEX) continue;
        const auto &desc = CKFFConstantBlockInfo(CKFFConstantBlock(i));
        GLint size = 0;
        gl.GetActiveUniformBlockiv(name, block, GL_UNIFORM_BLOCK_DATA_SIZE, &size);
        if (unsigned(size) != desc.Count * (desc.Mat4 ? 64u : 16u)) {
            return SDL_SetError("Invalid GLSL uniform layout for %s (%d bytes)", desc.Name, size);
        }
        gl.UniformBlockBinding(name, block, i);
        program.blocks |= 1u << i;
        --activeBlocks;
    }
    if (activeBlocks) return SDL_SetError("Unexpected GLSL uniform blocks");
    BindProgram(name);
    for (int i = 0; i < 16; ++i) {
        program.cubeFilter[i] = gl.GetUniformLocation(name, ("cubeFilter[" + std::to_string(i) + "]").c_str());
        program.cubeLod[i] = gl.GetUniformLocation(name, ("cubeLod[" + std::to_string(i) + "]").c_str());
        program.taps[i] = gl.GetUniformLocation(name, ("taps[" + std::to_string(i) + "]").c_str());
        program.shadowBorder[i] = gl.GetUniformLocation(name, ("shadowBorder[" + std::to_string(i) + "]").c_str());
        GLint slot = gl.GetUniformLocation(name, ("tex" + std::to_string(i)).c_str());
        if (slot >= 0) {
            gl.Uniform1i(slot, i);
            program.samplerMask |= 1u << i;
        }
    }
    program.quantize = gl.GetUniformLocation(name, "quantize");
    program.lineClip = gl.GetUniformLocation(name, "ckLineClip");
    if (!Check("configure program")) {
        BindProgram(0);
        return false;
    }
    program.name = name;
    return true;
}

CKGLRasterizerContext::Program *CKGLRasterizerContext::SelectProgram(
    bool positionT, bool clip, const CKFFTextureBindingSet &textures,
    const CKFFShaderKey *drawKey, bool shaderLineClip, bool shaderTriangleClip)
{
    const auto &plan = textures.SamplerLayoutPlan;
    unsigned layout = plan.Layout;
    if (!plan.CompareSamplerCount && textures.NativeSlotMask < 4)
        layout = 3 + (textures.NativeSlotMask >= 2 ? 2 : textures.NativeSlotMask);
    const bool apple = fingerprint.rfind("Apple|", 0) == 0;
    const auto cube = apple && drawKey
        ? CKFFSelectCubeProgram(*drawKey, m_FFP.GetRenderState(VXRENDERSTATE_TEXTUREPERSPECTIVE) != 0)
        : CKFFCubeProgram::General;
    const unsigned key = (unsigned(shaderTriangleClip) << 15) | (unsigned(shaderLineClip) << 14) |
                         (unsigned(cube) << 12) |
                         (layout << 8) | (plan.CompareSamplerCount << 2) | (clip << 1) | positionT;
    auto existing = programs.find(key);
    if (existing != programs.end()) return &existing->second;

    using namespace CKGLShaders;
    const char *sources[] = {Layout0, Layout1, Layout2, Simple0, Simple1, Simple2};
    const std::string version = "#version 330 core\n";
    const auto vertexPrefix = version + "#define CKFF_VS_CLIP_DISTANCE " + (clip ? "1\n" : "0\n");
    const auto vertex = vertexPrefix + (shaderTriangleClip ? "#define CKGL_CLIP_TRIANGLES 1\n" : "") +
                        (positionT ? PositionT : Vertex);
    const char *cubeLod = apple ? "#define CKGL_APPLE_CUBE_LOD 1\n" : "";
    const char *coverage = cube == CKFFCubeProgram::Compact ? "#define CKFF_CUBE_COMPACT 1\n" :
                           cube == CKFFCubeProgram::NoDiscard ? "#define CKFF_CUBE_NO_DISCARD 1\n" : "";
    const char *lineClip = shaderLineClip ? "#define CKGL_LINE_CLIP 1\n" : "";
    const auto fragment = version + cubeLod + coverage + lineClip + "#define COMPARE_COUNT " + std::to_string(plan.CompareSamplerCount) +
                          "\n" + sources[layout] + Fragment;
    Program program;
    const auto geometry = shaderTriangleClip ? vertexPrefix + ClipTriangles : std::string();
    if (!Link(program, vertex, fragment, geometry)) return nullptr;
    return &programs.emplace(key, program).first->second;
}

bool CKGLRasterizerContext::BindConstants(const Program &program, const CKFFConstantSet &constants)
{
    auto *page = PageForDraw();
    if (!page) return false;
    auto &stream = page->constants;
    // Reserve enough for one complete set before binding its first range.
    // Replacing storage in the middle of a draw would invalidate earlier ranges.
    const size_t reserve = CKRST_BLOCK_COUNT * (1024 + size_t(alignment));
    if (stream.used + reserve > stream.capacity) {
        if (!stream.name) gl.GenBuffers(1, &stream.name);
        gl.BindBuffer(GL_ARRAY_BUFFER, stream.name);
        stream.capacity = std::max<size_t>(1024 * 1024, reserve);
        gl.BufferData(GL_ARRAY_BUFFER, stream.capacity, nullptr, GL_STREAM_DRAW);
        stream.used = 0;
        bound.validBlocks = 0;
    }
    for (unsigned i = 0; i < CKRST_BLOCK_COUNT; ++i) {
        if (!(program.blocks & (1u << i))) continue;
        const auto &value = constants[i];
        if ((bound.validBlocks & (1u << i)) && bound.revisions[i] == value.Change) continue;
        const auto &desc = CKFFConstantBlockInfo(CKFFConstantBlock(i));
        const size_t bytes = desc.Count * (desc.Mat4 ? 64 : 16);
        // Unused tails (lights, clip planes and texture stages) are omitted by the FFP.
        unsigned char block[1024] = {};
        if (bytes > sizeof(block) || size_t(value.Bytes.Size()) > bytes) return false;
        if (!value.Bytes.IsEmpty()) std::memcpy(block, value.Bytes.Begin(), value.Bytes.Size());
        const auto offset = Upload(stream, block, bytes, alignment);
        gl.BindBufferRange(GL_UNIFORM_BUFFER, i, stream.name, offset, bytes);
        bound.revisions[i] = value.Change;
        bound.validBlocks |= 1u << i;
    }
    return true;
}
