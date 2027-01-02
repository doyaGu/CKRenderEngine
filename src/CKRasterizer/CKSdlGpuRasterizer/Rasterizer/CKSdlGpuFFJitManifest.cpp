#include "CKSdlGpuFFJitManifest.h"
#include "CKBuiltinShaderIdentity.h"
#include "CKFFDrawTypes.h"
#include "CKFFProgram.h"
#include "CKFFStateDesc.h"
#include "CKSdlGpuShaders.h"
#include "VxWindowFunctions.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <cstddef>
#include <cstring>

const CKDWORD kMagic = 0x4A464B43u; // "CKFJ"
// Revision of the file layout and of the record fields.
const CKDWORD kVersion = 9;
const size_t kProgramSize = sizeof(CKSdlGpuFFJitProgramRecord);
const size_t kPipelineSize = sizeof(CKSdlGpuFFJitPipelineRecord);
static_assert(kProgramSize == sizeof(CKDWORD) * (CKFF_FRAGMENT_PROGRAM_LANE_COUNT +
                                                 CKFF_NATIVE_FRAGMENT_SWITCH_WORD_COUNT + 1) &&
                  kPipelineSize == 12 + 4 * sizeof(CKDWORD),
              "manifest records have no padding");
static_assert(CKSDL_GPU_FF_JIT_MANIFEST_MAX_PROGRAMS <= 256 && CKSDL_GPU_FF_FRAGMENT_ARTIFACT_COUNT <= 256,
              "programs and artifacts are indexed by bytes");
static_assert(SDL_GPU_TEXTUREFORMAT_ASTC_12x12_FLOAT < 256 && SDL_GPU_SAMPLECOUNT_8 < 256,
              "texture formats and sample counts are stored as bytes");
const CKDWORD kPipelineFlags = CKSDL_GPU_FF_JIT_PIPELINE_DEPTH_CLIP | CKSDL_GPU_FF_JIT_PIPELINE_DEPTH_PAD |
                               CKSDL_GPU_FF_JIT_PIPELINE_PRECOMPILED | CKSDL_GPU_FF_JIT_PIPELINE_UNLIT |
                               CKSDL_GPU_FF_JIT_PIPELINE_LIT;
// The switches of switch word 0, of every stage for the per-stage ones.
const CKDWORD kSwitchMask = CKFF_NATIVE_FRAGMENT_AFFINE | CKFF_NATIVE_FRAGMENT_LINE |
                            CKFF_NATIVE_FRAGMENT_SHADER_SAMPLING | CKFF_NATIVE_FRAGMENT_COMPARISONS |
                            0xffu * (CKFF_NATIVE_FRAGMENT_TEXTURE | CKFF_NATIVE_FRAGMENT_BUMP_UNORM |
                                     CKFF_NATIVE_FRAGMENT_LOD_BIAS);

// Followed by the programs, then the pipelines.
struct CKSdlGpuManifestHeader {
    CKDWORD Magic;
    CKDWORD Version;
    CKDWORD Identity[2];
    CKDWORD ProgramCount;
    CKDWORD PipelineCount;
    // Covers the fields above and the records.
    CKDWORD Checksum;
};

