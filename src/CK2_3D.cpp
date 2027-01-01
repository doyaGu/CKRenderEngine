#include <stdio.h>
#include <math.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <dlfcn.h>
#endif

#include "CKGlobals.h"
#include "CKPluginManager.h"
#include "CKRasterizerRegistration.h"
#if defined(CKRE_STATIC_GL_RASTERIZER)
#include "CKGLRasterizer.h"
#endif
#if defined(CKRE_STATIC_WEBGPU_RASTERIZER)
#include "CKWebGPURasterizer.h"
#endif
#if defined(CKRE_STATIC_SDL_GPU_RASTERIZER)
#include "CKSdlGpuRasterizer.h"
#endif
#include "CKException.h"
#include "VxWindowFunctions.h"

#include "RCKRenderManager.h"
#include "RCKRenderContext.h"
#include "RCKKinematicChain.h"
#include "RCKMaterial.h"
#include "RCKTexture.h"
#include "RCKMesh.h"
#include "RCKPatchMesh.h"
#include "RCKAnimation.h"
#include "RCKKeyedAnimation.h"
#include "RCKObjectAnimation.h"
#include "RCKLayer.h"
#include "RCKRenderObject.h"
#include "RCK2dEntity.h"
#include "RCK3dEntity.h"
#include "RCKCamera.h"
#include "RCKLight.h"
#include "RCKCurvePoint.h"
#include "RCKCurve.h"
#include "RCK3dObject.h"
#include "RCKSprite3D.h"
#include "RCKCharacter.h"
#include "RCKPlace.h"
#include "RCKGrid.h"
#include "RCKBodyPart.h"
#include "RCKTargetCamera.h"
#include "RCKTargetLight.h"
#include "RCKSprite.h"
#include "RCKSpriteText.h"
#include "CKRenderFrameCostStats.h"
#include "CKRenderContextDiagnostics.h"

#if defined(CKRE_STATIC_RENDER_ENGINE)
#define CKGetPluginInfo CKGet_CK2_3D_PluginInfo
#endif

#define VIRTOOLS_RENDERENGIEN_GUID CKGUID(0xAABCF63, 0)

extern void SetProcessorSpecific_FunctionsPtr();

INSTANCE_HANDLE g_DllHandle = nullptr;
CKBOOL g_EnumerationDone = FALSE;
CKPluginInfo g_PluginInfo;

// Exported for use by RCKRenderManager
XClassArray<CKRasterizerInfo> g_RasterizersInfo;

void ReleaseRasterizers();

static XString CKRenderEngineModulePath()
{
#ifdef _WIN32
    return VxGetModuleFileName((INSTANCE_HANDLE)g_DllHandle);
#else
    Dl_info info;
    if (dladdr((void *)&CKRenderEngineModulePath, &info) && info.dli_fname)
        return info.dli_fname;
#endif

    return "";
}

static const char *CKRenderEngineRasterizerMask(const char *name)
{
#if defined(_WIN32)
    static char buffer[128];
    snprintf(buffer, sizeof(buffer), "*%sRasterizer.dll", name);
    return buffer;
#elif defined(__APPLE__)
    static char buffer[128];
    snprintf(buffer, sizeof(buffer), "*%sRasterizer.dylib", name);
    return buffer;
#else
    static char buffer[128];
    snprintf(buffer, sizeof(buffer), "*%sRasterizer.so", name);
    return buffer;
#endif
}

void RegisterRasterizer(const char *dll) {
    if (!dll || *dll == '\0')
        return;

    VxSharedLibrary sl;
    INSTANCE_HANDLE instance = sl.Load(dll);
    if (!instance)
        return;

    for (CKRasterizerInfo *it = g_RasterizersInfo.Begin(); it != g_RasterizersInfo.End(); ++it) {
        if (it->DllInstance == instance) {
            sl.ReleaseLibrary();
            return;
        }
    }

    CKRST_GETINFO getInfoFunc = (CKRST_GETINFO) sl.GetFunctionPtr("CKRasterizerGetInfo");
    if (!getInfoFunc) {
        sl.ReleaseLibrary();
        return;
    }

    CKRasterizerInfo info;
    getInfoFunc(&info);
    if (info.InterfaceRevision != CKRST_INTERFACE_REVISION ||
        !info.StartFct || !info.CloseFct) {
        sl.ReleaseLibrary();
        return;
    }
    info.DllInstance = instance;
    info.DllName = dll;
    g_RasterizersInfo.PushBack(info);
}

