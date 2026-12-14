#include "CKRenderSettings.h"
#include "CKRenderDiagnosticsContext.h"
#include "VxConfiguration.h"
#include "VxMath.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <dlfcn.h>
#endif

#ifndef _WIN32
#include <strings.h>
#endif

#include <SDL3/SDL_filesystem.h>

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

const char *kRenderSettingsFile = "CK2_3D.ini";
const char *kRenderSettingsSection = "CK2_3D";
const int kRenderSettingsOverrideCount = 64;
const int kRenderSettingsOverrideSectionSize = 128;
const int kRenderSettingsOverrideNameSize = 128;
const int kRenderSettingsOverrideValueSize = 256;

struct CKRenderSettingsOverride {
    bool Used;
    char Section[kRenderSettingsOverrideSectionSize];
    char Name[kRenderSettingsOverrideNameSize];
    char Value[kRenderSettingsOverrideValueSize];
};

static CKRenderSettingsOverride g_RenderSettingsOverrides[kRenderSettingsOverrideCount] = {};
static CKDWORD g_RenderSettingsGeneration = 1;

static XString CKRenderSettingsSiblingFile(const char *path, const char *file)
{
    if (!path || !file)
        return "";

    const char *slash = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    const char *last = slash;
    if (!last || (backslash && backslash > last))
        last = backslash;
    if (!last)
        return file;

    XString sibling(path, (int)(last - path + 1));
    sibling << file;
    return sibling;
}

#ifdef _WIN32
XString CKRenderModuleSiblingFile(const void *address, const char *file)
{
    HMODULE hMod = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)address, &hMod))
        return "";

    XString modulePath = VxGetModuleFileName((INSTANCE_HANDLE)hMod);
    return CKRenderSettingsSiblingFile(modulePath.CStr(), file);
}
#else
XString CKRenderModuleSiblingFile(const void *address, const char *file)
{
    Dl_info info;
    if (dladdr(address, &info) && info.dli_fname)
        return CKRenderSettingsSiblingFile(info.dli_fname, file);
    return "";
}
#endif

XString CKRenderUserFile(const void *address, const char *file)
{
    XString path;
    if (VxGetUserConfigPath(NULL, path) && path.Length() > 0) {
        path << file;
        return path;
    }
    return CKRenderModuleSiblingFile(address, file);
}

static const char *CKRenderSettingsSectionName(CKRenderSettingsSection section)
{
    switch (section) {
    case CKRenderSettingsSection::Root:
        return "";
    case CKRenderSettingsSection::Debug:
        return "Debug";
    case CKRenderSettingsSection::DebugFrameLog:
        return "Debug.FrameLog";
    case CKRenderSettingsSection::DebugDrawMap:
        return "Debug.DrawMap";
    case CKRenderSettingsSection::DebugRenderStats:
        return "Debug.RenderStats";
    case CKRenderSettingsSection::DebugFrameCostStats:
        return "Debug.FrameCostStats";
    case CKRenderSettingsSection::DebugFFPStats:
        return "Debug.FFPStats";
    case CKRenderSettingsSection::DebugFFPLog:
        return "Debug.FFPLog";
    case CKRenderSettingsSection::DebugMeshLog:
        return "Debug.MeshLog";
    case CKRenderSettingsSection::SdlGpu:
        return "SdlGpu";
    case CKRenderSettingsSection::OpenGL:
        return "OpenGL";
    default:
        return "";
    }
}

static int CKRenderSettingsStricmp(const char *a, const char *b)
{
#ifdef _WIN32
    return _stricmp(a, b);
#else
    return strcasecmp(a, b);
#endif
}

static bool CKRenderSettingsCopyString(char *buffer, CKDWORD bufferSize, const char *value)
{
    if (!buffer || bufferSize == 0)
        return false;

    buffer[0] = '\0';
    if (!value || value[0] == '\0')
        return false;

    strncpy(buffer, value, bufferSize - 1);
    buffer[bufferSize - 1] = '\0';
    return buffer[0] != '\0';
}

static bool CKRenderSettingsLoadFile(VxConfiguration &config, const char *path)
{
    if (!path || path[0] == '\0')
        return false;

    int line = 0;
    XString error;
    return config.BuildFromFile(path, line, error) != FALSE;
}