static uint64_t HashBytes64(uint64_t hash, const void *data, size_t size)
{
    const CKBYTE *bytes = static_cast<const CKBYTE *>(data);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

static CKDWORD Checksum(const CKSdlGpuManifestHeader &header, const void *records, size_t size)
{
    const CKDWORD hash = CKFFHashBytes(&header, (CKDWORD)offsetof(CKSdlGpuManifestHeader, Checksum), 2166136261u);
    return CKFFHashBytes(records, (CKDWORD)size, hash);
}

static bool ValidProgram(const CKSdlGpuFFJitProgramRecord &record)
{
    for (CKDWORD lane : record.Lanes) {
        if (lane > CKFFFragmentProgram::LaneMask)
            return false;
    }
    CKFFFragmentProgram program;
    program.SetLanes(record.Lanes, CKFF_FRAGMENT_PROGRAM_LANE_COUNT);
    for (CKDWORD stage = 0; stage < CKFF_FRAGMENT_PROGRAM_STAGE_COUNT; ++stage) {
        const CKDWORD sampling = record.Switches[3 + stage / 4] >> (stage % 4 * 8);
        if ((sampling & CKFF_NATIVE_FRAGMENT_CUBE_REFLECTION) != 0 &&
            program.GetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_SAMPLER_TYPE) != CKFF_SAMPLER_CUBE)
            return false;
    }
    return (record.Switches[0] & ~kSwitchMask) == 0 && record.SamplerLayout < CKFF_SAMPLER_LAYOUT_COUNT;
}

static bool Precompiled(const CKSdlGpuFFJitPipelineRecord &record)
{
    return (record.Flags & CKSDL_GPU_FF_JIT_PIPELINE_PRECOMPILED) != 0;
}

// The draw state is checked against the device when it is used.
static bool ValidPipeline(const CKSdlGpuFFJitPipelineRecord &record, CKDWORD programs)
{
    const CKDWORD limit = Precompiled(record) ? (CKDWORD)CKSDL_GPU_FF_FRAGMENT_ARTIFACT_COUNT : programs;
    return record.Program < limit && record.Variant < CKFF_PROGRAM_VARIANT_COUNT &&
           record.Artifact < CKSDL_GPU_FF_FRAGMENT_ARTIFACT_COUNT &&
           (!Precompiled(record) || record.Artifact == record.Program) && !record.Reserved[0] &&
           !record.Reserved[1] && !record.Reserved[2] && (record.Flags & ~kPipelineFlags) == 0 &&
           (record.Flags & (CKSDL_GPU_FF_JIT_PIPELINE_UNLIT | CKSDL_GPU_FF_JIT_PIPELINE_LIT)) !=
               (CKSDL_GPU_FF_JIT_PIPELINE_UNLIT | CKSDL_GPU_FF_JIT_PIPELINE_LIT) &&
           (!(record.Flags & (CKSDL_GPU_FF_JIT_PIPELINE_UNLIT | CKSDL_GPU_FF_JIT_PIPELINE_LIT)) ||
            ((record.Variant == CKFF_PROGRAM_3D || record.Variant == CKFF_PROGRAM_3D_CLIP) &&
             !Precompiled(record) && !(record.Flags & CKSDL_GPU_FF_JIT_PIPELINE_DEPTH_PAD)));
}

// The encoder keeps the pipelines of the programs it keeps, and those of
// precompiled programs.
static bool Encoded(const CKSdlGpuFFJitPipelineRecord &record, int programs)
{
    return Precompiled(record) || record.Program < programs;
}

// The directory of the module holding this code, with its separator.
static XString ModuleDirectory()
{
    XString path;
#ifdef _WIN32
    HMODULE module = NULL;
    wchar_t wide[4096];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&CKSdlGpuFFJitManifestPath, &module))
        return path;
    const DWORD length = GetModuleFileNameW(module, wide, 4096);
    if (length == 0 || length >= 4096)
        return path;
    // SDL takes UTF-8 paths.
    char utf8[4096 * 3];
    if (!WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, (int)sizeof(utf8), NULL, NULL))
        return path;
    path = utf8;
#else
    Dl_info info;
    if (!dladdr((const void *)&CKSdlGpuFFJitManifestPath, &info) || !info.dli_fname)
        return path;
    path = info.dli_fname;
#endif
    const char *file = path.CStr();
    const char *separator = SDL_strrchr(file, '/');
    const char *backslash = SDL_strrchr(file, '\\');
    if (backslash > separator)
        separator = backslash;
    return separator ? XString(file, (int)(separator - file + 1)) : XString();
}