static void RegisterStaticRasterizer(CKRST_GETINFO getInfoFunc, const char *name) {
    if (!getInfoFunc || !name)
        return;

    CKRasterizerInfo info;
    getInfoFunc(&info);
    if (info.InterfaceRevision != CKRST_INTERFACE_REVISION ||
        !info.StartFct || !info.CloseFct) {
        return;
    }

    info.DllInstance = nullptr;
    info.DllName = name;
    g_RasterizersInfo.PushBack(info);
}

static void RegisterNullRasterizer() {
    CKRasterizerInfo info;
    CKNullRasterizerGetInfo(&info);
    info.DllInstance = nullptr;
    info.DllName = "";
    info.Desc = "NULL Rasterizer";
    info.InterfaceRevision = CKRST_INTERFACE_REVISION;
    g_RasterizersInfo.PushBack(info);
}

void EnumerateRasterizers() {
    if (!g_EnumerationDone) {
#if defined(CKRE_STATIC_SDL_GPU_RASTERIZER)
        RegisterStaticRasterizer(CKSdlGpuRasterizerGetInfo, "CKSdlGpuRasterizer");
#endif
#if defined(CKRE_STATIC_GL_RASTERIZER)
        RegisterStaticRasterizer(CKGLRasterizerGetInfo, "CKGLRasterizer");
#endif
#if defined(CKRE_STATIC_WEBGPU_RASTERIZER)
        RegisterStaticRasterizer(CKWebGPURasterizerGetInfo, "CKWebGPURasterizer");
#endif

#if defined(CKRE_ANDROID_RASTERIZER)
        // APK libraries need not have a directory on the filesystem.
        RegisterRasterizer(CKRE_ANDROID_RASTERIZER);
#elif defined(CKRE_DYNAMIC_RENDER_ENGINE)
        XString moduleName = CKRenderEngineModulePath();
        CKPathSplitter ps(moduleName.CStr());

        XString dir = ps.GetDrive();
        dir << ps.GetDir();

        // Every rasterizer plugin in the render engine directory (*Rasterizer.<ext>).
        CKDirectoryParser parser(dir.Str(), CKRenderEngineRasterizerMask(""), TRUE);
        const char *file = parser.GetNextFile();
        while (file != nullptr) {
            RegisterRasterizer(file);
            file = parser.GetNextFile();
        }
#endif

        if (g_RasterizersInfo.Size() == 0)
            RegisterNullRasterizer();

        g_EnumerationDone = TRUE;
    }
}

void InitializeCK2_3D() {
    CKCLASSREGISTERCID(RCKRenderContext, CKCID_OBJECT)
    CKCLASSREGISTERCID(RCKKinematicChain, CKCID_OBJECT)
    CKCLASSREGISTERCID(RCKMaterial, CKCID_BEOBJECT)
    CKCLASSREGISTERCID(RCKTexture, CKCID_BEOBJECT)
    CKCLASSREGISTERCID(RCKMesh, CKCID_BEOBJECT)
    CKCLASSREGISTERCID(RCKPatchMesh, CKCID_MESH)
    CKCLASSREGISTERCID(RCKAnimation, CKCID_SCENEOBJECT)
    CKCLASSREGISTERCID(RCKKeyedAnimation, CKCID_ANIMATION)
    CKCLASSREGISTERCID(RCKObjectAnimation, CKCID_SCENEOBJECT)
    CKCLASSREGISTERCID(RCKLayer, CKCID_OBJECT)
    CKCLASSREGISTERCID(RCKRenderObject, CKCID_BEOBJECT)
    CKCLASSREGISTERCID(RCK2dEntity, CKCID_RENDEROBJECT)
    CKCLASSREGISTERCID(RCK3dEntity, CKCID_RENDEROBJECT)
    CKCLASSREGISTERCID(RCKCamera, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKLight, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKCurvePoint, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKCurve, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCK3dObject, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKSprite3D, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKCharacter, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKPlace, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKGrid, CKCID_3DENTITY)
    CKCLASSREGISTERCID(RCKBodyPart, CKCID_3DOBJECT)
    CKCLASSREGISTERCID(RCKTargetCamera, CKCID_CAMERA)
    CKCLASSREGISTERCID(RCKTargetLight, CKCID_LIGHT)
    CKCLASSREGISTERCID(RCKSprite, CKCID_2DENTITY)
    CKCLASSREGISTERCID(RCKSpriteText, CKCID_SPRITE)
    CKBuildClassHierarchyTable();
}

