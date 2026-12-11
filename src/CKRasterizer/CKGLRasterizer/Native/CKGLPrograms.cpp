#include "CKGLRasterizerContext.h"
#include "CKBuiltinShaderIdentity.h"
#include "CKGLShaders.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
std::string CacheKey(const std::string &driver, const std::string &vertex, const std::string &fragment)
{
    uint64_t hash = 14695981039346656037ull;
    const auto abi = std::to_string(CKFF_SHADER_ABI_VERSION) + "/" +
                     std::to_string(CKFF_SHADER_NATIVE_INTERFACE_HASH);
    for (auto *part : {&driver, &vertex, &fragment, &abi}) {
        for (unsigned char byte : *part)
            hash = (hash ^ byte) * 1099511628211ull;
        hash *= 1099511628211ull;
    }
    return std::to_string(hash) + ".bin";
}

bool LoadBinary(CKGLFunctions &gl, GLuint program, const std::string &path)
{
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path.c_str(), &info) || info.size <= sizeof(GLenum) ||
        info.size > 64 * 1024 * 1024) return false;
    size_t size;
    void *data = SDL_LoadFile(path.c_str(), &size);
    if (!data) return false;
    GLint success = GL_FALSE;
    if (size == info.size) {
        GLenum format;
        std::memcpy(&format, data, sizeof(format));
        gl.ProgramBinary(program, format, static_cast<char *>(data) + sizeof(format),
                         GLsizei(size - sizeof(format)));
        gl.GetProgramiv(program, GL_LINK_STATUS, &success);
        if (gl.GetError() != GL_NO_ERROR) success = GL_FALSE;
    }
    SDL_free(data);
    return success != GL_FALSE;
}

void StoreBinary(CKGLFunctions &gl, GLuint program, const std::string &path)
{
    GLint length = 0;
    gl.GetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
    if (length <= 0 || length > 64 * 1024 * 1024) return;
    GLenum format;
    std::vector<unsigned char> data(sizeof(format) + length);
    gl.GetProgramBinary(program, length, &length, &format, data.data() + sizeof(format));
    if (length <= 0) return;
    std::memcpy(data.data(), &format, sizeof(format));
    const std::string temp = path + "." + std::to_string(SDL_GetPerformanceCounter());
    if (!SDL_SaveFile(temp.c_str(), data.data(), sizeof(format) + length) ||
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

bool CKGLRasterizerContext::Link(Program &program, const std::string &vertex, const std::string &fragment)
{
    const Uint64 start = SDL_GetTicksNS();
    const std::string path = binaries ? cacheDirectory + "/" + CacheKey(fingerprint, vertex, fragment) : "";
    const GLuint name = gl.CreateProgram();
    if (!name) return false;
    const bool cached = binaries && LoadBinary(gl, name, path);
    if (!cached) {
        if (!Compile(gl, name, GL_VERTEX_SHADER, vertex) ||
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
    }
    for (unsigned i = 0; i < CKRST_BLOCK_COUNT; ++i) {
        const auto block = gl.GetUniformBlockIndex(name, ("Block" + std::to_string(i)).c_str());
        if (block == GL_INVALID_INDEX) continue;
        const auto &desc = CKFFConstantBlockInfo(CKFFConstantBlock(i));
        GLint size = 0;
        gl.GetActiveUniformBlockiv(name, block, GL_UNIFORM_BLOCK_DATA_SIZE, &size);
        if (unsigned(size) != desc.Count * (desc.Mat4 ? 64u : 16u)) {
            gl.DeleteProgram(name);
            return SDL_SetError("Invalid GLSL uniform layout for %s (%d bytes)", desc.Name, size);
        }
        gl.UniformBlockBinding(name, block, i);
        program.blocks |= 1u << i;
    }
    BindProgram(name);
    for (int i = 0; i < 16; ++i) {
        program.cubeFilter[i] = gl.GetUniformLocation(name, ("cubeFilter[" + std::to_string(i) + "]").c_str());
        program.cubeLod[i] = gl.GetUniformLocation(name, ("cubeLod[" + std::to_string(i) + "]").c_str());
        program.taps[i] = gl.GetUniformLocation(name, ("taps[" + std::to_string(i) + "]").c_str());
        GLint slot = gl.GetUniformLocation(name, ("tex" + std::to_string(i)).c_str());
        if (slot >= 0) {
            gl.Uniform1i(slot, i);
            program.samplerMask |= 1u << i;
        }
    }
    program.quantize = gl.GetUniformLocation(name, "quantize");
    program.name = name;
    if (binaries && !cached) StoreBinary(gl, name, path);
    if (debug) SDL_Log("OpenGL program %s in %.2f ms", cached ? "loaded" : "compiled",
                       double(SDL_GetTicksNS() - start) / 1e6);
    return true;
}

CKGLRasterizerContext::Program *CKGLRasterizerContext::SelectProgram(
    bool positionT, bool clip, const CKFFTextureBindingSet &textures)
{
    const auto &plan = textures.SamplerLayoutPlan;
    unsigned layout = plan.Layout;
    if (!plan.CompareSamplerCount && textures.NativeSlotMask < 4)
        layout = 3 + (textures.NativeSlotMask >= 2 ? 2 : textures.NativeSlotMask);
    const unsigned key = (layout << 8) | (plan.CompareSamplerCount << 2) | (clip << 1) | positionT;
    auto existing = programs.find(key);
    if (existing != programs.end()) return &existing->second;

    using namespace CKGLShaders;
    const char *sources[] = {Layout0, Layout1, Layout2, Simple0, Simple1, Simple2};
    const std::string version = "#version 330 core\n";
    const auto vertex = version + "#define CKFF_VS_CLIP_DISTANCE " + (clip ? "1\n" : "0\n") +
                        (positionT ? PositionT : Vertex);
    const char *cubeLod = fingerprint.rfind("Apple|", 0) == 0 ? "#define CKGL_APPLE_CUBE_LOD 1\n" : "";
    const auto fragment = version + cubeLod + "#define COMPARE_COUNT " + std::to_string(plan.CompareSamplerCount) +
                          "\n" + sources[layout] + Fragment;
    Program program;
    if (!Link(program, vertex, fragment)) return nullptr;
    return &programs.emplace(key, program).first->second;
}

bool CKGLRasterizerContext::BindConstants(const Program &program, const CKFFConstantSet &constants)
{
    auto &stream = PageForDraw().constants;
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