uint64_t CKSdlGpuFFJitManifestIdentity(const char *Driver, const char *Device, SDL_GPUShaderFormat Format)
{
    const CKDWORD revision[] = {
        kVersion,        (CKDWORD)kProgramSize,   (CKDWORD)kPipelineSize,
        (CKDWORD)Format, CKFF_SHADER_ABI_VERSION, CKFF_SHADER_NATIVE_INTERFACE_HASH};
    uint64_t hash = HashBytes64(14695981039346656037ull, revision, sizeof(revision));
    // Terminators keep the strings from running together.
    if (!Driver)
        Driver = "";
    if (!Device)
        Device = "";
    hash = HashBytes64(hash, Driver, SDL_strlen(Driver) + 1);
    return HashBytes64(hash, Device, SDL_strlen(Device) + 1);
}

void CKSdlGpuEncodeFFJitManifest(uint64_t Identity, const CKSdlGpuFFJitManifest &Manifest,
                                 XArray<CKBYTE> &Data)
{
    const int programs = Manifest.Programs.Size() < CKSDL_GPU_FF_JIT_MANIFEST_MAX_PROGRAMS
                             ? Manifest.Programs.Size()
                             : CKSDL_GPU_FF_JIT_MANIFEST_MAX_PROGRAMS;
    int pipelines = 0;
    for (int i = 0; i < Manifest.Pipelines.Size() && pipelines < CKSDL_GPU_FF_JIT_MANIFEST_MAX_PIPELINES;
         ++i)
        pipelines += Encoded(Manifest.Pipelines[i], programs) ? 1 : 0;
    const size_t size = (size_t)programs * kProgramSize + (size_t)pipelines * kPipelineSize;
    Data.Resize((int)(sizeof(CKSdlGpuManifestHeader) + size));
    CKBYTE *records = Data.Begin() + sizeof(CKSdlGpuManifestHeader);
    if (programs)
        std::memcpy(records, Manifest.Programs.Begin(), (size_t)programs * kProgramSize);
    CKBYTE *pipeline = records + (size_t)programs * kProgramSize;
    for (int i = 0, written = 0; written < pipelines; ++i) {
        if (!Encoded(Manifest.Pipelines[i], programs))
            continue;
        std::memcpy(pipeline, &Manifest.Pipelines[i], kPipelineSize);
        pipeline += kPipelineSize;
        ++written;
    }
    CKSdlGpuManifestHeader header = {kMagic,
                     kVersion,
                     {(CKDWORD)Identity, (CKDWORD)(Identity >> 32)},
                     (CKDWORD)programs,
                     (CKDWORD)pipelines,
                     0};
    header.Checksum = Checksum(header, records, size);
    std::memcpy(Data.Begin(), &header, sizeof(header));
}

bool CKSdlGpuDecodeFFJitManifest(uint64_t Identity, const void *Data, size_t Size,
                                 CKSdlGpuFFJitManifest &Manifest)
{
    Manifest.Clear();
    CKSdlGpuManifestHeader header;
    if (!Data || Size < sizeof(header))
        return false;
    std::memcpy(&header, Data, sizeof(header));
    if (header.Magic != kMagic || header.Version != kVersion || header.Identity[0] != (CKDWORD)Identity ||
        header.Identity[1] != (CKDWORD)(Identity >> 32) ||
        header.ProgramCount > CKSDL_GPU_FF_JIT_MANIFEST_MAX_PROGRAMS ||
        header.PipelineCount > CKSDL_GPU_FF_JIT_MANIFEST_MAX_PIPELINES)
        return false;
    const size_t programSize = (size_t)header.ProgramCount * kProgramSize;
    const size_t pipelineSize = (size_t)header.PipelineCount * kPipelineSize;
    const CKBYTE *records = static_cast<const CKBYTE *>(Data) + sizeof(header);
    if (Size != sizeof(header) + programSize + pipelineSize ||
        Checksum(header, records, programSize + pipelineSize) != header.Checksum)
        return false;
    Manifest.Programs.Resize((int)header.ProgramCount);
    Manifest.Pipelines.Resize((int)header.PipelineCount);
    if (programSize)
        std::memcpy(Manifest.Programs.Begin(), records, programSize);
    if (pipelineSize)
        std::memcpy(Manifest.Pipelines.Begin(), records + programSize, pipelineSize);
    bool valid = true;
    for (int i = 0; valid && i < Manifest.Programs.Size(); ++i)
        valid = ValidProgram(Manifest.Programs[i]);
    for (int i = 0; valid && i < Manifest.Pipelines.Size(); ++i)
        valid = ValidPipeline(Manifest.Pipelines[i], header.ProgramCount);
    if (!valid)
        Manifest.Clear();
    return valid;
}