CKERROR InitInstanceFct(CKContext *context) {
    new RCKRenderManager(context);
    return CK_OK;
}

CKERROR ExitInstanceFct(CKContext *context) {
    // Contexts own their managers; provider libraries belong to the module.
    return CK_OK;
}

PLUGIN_EXPORT CKPluginInfo *CKGetPluginInfo(int) {
    EnumerateRasterizers();
    InitializeCK2_3D();
    SetProcessorSpecific_FunctionsPtr();

    g_PluginInfo.m_Author = "Virtools";
    g_PluginInfo.m_Description = "Default Render Engine";
    g_PluginInfo.m_Extension = "";
    g_PluginInfo.m_Type = CKPLUGIN_RENDERENGINE_DLL;
#ifdef CK_RENDER_MANAGER_WINDOW_VERSION
    g_PluginInfo.m_Version = CK_RENDER_MANAGER_WINDOW_VERSION;
#else
    g_PluginInfo.m_Version = 0x000001;
#endif
    g_PluginInfo.m_InitInstanceFct = InitInstanceFct;
    g_PluginInfo.m_ExitInstanceFct = nullptr; // Rasterizer DLLs belong to the module.
    g_PluginInfo.m_GUID = VIRTOOLS_RENDERENGIEN_GUID;
    g_PluginInfo.m_Summary = "Virtools Default Rendering Engine";
    return &g_PluginInfo;
}

PLUGIN_EXPORT int CK2_3D_FrameCostStatsIsCollecting() {
    return CKRenderFrameCostStatsWantsPlayerTiming() ? 1 : 0;
}

PLUGIN_EXPORT void CK2_3D_FrameCostStatsAddPlayerTiming(double updateUs,
                                                        double inputUs,
                                                        double processUs,
                                                        double renderUs,
                                                        int processRan,
                                                        int renderRan) {
    CKRenderFrameCostStatsAddPlayerTiming(updateUs, inputUs, processUs, renderUs,
                                          processRan ? TRUE : FALSE,
                                          renderRan ? TRUE : FALSE);
}

void ReleaseRasterizers() {
    const int count = g_RasterizersInfo.Size();
    for (int i = 0; i < count; ++i) {
        CKRasterizerInfo &info = g_RasterizersInfo[i];
        if (!info.DllInstance)
            continue;

        VxSharedLibrary sl;
        sl.Attach(info.DllInstance);
        sl.ReleaseLibrary();
        info.DllInstance = nullptr;
    }
}

#if defined(CKRE_DYNAMIC_RENDER_ENGINE)
struct CKRenderEngineModuleLifetime {
    ~CKRenderEngineModuleLifetime() { ReleaseRasterizers(); }
};

// Constructed after the registry, so providers unload before it is destroyed.
static CKRenderEngineModuleLifetime g_RenderEngineModuleLifetime;
#endif

#if defined(CKRE_DYNAMIC_RENDER_ENGINE) && defined(_WIN32)

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID lpReserved) {
    switch (fdwReason) {
    case DLL_PROCESS_ATTACH:
        g_DllHandle = hModule;
        CKInstallExceptionHandler();
        break;
    case DLL_PROCESS_DETACH:
        CKRemoveExceptionHandler();
        break;
    default:
        break;
    }
    return TRUE;
}

#endif // CKRE_DYNAMIC_RENDER_ENGINE && _WIN32

// Context-aware counterparts leave the original unbound diagnostic exports available.
PLUGIN_EXPORT int CK2_3D_FrameCostStatsIsCollectingForContext(CKContext *context) {
    const auto *owner = CKRenderDiagnosticsForContext(context);
    if (!owner) return 0;
    CKRenderDiagnosticScope scope(owner);
    return CKRenderFrameCostStatsWantsPlayerTiming() ? 1 : 0;
}
PLUGIN_EXPORT void CK2_3D_FrameCostStatsAddPlayerTimingForContext(CKContext *context,
    double updateUs, double inputUs, double processUs, double renderUs,
    int processRan, int renderRan) {
    const auto *owner = CKRenderDiagnosticsForContext(context);
    if (!owner) return;
    CKRenderDiagnosticScope scope(owner);
    CKRenderFrameCostStatsAddPlayerTiming(updateUs, inputUs, processUs, renderUs, processRan, renderRan);
}