static void CKRenderSettingsLoad(VxConfiguration &config)
{
    // Test tooling (ckre_scene_capture present_* scenes) points the engine at a
    // specific ini through the environment; it replaces the module sibling file.
    const char *overridePath = getenv("CKRE_SETTINGS_FILE");
    if (overridePath && overridePath[0] != 0 && CKRenderSettingsLoadFile(config, overridePath))
        return;

    XString path = CKRenderModuleSiblingFile((const void *)&CKRenderSettingsLoad, kRenderSettingsFile);
    if (path.Length() > 0 && CKRenderSettingsLoadFile(config, path.CStr()))
        return;

    // A render engine linked into an application bundle's executable has no
    // module folder of its own; the bundle keeps the file in its resources.
    if (const char *base = SDL_GetBasePath()) {
        path = base;
        path << kRenderSettingsFile;
        if (CKRenderSettingsLoadFile(config, path.CStr()))
            return;
    }

    CKRenderSettingsLoadFile(config, kRenderSettingsFile);
}

static VxConfiguration *CKRenderSettingsGetConfig()
{
    if (const auto *context = CKRenderCurrentDiagnostics()) {
        if (auto *settings = context->Settings(context->Owner))
            return &settings->Configuration;
    }

    struct DefaultSettings {
        VxConfiguration Configuration;

        DefaultSettings() { CKRenderSettingsLoad(Configuration); }
    };

    static DefaultSettings settings;
    return &settings.Configuration;
}