XString CKSdlGpuFFJitManifestPath(uint64_t Identity, const char *CacheDirectory)
{
    const char *setting = CacheDirectory ? CacheDirectory : SDL_getenv("CKRE_SDL_GPU_FF_JIT_CACHE");
    XString path;
    if (setting && setting[0]) {
        if (SDL_strcmp(setting, "0") == 0)
            return path;
        path = setting;
        path << "/";
    } else {
        // The user configuration directory stays writable when the rasterizer
        // is installed read-only (app bundles, AppImages, Program Files).
        if (!VxGetUserConfigPath(NULL, path) || path.Length() == 0)
            path = ModuleDirectory();
        path << "CKSdlGpuCache/";
    }
    char name[32];
    SDL_snprintf(name, sizeof(name), "ffjit-%016llX.bin", (unsigned long long)Identity);
    path << name;
    return path;
}

bool CKSdlGpuLoadFFJitManifest(const char *Path, uint64_t Identity, CKSdlGpuFFJitManifest &Manifest)
{
    Manifest.Clear();
    SDL_PathInfo info;
    if (!Path || !Path[0] || !SDL_GetPathInfo(Path, &info) || info.type != SDL_PATHTYPE_FILE ||
        info.size > sizeof(CKSdlGpuManifestHeader) + CKSDL_GPU_FF_JIT_MANIFEST_MAX_PROGRAMS * kProgramSize +
                        CKSDL_GPU_FF_JIT_MANIFEST_MAX_PIPELINES * kPipelineSize)
        return false;
    size_t size = 0;
    void *data = SDL_LoadFile(Path, &size);
    if (!data)
        return false;
    const bool loaded = CKSdlGpuDecodeFFJitManifest(Identity, data, size, Manifest);
    SDL_free(data);
    return loaded;
}

bool CKSdlGpuSaveFFJitManifest(const char *Path, uint64_t Identity, const CKSdlGpuFFJitManifest &Manifest)
{
    if (!Path || !Path[0])
        return false;
    const char *separator = SDL_strrchr(Path, '/');
    const char *backslash = SDL_strrchr(Path, '\\');
    if (backslash > separator)
        separator = backslash;
    if (separator && separator != Path) {
        const XString directory(Path, (int)(separator - Path));
        if (!SDL_CreateDirectory(directory.CStr()))
            return false;
    }
    XArray<CKBYTE> data;
    CKSdlGpuEncodeFFJitManifest(Identity, Manifest, data);
    // A per-thread name keeps concurrent writers off each other's file.
    char suffix[32];
    SDL_snprintf(suffix, sizeof(suffix), ".%llx.tmp", (unsigned long long)SDL_GetCurrentThreadID());
    XString temporary(Path);
    temporary << suffix;
    if (!SDL_SaveFile(temporary.CStr(), data.Begin(), (size_t)data.Size()) ||
        !SDL_RenamePath(temporary.CStr(), Path)) {
        SDL_RemovePath(temporary.CStr());
        return false;
    }
    return true;
}