static int CKRenderSettingsFindOverride(const char *section, const char *name)
{
    if (!name || name[0] == '\0')
        return -1;

    const char *sectionName = section ? section : "";
    for (int i = 0; i < kRenderSettingsOverrideCount; ++i) {
        if (g_RenderSettingsOverrides[i].Used &&
            CKRenderSettingsStricmp(g_RenderSettingsOverrides[i].Section, sectionName) == 0 &&
            CKRenderSettingsStricmp(g_RenderSettingsOverrides[i].Name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int CKRenderSettingsFindFreeOverride()
{
    for (int i = 0; i < kRenderSettingsOverrideCount; ++i) {
        if (!g_RenderSettingsOverrides[i].Used)
            return i;
    }
    return -1;
}

static bool CKRenderSettingsOverrideString(const char *section, const char *name, char *buffer,
                                           CKDWORD bufferSize)
{
    int index = CKRenderSettingsFindOverride(section, name);
    if (index < 0)
        return false;
    return CKRenderSettingsCopyString(buffer, bufferSize, g_RenderSettingsOverrides[index].Value);
}

bool CKRenderSettingsParseBool(const char *value, bool fallback)
{
    if (!value || value[0] == '\0')
        return fallback;

    if (CKRenderSettingsStricmp(value, "1") == 0 || CKRenderSettingsStricmp(value, "true") == 0 ||
        CKRenderSettingsStricmp(value, "on") == 0 || CKRenderSettingsStricmp(value, "yes") == 0) {
        return true;
    }

    if (CKRenderSettingsStricmp(value, "0") == 0 || CKRenderSettingsStricmp(value, "false") == 0 ||
        CKRenderSettingsStricmp(value, "off") == 0 || CKRenderSettingsStricmp(value, "no") == 0) {
        return false;
    }

    return fallback;
}

static bool CKRenderSettingsStringByName(const char *section, const char *name, char *buffer,
                                         CKDWORD bufferSize, VxConfiguration *configuration = nullptr)
{
    if (!name || !buffer || bufferSize == 0)
        return false;

    buffer[0] = '\0';
    if (!configuration && !CKRenderCurrentDiagnostics() &&
        CKRenderSettingsOverrideString(section, name, buffer, bufferSize))
        return true;

    VxConfigurationSection *configSection = nullptr;
    if (!section || section[0] == '\0') {
        configSection = (configuration ? configuration : CKRenderSettingsGetConfig())
                            ->GetSubSection(kRenderSettingsSection, TRUE);
    } else {
        char sectionPath[256] = {0};
        if (snprintf(sectionPath, sizeof(sectionPath), "%s.%s", kRenderSettingsSection, section) < 0)
            return false;
        configSection =
            (configuration ? configuration : CKRenderSettingsGetConfig())->GetSubSection(sectionPath, TRUE);
    }
    if (!configSection)
        return false;

    VxConfigurationEntry *entry = configSection->GetEntry(name);
    if (!entry)
        return false;

    return CKRenderSettingsCopyString(buffer, bufferSize, entry->GetValue());
}

static bool CKRenderSettingsBoolByName(const char *section, const char *name, bool fallback,
                                       VxConfiguration *configuration = nullptr)
{
    char value[32] = {0};
    if (!CKRenderSettingsStringByName(section, name, value, (CKDWORD)sizeof(value), configuration))
        return fallback;
    return CKRenderSettingsParseBool(value, fallback);
}

static int CKRenderSettingsIntByName(const char *section, const char *name, int fallback,
                                     VxConfiguration *configuration = nullptr)
{
    char value[64] = {0};
    if (!CKRenderSettingsStringByName(section, name, value, (CKDWORD)sizeof(value), configuration))
        return fallback;

    char *end = nullptr;
    long parsed = std::strtol(value, &end, 10);
    if (end == value)
        return fallback;
    if (parsed < INT_MIN)
        return INT_MIN;
    if (parsed > INT_MAX)
        return INT_MAX;
    return (int)parsed;
}

static CKDWORD CKRenderSettingsDwordByName(const char *section, const char *name, CKDWORD fallback,
                                           VxConfiguration *configuration = nullptr)
{
    char value[64] = {0};
    if (!CKRenderSettingsStringByName(section, name, value, (CKDWORD)sizeof(value), configuration))
        return fallback;

    char *end = nullptr;
    unsigned long parsed = std::strtoul(value, &end, 10);
    return (end != value) ? (CKDWORD)parsed : fallback;
}

bool CKRenderSettingsGetString(CKRenderSettingsSection section, const char *name, char *buffer,
                               CKDWORD bufferSize, VxConfiguration *configuration)
{
    return CKRenderSettingsStringByName(CKRenderSettingsSectionName(section), name, buffer, bufferSize,
                                        configuration);
}

bool CKRenderSettingsGetString(CKRenderSettingsSection section, const char *name, XString &value,
                               VxConfiguration *configuration)
{
    value = "";

    char overrideValue[kRenderSettingsOverrideValueSize] = {0};
    const char *sectionName = CKRenderSettingsSectionName(section);
    if (!configuration && !CKRenderCurrentDiagnostics() &&
        CKRenderSettingsOverrideString(sectionName, name, overrideValue, (CKDWORD)sizeof(overrideValue))) {
        value = overrideValue;
        return true;
    }

    VxConfigurationSection *configSection = nullptr;
    if (!sectionName || sectionName[0] == '\0') {
        configSection = (configuration ? configuration : CKRenderSettingsGetConfig())
                            ->GetSubSection(kRenderSettingsSection, TRUE);
    } else {
        char sectionPath[256] = {0};
        if (snprintf(sectionPath, sizeof(sectionPath), "%s.%s", kRenderSettingsSection, sectionName) < 0)
            return false;
        configSection =
            (configuration ? configuration : CKRenderSettingsGetConfig())->GetSubSection(sectionPath, TRUE);
    }
    if (!configSection)
        return false;

    VxConfigurationEntry *entry = configSection->GetEntry(name);
    if (!entry)
        return false;

    value = entry->GetValue();
    return true;
}

bool CKRenderSettingsGetBool(CKRenderSettingsSection section, const char *name, bool fallback,
                             VxConfiguration *configuration)
{
    return CKRenderSettingsBoolByName(CKRenderSettingsSectionName(section), name, fallback, configuration);
}

int CKRenderSettingsGetInt(CKRenderSettingsSection section, const char *name, int fallback,
                           VxConfiguration *configuration)
{
    return CKRenderSettingsIntByName(CKRenderSettingsSectionName(section), name, fallback, configuration);
}

CKDWORD CKRenderSettingsGetDword(CKRenderSettingsSection section, const char *name, CKDWORD fallback,
                                 VxConfiguration *configuration)
{
    return CKRenderSettingsDwordByName(CKRenderSettingsSectionName(section), name, fallback, configuration);
}

CKDWORD CKRenderSettingsGetPixelFormat(CKRenderSettingsSection section, const char *name, CKDWORD fallback,
                                       VxConfiguration *configuration)
{
    char value[64] = {0};
    CKDWORD format = fallback;
    if (!CKRenderSettingsGetString(section, name, value, (CKDWORD)sizeof(value), configuration))
        return fallback;

    format = VxString2PixelFormat(value);
    return format != UNKNOWN_PF ? format : fallback;
}

static CKRenderDiagnosticsConfig CKRenderSettingsReadDiagnostics(VxConfiguration *configuration = nullptr)
{
    CKRenderDiagnosticsConfig config = {};

    const CKRenderSettingsView frameLog =
        CKRenderSettingsView(CKRenderSettingsSection::DebugFrameLog, configuration);
    config.FrameLog.Enabled = frameLog.GetBool("Enabled", false);
    config.FrameLog.CameraAttach = frameLog.GetBool("CameraAttach", false);
    config.FrameLog.PresentSync = frameLog.GetBool("PresentSync", false);
    config.FrameLog.RenderedSceneCamera = frameLog.GetBool("RenderedSceneCamera", false);

    const CKRenderSettingsView drawMap =
        CKRenderSettingsView(CKRenderSettingsSection::DebugDrawMap, configuration);
    config.DrawMap.Enabled = drawMap.GetBool("Enabled", false);
    config.DrawMap.Submits = drawMap.GetBool("Submits", false);
    config.DrawMap.Resources = drawMap.GetBool("Resources", false);
    config.DrawMap.Passes = drawMap.GetBool("Passes", false);
    config.DrawMap.Markers = drawMap.GetBool("Markers", false);
    config.DrawMap.Frame = drawMap.GetBool("Frame", false);
    config.DrawMap.Summary = drawMap.GetBool("Summary", false);

    config.RenderStats.Enabled =
        CKRenderSettingsView(CKRenderSettingsSection::DebugRenderStats, configuration)
            .GetBool("Enabled", false);

    const CKRenderSettingsView frameCostStats =
        CKRenderSettingsView(CKRenderSettingsSection::DebugFrameCostStats, configuration);
    config.FrameCostStats.Enabled = frameCostStats.GetBool("Enabled", false);
    config.FrameCostStats.WarmupFrames = frameCostStats.GetInt("WarmupFrames", 120);
    if (config.FrameCostStats.WarmupFrames < 0)
        config.FrameCostStats.WarmupFrames = 120;
    config.FrameCostStats.SampleFrames = frameCostStats.GetInt("SampleFrames", 600);
    if (config.FrameCostStats.SampleFrames <= 0)
        config.FrameCostStats.SampleFrames = 600;
    if (!frameCostStats.GetString("Output", config.FrameCostStats.Output,
                                  (CKDWORD)sizeof(config.FrameCostStats.Output))) {
        strncpy(config.FrameCostStats.Output, "log", sizeof(config.FrameCostStats.Output) - 1);
        config.FrameCostStats.Output[sizeof(config.FrameCostStats.Output) - 1] = '\0';
    }

    const CKRenderSettingsView ffpStats =
        CKRenderSettingsView(CKRenderSettingsSection::DebugFFPStats, configuration);
    config.FFPStats.Enabled = ffpStats.GetBool("Enabled", false);
    config.FFPStats.UniformHistogram = ffpStats.GetBool("UniformHistogram", false);
    config.FFPStats.Interval = ffpStats.GetInt("Interval", 60);
    if (config.FFPStats.Interval <= 0)
        config.FFPStats.Interval = 60;

    const CKRenderSettingsView ffpLog =
        CKRenderSettingsView(CKRenderSettingsSection::DebugFFPLog, configuration);
    config.FFPLog.DrawLimit = ffpLog.GetInt("DrawLimit", 0);
    config.FFPLog.Real3DLimit = ffpLog.GetInt("Real3DLimit", 0);
    config.FFPLog.Draw3DLimit = ffpLog.GetInt("Draw3DLimit", 0);
    config.FFPLog.PositionTLimit = ffpLog.GetInt("PositionTLimit", 0);
    config.FFPLog.DrawSerialPerFrame = ffpLog.GetBool("DrawSerialPerFrame", false);

    const CKRenderSettingsView meshLog =
        CKRenderSettingsView(CKRenderSettingsSection::DebugMeshLog, configuration);
    config.MeshLog.DrawLimit = meshLog.GetInt("DrawLimit", 0);
    config.MeshLog.HardwareIndexRanges = meshLog.GetBool("HardwareIndexRanges", false);

    return config;
}

const CKRenderDiagnosticsConfig &CKRenderDiagnosticsSettings()
{
    if (const auto *context = CKRenderCurrentDiagnostics()) {
        if (auto *settings = context->Settings(context->Owner))
            return settings->Diagnostics;
    }
    static CKRenderDiagnosticsConfig s_Config = {};
    static CKDWORD s_Generation = 0;

    if (s_Generation != g_RenderSettingsGeneration) {
        s_Config = CKRenderSettingsReadDiagnostics();
        s_Generation = g_RenderSettingsGeneration;
    }
    return s_Config;
}

void CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection section, const char *name,
                                         const char *value, CKRenderSettingsState *state)
{
    if (state && name && *name) {
        XString path(kRenderSettingsSection);
        const char *suffix = CKRenderSettingsSectionName(section);
        if (*suffix)
            path << "." << suffix;
        if (value) {
            XString key = path + "." + name;
            auto *entry = state->Configuration.GetEntry(key.CStr(), TRUE);
            if (entry)
                entry->SetValue(value);
            else
                state->Configuration.AddEntry(path.CStr(), name, value);
        } else
            state->Configuration.DeleteEntry(path.CStr(), name);
        state->Diagnostics = CKRenderSettingsReadDiagnostics(&state->Configuration);
        return;
    }
    if (!name || name[0] == '\0')
        return;

    const char *sectionName = CKRenderSettingsSectionName(section);
    int index = CKRenderSettingsFindOverride(sectionName, name);
    if (!value) {
        if (index >= 0) {
            g_RenderSettingsOverrides[index].Used = false;
            g_RenderSettingsOverrides[index].Section[0] = '\0';
            g_RenderSettingsOverrides[index].Name[0] = '\0';
            g_RenderSettingsOverrides[index].Value[0] = '\0';
            ++g_RenderSettingsGeneration;
        }
        return;
    }

    if (index < 0)
        index = CKRenderSettingsFindFreeOverride();
    if (index < 0)
        return;

    g_RenderSettingsOverrides[index].Used = true;
    strncpy(g_RenderSettingsOverrides[index].Section, sectionName,
            sizeof(g_RenderSettingsOverrides[index].Section) - 1);
    g_RenderSettingsOverrides[index].Section[sizeof(g_RenderSettingsOverrides[index].Section) - 1] = '\0';
    strncpy(g_RenderSettingsOverrides[index].Name, name, sizeof(g_RenderSettingsOverrides[index].Name) - 1);
    g_RenderSettingsOverrides[index].Name[sizeof(g_RenderSettingsOverrides[index].Name) - 1] = '\0';
    strncpy(g_RenderSettingsOverrides[index].Value, value,
            sizeof(g_RenderSettingsOverrides[index].Value) - 1);
    g_RenderSettingsOverrides[index].Value[sizeof(g_RenderSettingsOverrides[index].Value) - 1] = '\0';
    ++g_RenderSettingsGeneration;
}

bool CKRenderSettingsGetOverrideForTests(CKRenderSettingsSection section, const char *name, char *buffer,
                                         CKDWORD bufferSize)
{
    if (!buffer || bufferSize == 0)
        return false;

    buffer[0] = '\0';
    return CKRenderSettingsOverrideString(CKRenderSettingsSectionName(section), name, buffer, bufferSize);
}

void CKRenderSettingsClearOverridesForTests()
{
    for (int i = 0; i < kRenderSettingsOverrideCount; ++i) {
        g_RenderSettingsOverrides[i].Used = false;
        g_RenderSettingsOverrides[i].Section[0] = '\0';
        g_RenderSettingsOverrides[i].Name[0] = '\0';
        g_RenderSettingsOverrides[i].Value[0] = '\0';
    }
    ++g_RenderSettingsGeneration;
}

bool CKRenderSettingsState::Load(const char *filename)
{
    if (!CKRenderSettingsLoadFile(Configuration, filename))
        return false;
    Diagnostics = CKRenderSettingsReadDiagnostics(&Configuration);
    return true;
}

void CKRenderSettingsState::LoadDefaults()
{
    CKRenderDiagnosticScope legacy(nullptr);
    CKRenderSettingsLoad(Configuration);
    for (const auto &override : g_RenderSettingsOverrides) {
        if (!override.Used)
            continue;
        XString section(kRenderSettingsSection);
        if (*override.Section)
            section << "." << override.Section;
        VxConfigurationEntry *entry = Configuration.GetEntry((section + "." + override.Name).CStr(), TRUE);
        if (entry)
            entry->SetValue(override.Value);
        else
            Configuration.AddEntry(section.CStr(), override.Name, override.Value);
    }
    Diagnostics = CKRenderSettingsReadDiagnostics(&Configuration);
}
