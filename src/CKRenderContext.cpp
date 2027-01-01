#include "CKRenderContextDiagnostics.h"
#include "CKRenderProfile.h"
#include "RCKRenderContext.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#include "CKDebugLogger.h"
#include "CKRenderSettings.h"
#include "CKRenderPerfStats.h"
#include "CKRenderFrameCostStats.h"

#include "VxMath.h"
#include "VxIntersect.h"
#include "CKGlobals.h"
#include "CKTimeManager.h"
#include "CKAttributeManager.h"
#include "CKParameterOut.h"
#include "CKRenderManager.h"
#include "CKMaterial.h"
#include "CKTexture.h"
#include "CK2dEntity.h"
#include "CKSprite.h"
#include "CK3dEntity.h"
#include "CKCamera.h"
#include "CKSceneGraph.h"
#include "RCKRenderManager.h"
#include "RCKRenderObject.h"
#include "RCK3dEntity.h"
#include "RCKCamera.h"
#include "RCK2dEntity.h"
#include "RCKMesh.h"
#include "RCKSprite.h"
#include "RCKTexture.h"
#include "RCKMaterial.h"
#include "RCKSprite3D.h"
#include "CKRenderDrawAnnotation.h"
#include "CKMeshDrawScope.h"
#include "CKRasterizerObservation.h"


#include <stdio.h>
#include <string.h>

CK_CLASSID RCKRenderContext::m_ClassID = CKCID_RENDERCONTEXT;

enum CKRenderContextReadbackPurpose {
    CK_READBACK_TEXTURE = 0,
    CK_READBACK_SPRITE,
};

// One outstanding backbuffer readback issued through
// CKRasterizerContext::RequestReadback. Owned by the rasterizer until the
// callback runs; the callback deletes it.
struct CKRenderContextReadback {
    CKRenderContextReadback(RCKRenderContext *owner, CKRenderContextReadbackPurpose purpose)
        : Owner(owner), Next(owner->m_Readbacks), Purpose(purpose), Target(0),
          HasDestination(FALSE), CubeMapFace(0) {
        owner->m_Readbacks = this;
    }

    ~CKRenderContextReadback() {
        if (Owner) {
            CKRenderContextReadback **link = &Owner->m_Readbacks;
            while (*link && *link != this)
                link = &(*link)->Next;
            if (*link)
                *link = Next;
        }
    }

    RCKRenderContext *Owner;
    CKRenderContextReadback *Next;
    CKRenderContextReadbackPurpose Purpose;
    CK_ID Target;
    VxRect Destination;
    CKBOOL HasDestination;
    int CubeMapFace;
};

static float AdjustPerspectiveFov(float Fov, float Aspect, CKCamera *Camera) {
    int width = 4, height = 3;
    if (Camera)
        Camera->GetAspectRatio(width, height);
    const float referenceAspect = width > 0 && height > 0 ? (float)width / height : 4.0f / 3.0f;
    return 2.0f * atan2f(tanf(Fov * 0.5f) * Aspect / referenceAspect, 1.0f);
}

static float ParseSettingFloat(const char *value, float fallback) {
    if (!value || value[0] == '\0')
        return fallback;
    char *end = nullptr;
    const float parsed = (float) strtod(value, &end);
    return end == value ? fallback : parsed;
}

static const CKRECT *VxRectToRegion(const VxRect *rect, CKRECT &region) {
    if (!rect)
        return nullptr;
    region.left = (int) rect->left;
    region.top = (int) rect->top;
    region.right = (int) rect->right;
    region.bottom = (int) rect->bottom;
    return &region;
}

static CKDWORD RasterizerDiagnostic(CKRasterizerContext *context,
                                    CKRST_DIAGNOSTIC diagnostic) {
    if (!context)
        return 0;
    CKRenderStats stats = {};
    context->GetStats(stats);
    return (CKDWORD)stats.Diagnostics[diagnostic];
}

static void Update2dRootRect(CK2dEntity *entity, const VxRect &rect) {
    VxRect current;
    entity->GetRect(current);
    if (current != rect)
        entity->SetRect(rect);
}

CK_CLASSID RCKRenderContext::GetClassID() {
    return m_ClassID;
}

void RCKRenderContext::PreDelete() {
    DetachAll();
    CKObject::PreDelete();
}

void RCKRenderContext::CheckPreDeletion() {
    // IDA: 0x1006d89b
    CKObject::CheckPreDeletion();

    CheckObjectExtents();

    m_RenderedScene->m_Lights.Check();
    m_RenderedScene->m_Cameras.Check();
    m_RenderedScene->m_3DEntities.Check();
    m_RenderedScene->m_2DEntities.Check();

    CKCamera *cam = m_RenderedScene->m_AttachedCamera;
    if (cam && cam->IsToBeDeleted()) {
        m_RenderedScene->m_AttachedCamera = nullptr;
    }
    if (m_Camera && m_Camera->IsToBeDeleted())
        m_Camera = nullptr;
    if (m_TargetTexture && m_TargetTexture->IsToBeDeleted()) {
        // Release the borrowed object even if restoring the window fails.
        m_TargetTexture = nullptr;
        SetRenderTarget(nullptr);
    }
}

int RCKRenderContext::GetMemoryOccupation() {
    int size = CKObject::GetMemoryOccupation() + (sizeof(RCKRenderContext) - sizeof(CKObject));
    size += m_RenderedScene->m_3DEntities.GetMemoryOccupation();
    size += m_RenderedScene->m_Cameras.GetMemoryOccupation();
    size += m_RenderedScene->m_Lights.GetMemoryOccupation();
    if (m_UserDrawPrimitiveData)
        size += sizeof(UserDrawPrimitiveDataClass)
            + m_UserDrawPrimitiveData->m_MaxVertexCount *
                (sizeof(VxVector4) + 3 * sizeof(VxVector) +
                 2 * sizeof(CKDWORD) + CKRST_MAX_STAGES * sizeof(Vx2DVector))
            + m_UserDrawPrimitiveData->m_MaxIndexCount * sizeof(CKWORD);
    return size;
}

CKBOOL RCKRenderContext::IsObjectUsed(CKObject *obj, CK_CLASSID cid) {
    if (CKIsChildClassOf(cid, CKCID_LIGHT) && m_RenderedScene->m_Lights.FindObject(obj))
        return TRUE;
    if (CKIsChildClassOf(cid, CKCID_CAMERA) && m_RenderedScene->m_Cameras.FindObject(obj))
        return TRUE;
    if (CKIsChildClassOf(cid, CKCID_3DENTITY) && m_RenderedScene->m_3DEntities.FindObject(obj))
        return TRUE;
    return CKObject::IsObjectUsed(obj, cid);
}

CKERROR RCKRenderContext::PrepareDependencies(CKDependenciesContext &context) {
    CKERROR err = CKObject::PrepareDependencies(context);
    if (err != CK_OK)
        return err;

    context.GetClassDependencies(CKCID_RENDERCONTEXT);
    if (context.IsInMode(CK_DEPENDENCIES_BUILD)) {
        CK2dEntity *background = Get2dRoot(TRUE);
        background->PrepareDependencies(context);
        CK2dEntity *foreground = Get2dRoot(FALSE);
        foreground->PrepareDependencies(context);
        m_RenderedScene->m_3DEntities.Prepare(context);
        m_RenderedScene->m_Cameras.Prepare(context);
        m_RenderedScene->m_Lights.Prepare(context);
        m_RenderedScene->m_BackgroundMaterial->PrepareDependencies(context);
    }

    return context.FinishPrepareDependencies(this, m_ClassID);
}

void RCKRenderContext::AddObject(CKRenderObject *obj) {
    // Based on IDA at 0x10067c2a
    if (obj && obj->IsRootObject() && !obj->IsInRenderContext(this)) {
        ((RCKRenderObject *) obj)->AddToRenderContext(this);
        m_RenderedScene->AddObject(obj);
    }
}

void RCKRenderContext::AddObjectWithHierarchy(CKRenderObject *obj) {
    // Based on IDA at 0x10067cb5
    if (obj) {
        AddObject(obj);

        if (CKIsChildClassOf(obj, CKCID_3DENTITY)) {
            CK3dEntity *ent = (CK3dEntity *) obj;
            for (int i = 0; i < ent->GetChildrenCount(); ++i) {
                CK3dEntity *child = ent->GetChild(i);
                AddObjectWithHierarchy(child);
            }
        }
    }
}

void RCKRenderContext::RemoveObject(CKRenderObject *obj) {
    // Based on IDA at 0x10067d40
    if (obj && obj->IsInRenderContext(this)) {
        ((RCKRenderObject *) obj)->RemoveFromRenderContext(this);

        // If it's a 3D entity, also clear it from object extents
        if (CKIsChildClassOf(obj, CKCID_3DENTITY)) {
            int count = m_ObjectExtents.Size();
            for (int i = 0; i < count; ++i) {
                if (m_ObjectExtents[i].m_Entity == (CK3dEntity *) obj) {
                    m_ObjectExtents[i].m_Entity = nullptr;
                    break;
                }
            }
        }

        m_RenderedScene->RemoveObject(obj);
    }
}

CKBOOL RCKRenderContext::IsObjectAttached(CKRenderObject *obj) {
    // Based on IDA at 0x10067bf7
    if (!obj)
        return FALSE;
    return obj->IsInRenderContext(this);
}

const XObjectArray &RCKRenderContext::Compute3dRootObjects() {
    // IDA: 0x10067e41
    m_RootObjects.Resize(0);

    // Iterate through scene graph root node children
    CKSceneGraphNode &rootNode = m_RenderManager->m_SceneGraphRootNode;
    for (int i = 0; i < rootNode.m_Children.Size(); ++i) {
        CKSceneGraphNode *child = rootNode.m_Children[i];
        m_RootObjects.PushBack(child->m_Entity->GetID());
    }

    return m_RootObjects;
}

const XObjectArray &RCKRenderContext::Compute2dRootObjects() {
    // IDA: 0x10067ec2
    // Get 2D root entities from both background and foreground
    CK2dEntity *bgRoot = Get2dRoot(TRUE);
    CK2dEntity *fgRoot = Get2dRoot(FALSE);

    int bgCount = bgRoot->GetChildrenCount();
    int fgCount = fgRoot->GetChildrenCount();

    m_RootObjects.Resize(bgCount + fgCount);

    // Add background children
    for (int i = 0; i < bgCount; ++i) {
        CK2dEntity *child = (CK2dEntity *) bgRoot->GetChild(i);
        m_RootObjects[i] = child ? child->GetID() : 0;
    }

    // Add foreground children
    for (int j = 0; j < fgCount; ++j) {
        CK2dEntity *child = (CK2dEntity *) fgRoot->GetChild(j);
        m_RootObjects[bgCount + j] = child ? child->GetID() : 0;
    }

    return m_RootObjects;
}

CK2dEntity *RCKRenderContext::Get2dRoot(CKBOOL background) {
    // IDA: 0x10068053
    RCKRenderManager *rm = (RCKRenderManager *) m_Context->GetRenderManager();
    return background ? rm->m_2DRootBack : rm->m_2DRootFore;
}

void RCKRenderContext::DetachAll() {
    // Based on IDA at 0x10067e01
    m_ObjectExtents.Resize(0);

    m_RenderedScene->DetachAll();
}

void RCKRenderContext::ForceCameraSettingsUpdate() {
    // IDA: 0x10069c2b
    m_RenderedScene->ForceCameraSettingsUpdate();
}

CK_RENDER_FLAGS RCKRenderContext::ResolveRenderFlags(CK_RENDER_FLAGS Flags) const {
    // Original engine treats "use current settings" as "no options in the low 16 bits".
    // This allows passing high-bit flags (e.g. CK_RENDER_PLAYERCONTEXT) without specifying options.
    return ((Flags & CK_RENDER_OPTIONSMASK) == 0)
               ? static_cast<CK_RENDER_FLAGS>(m_RenderFlags)
               : Flags;
}

static bool FrameLogEnabled(CKContext *context) {
#if CKRE_ENABLE_FRAME_DIAGNOSTICS
    return CKRenderDiagnosticsSettings(context).FrameLog.Enabled;
#else
    return false;
#endif
}

static bool PresentSyncLogEnabled() {
#if CKRE_ENABLE_FRAME_DIAGNOSTICS
    return CKRenderDiagnosticsSettings().FrameLog.PresentSync;
#else
    return false;
#endif
}

static bool CameraAttachLogEnabled(CKContext *context) {
#if CKRE_ENABLE_FRAME_DIAGNOSTICS
    return CKRenderDiagnosticsSettings(context).FrameLog.CameraAttach;
#else
    return false;
#endif
}

static CK_RENDER_FLAGS ApplyFrameRateLimitOptions(CK_RENDER_FLAGS Flags, CKTimeManager *TimeManager) {
    if (!TimeManager)
        return Flags;

    const CKDWORD frameRateMode = TimeManager->GetLimitOptions() & CK_FRAMERATE_MASK;
    CK_RENDER_FLAGS resolved = Flags;
    if (frameRateMode & CK_FRAMERATE_SYNC) {
        resolved = static_cast<CK_RENDER_FLAGS>(resolved | CK_RENDER_WAITVBL);
    } else if (frameRateMode & CK_FRAMERATE_FREE) {
        resolved = static_cast<CK_RENDER_FLAGS>(resolved & ~CK_RENDER_WAITVBL);
    }

    int &s_PresentSyncLogCount = CKRenderContextLogLimits().PresentSync;
    if (PresentSyncLogEnabled() && s_PresentSyncLogCount < 64) {
        CK_LOG_FMT("PresentSync",
                   "limitOptions=0x%X frameRateMode=0x%X inputFlags=0x%X resolvedFlags=0x%X waitVbl=%d",
                   TimeManager->GetLimitOptions(), frameRateMode, Flags, resolved,
                   (resolved & CK_RENDER_WAITVBL) ? 1 : 0);
        ++s_PresentSyncLogCount;
    }
    return resolved;
}

static void LogPresentFrameRateState(const char *stage, CK_RENDER_FLAGS inputFlags, CK_RENDER_FLAGS resolvedFlags,
                                     CKTimeManager *timeManager) {
    if (!PresentSyncLogEnabled())
        return;

    int &s_PresentFrameLogCount = CKRenderContextLogLimits().PresentFrames;
    if (s_PresentFrameLogCount >= 64)
        return;

    const CKDWORD limitOptions = timeManager ? timeManager->GetLimitOptions() : 0;
    const CKDWORD frameRateMode = limitOptions & CK_FRAMERATE_MASK;
    const float frameRateLimit = timeManager ? timeManager->GetFrameRateLimit() : 0.0f;
    CK_LOG_FMT("PresentSync",
               "%s limitOptions=0x%X frameRateMode=0x%X frameRateLimit=%.3f inputFlags=0x%X resolvedFlags=0x%X waitVbl=%d",
               stage ? stage : "?", limitOptions, frameRateMode, frameRateLimit, inputFlags, resolvedFlags,
               (resolvedFlags & CK_RENDER_WAITVBL) ? 1 : 0);
    ++s_PresentFrameLogCount;
}

void RCKRenderContext::ExecutePreRenderCallbacks() {
    // IDA: CKRenderedScene::Draw at 0x100704ae line 146-158
    // Executes m_PreRenderCallBacks.m_PreCallBacks
    m_PreRenderCallBacks.ExecutePreCallbacks(this, FALSE);
}

void RCKRenderContext::ExecutePostRenderCallbacks(CKBOOL beforeTransparent) {
    // IDA: CKRenderedScene::Draw
    // - BeforeTransparent=TRUE: m_PostRenderCallBacks.m_PostCallBacks (line 180-192)
    // - BeforeTransparent=FALSE: m_PreRenderCallBacks.m_PostCallBacks (line 205-217)
    if (beforeTransparent) {
        m_PostRenderCallBacks.ExecutePostCallbacks(this, FALSE);
    } else {
        m_PreRenderCallBacks.ExecutePostCallbacks(this, FALSE);
    }
}

void RCKRenderContext::ExecutePostSpriteCallbacks() {
    // IDA: CKRenderedScene::Draw at 0x100704ae line 244-256
    // Executes m_PostSpriteRenderCallBacks.m_PostCallBacks
    m_PostSpriteRenderCallBacks.ExecutePostCallbacks(this, FALSE);
}

void RCKRenderContext::LoadPVInformationTexture() {
    // Native 0x1006A4D4 loads the publisher watermark from Win32 module bitmap
    // resources. The portable engine has no corresponding evaluation overlay.
    m_PVInformation = m_Context->GetPVInformation();
}

void RCKRenderContext::DrawPVInformationWatermark() {
    // Native 0x1006A690 draws the unsupported publisher watermark overlay.
}

void RCKRenderContext::AppendStateOnOffLine(CKBOOL on) {
    m_StateString += on ? "On\n" : "Off\n";
}

void RCKRenderContext::AppendStateUIntLine(CKDWORD value) {
    XString tmp;
    tmp.Format("%u\n", (unsigned) value);
    m_StateString += tmp;
}

void RCKRenderContext::AppendStateEnumLine(CKDWORD value, const char *const *table, int tableSize) {
    if ((int) value >= 0 && (int) value < tableSize && table[value]) {
        m_StateString += table[value];
    } else {
        AppendStateUIntLine(value);
    }
}

void RCKRenderContext::FillStateString() {
    // IDA: 0x1006e40c
    m_StateString = "Render States\n\n";
    if (!m_RasterizerContext)
        return;

    static const char *const kFillMode[] = {"\n", "Point\n", "Wireframe\n", "Solid\n"};
    static const char *const kShadeMode[] = {"\n", "Flat\n", "Gouraud\n", "Phong\n"};
    static const char *const kCullMode[] = {"\n", "None\n", "CW\n", "CCW\n"};

    static const char *const kCmpFunc[] = {
        "\n",
        "Never\n",
        "Less\n",
        "Equal\n",
        "LessEqual\n",
        "Greater\n",
        "NotEqual\n",
        "GreaterEqual\n",
        "Always\n",
    };

    static const char *const kBlendMode[] = {
        "\n",
        "Zero\n",
        "One\n",
        "SrcColor\n",
        "InvSrcColor\n",
        "SrcAlpha\n",
        "InvSrcAlpha\n",
        "DestAlpha\n",
        "InvDestAlpha\n",
        "DestColor\n",
        "InvDestColor\n",
        "SrcAlphaSat\n",
        "BothSrcAlpha\n",
        "BothInvSrcAlpha\n",
    };

    static const char *const kFogMode[] = {"None\n", "Exp\n", "Exp2\n", "Linear\n"};
    static const char *const kStencilOp[] = {
        "\n",
        "Keep\n",
        "Zero\n",
        "Replace\n",
        "IncrSat\n",
        "DecrSat\n",
        "Invert\n",
        "Incr\n",
        "Decr\n",
    };

    m_StateString += "Clipping : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_CLIPPING) != 0);

    m_StateString += "Lighting : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_LIGHTING) != 0);

    m_StateString += "Antialias : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_ANTIALIAS) != 0);

    m_StateString += "Perspective Tex : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_TEXTUREPERSPECTIVE) != 0);

    m_StateString += "Fill Mode : ";
    AppendStateEnumLine(GetState(VXRENDERSTATE_FILLMODE), kFillMode, (int) (sizeof(kFillMode) / sizeof(kFillMode[0])));

    m_StateString += "Shade Mode : ";
    AppendStateEnumLine(GetState(VXRENDERSTATE_SHADEMODE), kShadeMode, (int) (sizeof(kShadeMode) / sizeof(kShadeMode[0])));

    m_StateString += "Cull Mode : ";
    AppendStateEnumLine(GetState(VXRENDERSTATE_CULLMODE), kCullMode, (int) (sizeof(kCullMode) / sizeof(kCullMode[0])));

    if (GetState(VXRENDERSTATE_ZENABLE) != 0) {
        m_StateString += "ZWrite : ";
        AppendStateOnOffLine(GetState(VXRENDERSTATE_ZWRITEENABLE) != 0);

        m_StateString += "Z Cmp Function : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_ZFUNC), kCmpFunc, (int) (sizeof(kCmpFunc) / sizeof(kCmpFunc[0])));

        m_StateString += "Zbias : ";
        AppendStateUIntLine(GetState(VXRENDERSTATE_ZBIAS));
    }

    if (GetState(VXRENDERSTATE_ALPHATESTENABLE) != 0) {
        m_StateString += "Alpha Cmp Func : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_ALPHAFUNC), kCmpFunc, (int) (sizeof(kCmpFunc) / sizeof(kCmpFunc[0])));

        m_StateString += "Alpha Ref Value : ";
        AppendStateUIntLine(GetState(VXRENDERSTATE_ALPHAREF));
    }

    m_StateString += "Dithering : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_DITHERENABLE) != 0);

    if (GetState(VXRENDERSTATE_ALPHABLENDENABLE) != 0) {
        m_StateString += "Alpha Blending : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_SRCBLEND), kBlendMode, (int) (sizeof(kBlendMode) / sizeof(kBlendMode[0])));
        m_StateString += "->";
        AppendStateEnumLine(GetState(VXRENDERSTATE_DESTBLEND), kBlendMode, (int) (sizeof(kBlendMode) / sizeof(kBlendMode[0])));
    }

    if (GetState(VXRENDERSTATE_FOGENABLE) != 0) {
        m_StateString += "Fog : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_FOGPIXELMODE), kFogMode, (int) (sizeof(kFogMode) / sizeof(kFogMode[0])));
    }

    if (GetState(VXRENDERSTATE_SPECULARENABLE) != 0) {
        m_StateString += "Specular : ";
        m_StateString += (GetState(VXRENDERSTATE_LOCALVIEWER) != 0) ? "Local Viewer\n" : "Infinite\n";
    }

    m_StateString += "Edge Antialias : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_EDGEANTIALIAS) != 0);

    if (GetState(VXRENDERSTATE_STENCILENABLE) != 0) {
        m_StateString += "Stencil Fail : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_STENCILFAIL), kStencilOp, (int) (sizeof(kStencilOp) / sizeof(kStencilOp[0])));

        m_StateString += "Stencil Zfail : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_STENCILZFAIL), kStencilOp, (int) (sizeof(kStencilOp) / sizeof(kStencilOp[0])));

        m_StateString += "Stencil Pass : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_STENCILPASS), kStencilOp, (int) (sizeof(kStencilOp) / sizeof(kStencilOp[0])));

        m_StateString += "Stencil Cmp Func : ";
        AppendStateEnumLine(GetState(VXRENDERSTATE_STENCILFUNC), kCmpFunc, (int) (sizeof(kCmpFunc) / sizeof(kCmpFunc[0])));

        m_StateString += "Stencil Ref Value : ";
        AppendStateUIntLine(GetState(VXRENDERSTATE_STENCILREF));

        m_StateString += "Stencil Mask : ";
        AppendStateUIntLine(GetState(VXRENDERSTATE_STENCILMASK));

        m_StateString += "Stencil Write Mask : ";
        AppendStateUIntLine(GetState(VXRENDERSTATE_STENCILWRITEMASK));
    }

    m_StateString += "Normal Normalize : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_NORMALIZENORMALS) != 0);

    m_StateString += "Clip Planes Enable : ";
    AppendStateUIntLine(GetState(VXRENDERSTATE_CLIPPLANEENABLE));

    m_StateString += "Inverse Winding : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_INVERSEWINDING) != 0);

    m_StateString += "Texture Target : ";
    AppendStateOnOffLine(GetState(VXRENDERSTATE_TEXTURETARGET) != 0);
}

CKERROR RCKRenderContext::Clear(CK_RENDER_FLAGS Flags, CKDWORD Stencil) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    CK_RENDER_FLAGS inputFlags = ResolveRenderFlags(Flags);
    if (inputFlags & CK_RENDER_SKIPALL)
        return CK_OK;
    CK_FRAME_COST_DECLARE_COLLECTING(frameCostCollecting);
    CK_FRAME_COST_DECLARE_SECTION_START(frameCostStart, frameCostCollecting);
    const bool frameLog = FrameLogEnabled(m_Context);
    if (frameLog)
        CK_LOG("Clear", "enter");
    if (!m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;

    CKTimeManager *timeManager = m_Context ? m_Context->GetTimeManager() : nullptr;
    CK_RENDER_FLAGS renderFlags = ApplyFrameRateLimitOptions(inputFlags, timeManager);

    if (!(renderFlags & (CK_RENDER_CLEARBACK | CK_RENDER_CLEARZ | CK_RENDER_CLEARSTENCIL)))
        return CK_OK;

    CKDWORD clearFlags = 0;
    if (renderFlags & CK_RENDER_CLEARBACK) clearFlags |= CKRST_CTXCLEAR_COLOR;
    if (renderFlags & CK_RENDER_CLEARZ) clearFlags |= CKRST_CTXCLEAR_DEPTH;
    if (renderFlags & CK_RENDER_CLEARSTENCIL) {
        clearFlags |= CKRST_CTXCLEAR_STENCIL;
        m_StencilFreeMask = Stencil;
    }

    CKDWORD clearColor = 0;
    if (frameLog)
        CK_LOG("Clear", "getting background material");
    if (!m_RenderedScene) {
        CK_LOG("Clear", "m_RenderedScene is NULL!");
        return CKERR_INVALIDRENDERCONTEXT;
    }
    CKMaterial *backgroundMaterial = m_RenderedScene->GetBackgroundMaterial();
    CKTexture *backgroundTexture = (backgroundMaterial && (renderFlags & CK_RENDER_CLEARBACK))
                                      ? backgroundMaterial->GetTexture() : nullptr;
    if (backgroundMaterial && (renderFlags & CK_RENDER_CLEARBACK)) {
        clearColor = RGBAFTOCOLOR(&backgroundMaterial->GetDiffuse());
    }
    if (backgroundTexture)
        clearFlags &= ~CKRST_CTXCLEAR_COLOR;

    // Outside a scene this becomes the frame's first pass; inside a scene
    // (ShadowStencil clears the stencil from a post-opaque callback) the
    // rasterizer clears at the call position.
    if (frameLog)
        CK_LOG("Clear", "rasterizer Clear");
    // The ordinary clear covers the target. CLEARVIEWPORT preserves the
    // rasterizer's active viewport, including direct callback viewport writes.
    CKRECT targetRect = {0, 0, GetWidth(), GetHeight()};
    const CKBOOL viewportOnly = (renderFlags & CK_RENDER_CLEARVIEWPORT) != 0;
    if (clearFlags && !m_RasterizerContext->Clear(clearFlags, clearColor, 1.0f, Stencil,
                                    viewportOnly ? 0 : 1, viewportOnly ? nullptr : &targetRect))
        return CKERR_INVALIDOPERATION;

    if (backgroundTexture) {
        // Native Clear draws the background texture as an opaque screen quad.
        // The portable rasterizer needs a scene around this standalone draw;
        // a Clear from inside DrawScene already has an active scene.
        const CKBOOL ownScene = m_DrawSceneCalls == 0;
        if (ownScene && !m_RasterizerContext->BeginScene())
            return CKERR_INVALIDOPERATION;
        CKRenderContextStateGuard state(m_RasterizerContext);
        CKViewportData viewport = m_ViewportData;
        if (!viewportOnly) {
            viewport.ViewX = viewport.ViewY = 0;
            viewport.ViewWidth = GetWidth();
            viewport.ViewHeight = GetHeight();
        }
        CKBOOL ready = viewportOnly || m_RasterizerContext->SetViewport(&viewport);
        ready = ready && backgroundTexture->SetAsCurrent(this, FALSE, 0);
        const VXRENDERSTATETYPE states[] = {
            VXRENDERSTATE_LIGHTING, VXRENDERSTATE_SPECULARENABLE,
            VXRENDERSTATE_ZENABLE, VXRENDERSTATE_ZWRITEENABLE,
            VXRENDERSTATE_CLIPPING, VXRENDERSTATE_ALPHABLENDENABLE,
            VXRENDERSTATE_ALPHATESTENABLE, VXRENDERSTATE_FILLMODE,
            VXRENDERSTATE_SHADEMODE, VXRENDERSTATE_CULLMODE,
        };
        const CKDWORD values[] = {0, 0, 0, 0, 0, 0, 0, 3, 2, 1};
        for (int i = 0; ready && i < (int)(sizeof(states) / sizeof(states[0])); ++i)
            ready = m_RasterizerContext->SetRenderState(states[i], values[i]);
        ready = ready && m_RasterizerContext->ResetTextureStages(1, CKRST_MAX_TEXTURE_STAGES - 1);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_OP, CKRST_TOP_SELECTARG1);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_ARG1, CKRST_TA_TEXTURE);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_AOP, CKRST_TOP_SELECTARG1);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_AARG1, CKRST_TA_TEXTURE);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_TEXCOORDINDEX, 0);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_TEXTURETRANSFORMFLAGS, 0);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_MINFILTER, VXTEXTUREFILTER_LINEAR);
        ready = ready && m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_MAGFILTER, VXTEXTUREFILTER_LINEAR);
        VxVector4 positions[4];
        positions[0].Set(0, 0, 0, 1);
        positions[1].Set((float)GetWidth(), 0, 0, 1);
        positions[2].Set((float)GetWidth(), (float)GetHeight(), 0, 1);
        positions[3].Set(0, (float)GetHeight(), 0, 1);
        const Vx2DVector coordinates[4] = {Vx2DVector(0, 0), Vx2DVector(1, 0), Vx2DVector(1, 1), Vx2DVector(0, 1)};
        const CKDWORD colors[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        VxDrawPrimitiveData data = {};
        data.Flags = (CKRST_DPFLAGS)(CKRST_DP_TR_VCST & ~(CKRST_DP_TRANSFORM | CKRST_DP_SPECULAR));
        data.VertexCount = 4;
        data.PositionPtr = positions; data.PositionStride = sizeof(VxVector4);
        data.ColorPtr = const_cast<CKDWORD *>(colors); data.ColorStride = sizeof(CKDWORD);
        data.TexCoordPtr = const_cast<Vx2DVector *>(coordinates); data.TexCoordStride = sizeof(Vx2DVector);
        const CKBOOL submitted = ready && m_RasterizerContext->DrawPrimitive(VX_TRIANGLEFAN, nullptr, 4, &data);
        const CKBOOL stateRestored = state.Restore();
        const CKBOOL restored = viewportOnly || m_RasterizerContext->SetViewport(&m_ViewportData);
        const CKBOOL ended = !ownScene || m_RasterizerContext->EndScene();
        if (!submitted || !stateRestored || !restored || !ended)
            return CKERR_INVALIDOPERATION;
    }

    if (frameLog)
        CK_LOG("Clear", "done");
    CK_FRAME_COST_ADD_SECTION_FROM_START(CKRFCS_CLEAR, frameCostStart);
    return CK_OK;
}

CKERROR RCKRenderContext::DrawScene(CK_RENDER_FLAGS Flags) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    CK_RENDER_FLAGS inputFlags = ResolveRenderFlags(Flags);
    if (inputFlags & CK_RENDER_SKIPALL)
        return CK_OK;
    CKRE_PROFILE_SCOPE("CKRE.CK3D.DrawScene");
    CK_FRAME_COST_DECLARE_COLLECTING(frameCostCollecting);
    CK_FRAME_COST_DECLARE_SECTION_START(frameCostStart, frameCostCollecting);
    const bool frameLog = FrameLogEnabled(m_Context);
    if (frameLog)
        CK_LOG("DrawScene", "enter");
    if (!m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;

    SetProjectionFlags(inputFlags);
    CKTimeManager *timeManager = m_Context ? m_Context->GetTimeManager() : nullptr;
    CK_RENDER_FLAGS renderFlags = ApplyFrameRateLimitOptions(inputFlags, timeManager);
    if ((renderFlags & CK_RENDER_SKIPDRAWSCENE) != 0)
        return CK_OK;

    ++m_DrawSceneCalls;
    memset(&m_Stats, 0, sizeof(VxStats));
    m_Stats.SmoothedFps = m_SmoothedFps;

    if (!(renderFlags & CK_RENDER_DONOTUPDATEEXTENTS)) {
        m_ObjectExtents.Resize(0);
    }

    if (frameLog)
        CK_LOG("DrawScene", "calling m_RenderedScene->Draw");
    CKERROR err = m_RenderedScene->Draw(renderFlags);
    if (frameLog)
        CK_LOG("DrawScene", "done");

    --m_DrawSceneCalls;

    CK_FRAME_COST_ADD_SECTION_FROM_START(CKRFCS_DRAW_SCENE, frameCostStart);
    return err;
}

CKERROR RCKRenderContext::BackToFront(CK_RENDER_FLAGS Flags) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    CK_RENDER_FLAGS inputFlags = ResolveRenderFlags(Flags);
    if (inputFlags & CK_RENDER_SKIPALL)
        return CK_OK;
    CKRE_PROFILE_SCOPE("CKRE.CK3D.Present");
    // IDA: 0x1006abdd
    if (m_DeviceDestroying)
        return CK_OK;
    if (!m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;

    CKTimeManager *timeManager = m_Context ? m_Context->GetTimeManager() : nullptr;
    CK_RENDER_FLAGS renderFlags = ApplyFrameRateLimitOptions(inputFlags, timeManager);

    // Check if we need to do back-to-front or have render target
    if (!(renderFlags & CK_RENDER_DOBACKTOFRONT) && !m_TargetTexture)
        return CK_OK;

    // Screen dump functionality (Ctrl+Alt+F10)
    // VK_CONTROL=17, VK_MENU(Alt)=18, VK_F10=121
#if defined(_WIN32)
    if (m_RenderManager->m_EnableScreenDump.Value &&
        GetAsyncKeyState(VK_CONTROL) &&
        GetAsyncKeyState(VK_MENU) &&
        GetAsyncKeyState(VK_F10)) {
        DumpToFile("\\CKScreenShot_Color.bmp", nullptr, VXBUFFER_BACKBUFFER);
        DumpToFile("\\CKScreenShot_Depth.bmp", nullptr, VXBUFFER_ZBUFFER);
        DumpToFile("\\CKScreenShot_Stencil.bmp", nullptr, VXBUFFER_STENCILBUFFER);
        // Wait for keys to be released
        while (GetAsyncKeyState(VK_F10)) {}
        while (GetAsyncKeyState(VK_CONTROL)) {}
        while (GetAsyncKeyState(VK_MENU)) {}
    }
#endif

    if (!m_TargetTexture) {
        // PV Information watermark handling
        if (m_Context->IsPlaying()) {
            if (m_Context->GetPVInformation() != m_PVInformation) {
                LoadPVInformationTexture();
            }
            if (m_PVInformation) {
                DrawPVInformationWatermark();
            }
        }
    }

    // Present. With a texture target the rasterizer keeps the window contents
    // so later draws in this Virtools frame can sample the texture.
    const CKBOOL waitVbl = (renderFlags & CK_RENDER_WAITVBL) != 0;
    if (!m_TargetTexture)
        LogPresentFrameRateState("BackToFront", inputFlags, renderFlags, timeManager);
    CK_FRAME_COST_DECLARE_COLLECTING(frameCostCollecting);
    CK_FRAME_COST_DECLARE_SECTION_START(frameCostStart, frameCostCollecting);
    const CKBOOL presented = m_RasterizerContext->BackToFront(waitVbl);
    CK_FRAME_COST_ADD_SECTION_FROM_START(CKRFCS_END_FRAME, frameCostStart);
    if (!presented) {
        const CKERROR deviceStatus = m_RasterizerContext->GetDeviceStatus();
        return deviceStatus != CK_OK ? deviceStatus : CKERR_INVALIDOPERATION;
    }

    const CKBOOL rejectedDraws = RejectedDrawCount() != 0;
    m_FrameRejectBaseline = RasterizerDiagnostic(
        m_RasterizerContext, CKRST_DIAG_REJECT_UNSUPPORTED_STATE);
    if (m_FrameRenderError != CK_OK)
        return m_FrameRenderError;
    if (rejectedDraws)
        return CKERR_INVALIDOPERATION;

    return CK_OK;
}

CKERROR RCKRenderContext::Render(CK_RENDER_FLAGS Flags) {
    if (m_WindowDetached)
        return CKERR_INVALIDRENDERCONTEXT;
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    CKRE_PROFILE_SCOPE("CKRE.CK3D.Render");
    CK_RENDER_FLAGS inputFlags = ResolveRenderFlags(Flags);
    // Snapshot the borrowed slot: removing/replacing it during the callback
    // affects only subsequent invocations.
    const CK_RENDEROPTIONSCALLBACK callback = m_RenderOptionsCallBack;
    void *const argument = m_RenderOptionsArgument;
    if (callback) {
        callback(this, &inputFlags, argument);
        inputFlags = ResolveRenderFlags(inputFlags);
    }
    if (inputFlags & CK_RENDER_SKIPALL)
        return CK_OK;
    // IDA: 0x1006948e
    VxTimeProfiler profiler;

    if (!m_Active)
        return CKERR_RENDERCONTEXTINACTIVE;
    if (!m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;
    if (m_ViewportData.ViewWidth <= 0 || m_ViewportData.ViewHeight <= 0)
        return CK_OK;

    // Resolve flags and normalize present sync from CK_FRAMERATE_LIMITS.
    CK_RENDER_FLAGS renderFlags = ApplyFrameRateLimitOptions(
        inputFlags, m_Context ? m_Context->GetTimeManager() : nullptr);

    // Prepare cameras for rendering
    PrepareCameras(renderFlags);
    m_Camera = nullptr;

    // IDA: Check for camera plane master attribute ("1CamPl8ne4SterCube2Rend")
    // This looks up an attribute on the attached camera to find a master camera.
    if (m_RenderedScene && m_RenderedScene->m_AttachedCamera) {
        CKAttributeManager *attrManager = m_Context->GetAttributeManager();
        if (attrManager) {
            CKAttributeType attrType = attrManager->GetAttributeTypeByName("1CamPl8ne4SterCube2Rend");
            CKParameterOut *attrParam = m_RenderedScene->m_AttachedCamera->GetAttributeParameter(attrType);
            if (attrParam) {
                CKDWORD *pCameraId = (CKDWORD *) attrParam->GetReadDataPtr(FALSE);
                if (pCameraId) {
                    CKObject *cameraObj = m_Context->GetObject(*pCameraId);
                    if (cameraObj && CKIsChildClassOf(cameraObj, CKCID_CAMERA)) {
                        m_Camera = (RCKCamera *) cameraObj;
                    }
                }
            }
        }
    }

    // Native stereo requires an eye-buffer selector and a driver capability.
    // The portable interface supplies neither, so this context renders one
    // mono view; drawing twice into the same target would not provide stereo.
    CKERROR err = CK_OK;

    const bool frameLog = FrameLogEnabled(m_Context);
    if (frameLog)
        CK_LOG("Render", "about to Clear");
    err = Clear(renderFlags);
    if (err != CK_OK)
        return err;

    if (frameLog)
        CK_LOG("Render", "about to DrawScene");
    err = DrawScene(renderFlags);
    if (err != CK_OK)
        return err;
    if (frameLog)
        CK_LOG("Render", "DrawScene done");

    // FPS calculation
    ++m_TimeFpsCalc;
    float elapsed = m_RenderTimeProfiler.Current();
    if (elapsed >= 1000.0f) {
        float fps = (float) m_TimeFpsCalc * 1000.0f / elapsed;
        m_RenderTimeProfiler.Reset();
        m_TimeFpsCalc = 0;
        // Smooth FPS: 90% new value + 10% old value
        m_SmoothedFps = fps * 0.9f + m_SmoothedFps * 0.1f;
        m_Stats.SmoothedFps = m_SmoothedFps;
    }

    err = BackToFront(renderFlags);
    if (err != CK_OK)
        return err;

    // Handle extents tracking (when CK_RENDER_DONOTUPDATEEXTENTS flag is set)
    // Note: This stores render extent info, not object picking extents
    if ((renderFlags & CK_RENDER_DONOTUPDATEEXTENTS) != 0) {
        CKRenderExtents extents;
        extents.m_Rect = VxRect();
        GetViewRect(extents.m_Rect);
        extents.m_Flags = (CKDWORD) renderFlags; // Store flags
        extents.m_Camera = GetAttachedCamera() ? GetAttachedCamera()->GetID() : 0;
        m_Extents.PushBack(extents);
    }

    // Add profile time
    float profileTime = profiler.Current();
    m_Context->AddProfileTime(CK_PROFILE_RENDERTIME, profileTime);

    return CK_OK;
}

CKBOOL RCKRenderContext::SetRenderOptionsCallBack(CK_RENDEROPTIONSCALLBACK Function, void *Argument) {
    if (!Function)
        return FALSE;
    if (m_RenderOptionsCallBack)
        return m_RenderOptionsCallBack == Function && m_RenderOptionsArgument == Argument;
    m_RenderOptionsCallBack = Function;
    m_RenderOptionsArgument = Argument;
    return TRUE;
}

CKBOOL RCKRenderContext::RemoveRenderOptionsCallBack(CK_RENDEROPTIONSCALLBACK Function, void *Argument) {
    if (!Function)
        return FALSE;
    if (!m_RenderOptionsCallBack)
        return TRUE;
    if (m_RenderOptionsCallBack != Function || m_RenderOptionsArgument != Argument)
        return FALSE;
    m_RenderOptionsCallBack = nullptr;
    m_RenderOptionsArgument = nullptr;
    return TRUE;
}

void RCKRenderContext::AddPreRenderCallBack(CK_RENDERCALLBACK Function, void *Argument, CKBOOL Temporary) {
    m_PreRenderCallBacks.AddPreCallback((void *) Function, Argument, Temporary, m_RenderManager);
}

void RCKRenderContext::RemovePreRenderCallBack(CK_RENDERCALLBACK Function, void *Argument) {
    m_PreRenderCallBacks.RemovePreCallback((void *) Function, Argument);
}

void RCKRenderContext::AddPostRenderCallBack(CK_RENDERCALLBACK Function, void *Argument, CKBOOL Temporary, CKBOOL BeforeTransparent) {
    // IDA: 0x1006ba31 - BeforeTransparent selects which container to use:
    // BeforeTransparent=TRUE -> m_PostRenderCallBacks (0x6C)
    // BeforeTransparent=FALSE -> m_PreRenderCallBacks (0x50)
    if (BeforeTransparent) {
        m_PostRenderCallBacks.AddPostCallback((void *) Function, Argument, Temporary, m_RenderManager);
    } else {
        m_PreRenderCallBacks.AddPostCallback((void *) Function, Argument, Temporary, m_RenderManager);
    }
}

void RCKRenderContext::RemovePostRenderCallBack(CK_RENDERCALLBACK Function, void *Argument) {
    // IDA: 0x1006ba88 - remove from both containers.
    m_PreRenderCallBacks.RemovePostCallback((void *) Function, Argument);
    m_PostRenderCallBacks.RemovePostCallback((void *) Function, Argument);
}

void RCKRenderContext::AddPostSpriteRenderCallBack(CK_RENDERCALLBACK Function, void *Argument, CKBOOL Temporary) {
    // IDA: 0x1006babb - uses m_PostSpriteRenderCallBacks at offset 0x88
    m_PostSpriteRenderCallBacks.AddPostCallback((void *) Function, Argument, Temporary, m_RenderManager);
}

void RCKRenderContext::RemovePostSpriteRenderCallBack(CK_RENDERCALLBACK Function, void *Argument) {
    // IDA: 0x1006baec - uses m_PostSpriteRenderCallBacks
    m_PostSpriteRenderCallBacks.RemovePostCallback((void *) Function, Argument);
}

VxDrawPrimitiveData *RCKRenderContext::GetDrawPrimitiveStructure(CKRST_DPFLAGS Flags, int VertexCount) {
    // IDA: 0x1006bc74
    // The portable interface supplies CPU streams. Do not advertise a native
    // vertex-buffer lock when no vertex buffer has actually been acquired.
    m_DpFlags = 0;
    m_VertexBufferIndex = 0;
    m_StartIndex = -1;
    m_VertexBufferCount = 0;
    return m_UserDrawPrimitiveData->GetStructure(
        static_cast<CKRST_DPFLAGS>(Flags & ~CKRST_DP_VBUFFER), VertexCount);
}

CKWORD *RCKRenderContext::GetDrawPrimitiveIndices(int IndicesCount) {
    // IDA: 0x1006bf52 - uses UserDrawPrimitiveDataClass::GetIndices
    return m_UserDrawPrimitiveData->GetIndices(IndicesCount);
}

void RCKRenderContext::Transform(VxVector *Dest, VxVector *Src, CK3dEntity *Ref) {
    if (!Src || !Dest) return;

    if (Ref)
        SetWorldTransformationMatrix(Ref->GetWorldMatrix());
    const VxMatrix &world = m_WorldMatrix;
    VxMatrix wvp;
    VxMatrix vp;
    Vx3DMultiplyMatrix4(vp, m_ProjectionMatrix, m_ViewMatrix);
    Vx3DMultiplyMatrix4(wvp, vp, world);

    VxVector4 clip;
    clip.x = Src->x * wvp[0][0] + Src->y * wvp[1][0] + Src->z * wvp[2][0] + wvp[3][0];
    clip.y = Src->x * wvp[0][1] + Src->y * wvp[1][1] + Src->z * wvp[2][1] + wvp[3][1];
    clip.z = Src->x * wvp[0][2] + Src->y * wvp[1][2] + Src->z * wvp[2][2] + wvp[3][2];
    clip.w = Src->x * wvp[0][3] + Src->y * wvp[1][3] + Src->z * wvp[2][3] + wvp[3][3];

    if (clip.w != 0.0f) {
        float invW = 1.0f / clip.w;
        float ndcX = clip.x * invW;
        float ndcY = clip.y * invW;
        Dest->x = (ndcX * 0.5f + 0.5f) * m_ViewportData.ViewWidth + m_ViewportData.ViewX;
        Dest->y = (0.5f - ndcY * 0.5f) * m_ViewportData.ViewHeight + m_ViewportData.ViewY;
        Dest->z = clip.z * invW;
    } else {
        Dest->x = Dest->y = Dest->z = 0.0f;
    }
}

CKERROR RCKRenderContext::GoFullScreen(int Width, int Height, int Bpp, int Driver, int RefreshRate) {
    if (m_WindowDetached)
        return CKERR_INVALIDRENDERCONTEXT;
    // IDA: 0x1006c0cb
    CKERROR err = CK_OK;

    // Check if already fullscreen
    if (m_Fullscreen)
        return CKERR_ALREADYFULLSCREEN;

    // Check if another context is already fullscreen
    if (m_RenderManager->GetFullscreenContext())
        return CKERR_ALREADYFULLSCREEN;

    // Save current settings for restoration later
    m_FullscreenSettings = m_WindowSettings;

    // Save window parent and position
    m_AppHandle = VxGetParent(m_WinHandle);
    VxGetWindowRect(m_WinHandle, &m_WinRect);
#if !defined(VX_BACKEND_SDL3) || !VX_BACKEND_SDL3
    if (m_AppHandle) {
        VxScreenToClient(m_AppHandle, (CKPOINT *) &m_WinRect.left);
        VxScreenToClient(m_AppHandle, (CKPOINT *) &m_WinRect.right);
    }
#endif
    // SDL positions remain global even when the window has an owner.

    // Keep the current context and its resource mappings intact when the
    // rasterizer cannot complete shutdown yet.
    if (!DestroyDevice())
        return CKERR_INVALIDOPERATION;

    // Create fullscreen device
    CKRECT rect;
    rect.left = 0;
    rect.top = 0;
    rect.right = Width;
    rect.bottom = Height;

    err = Create(m_WinHandle, Driver, &rect, TRUE, Bpp, 0, 0, RefreshRate);

    if (err != CK_OK) {
        // Failed - restore window
        VxSetParent(m_WinHandle, m_AppHandle);
        VxMoveWindow(m_WinHandle, m_WinRect.left, m_WinRect.top,
                     m_WinRect.right - m_WinRect.left, m_WinRect.bottom - m_WinRect.top, FALSE);

        // Try to recreate old context
        CKRECT oldRect;
        oldRect.left = m_FullscreenSettings.m_Rect.left;
        oldRect.top = m_FullscreenSettings.m_Rect.top;
        oldRect.right = m_FullscreenSettings.m_Rect.right + oldRect.left;
        oldRect.bottom = m_FullscreenSettings.m_Rect.bottom + oldRect.top;

        Create(m_WinHandle, m_WindowDriverIndex, &oldRect, FALSE,
               m_FullscreenSettings.m_Bpp, m_FullscreenSettings.m_Zbpp,
               m_FullscreenSettings.m_StencilBpp, 0);
    } else {
        // Success
        m_RenderedScene->UpdateViewportSize(TRUE, CK_RENDER_USECURRENTSETTINGS);
        Clear((CK_RENDER_FLAGS) (CK_RENDER_CLEARBACK | CK_RENDER_CLEARZ | CK_RENDER_CLEARSTENCIL), 0);
        BackToFront(CK_RENDER_USECURRENTSETTINGS);
        Clear((CK_RENDER_FLAGS) (CK_RENDER_CLEARBACK | CK_RENDER_CLEARZ | CK_RENDER_CLEARSTENCIL), 0);
    }

    return err;
}

CKERROR RCKRenderContext::StopFullScreen() {
    // IDA: 0x1006c2ef
    // Check if we are the fullscreen context
    if (m_RenderManager->GetFullscreenContext() != m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;

    if (!m_Fullscreen)
        return CK_OK;

    if (!DestroyDevice())
        return CKERR_INVALIDOPERATION;

    // Restore window parent and position
    VxSetParent(m_WinHandle, m_AppHandle);
    VxMoveWindow(m_WinHandle, m_WinRect.left, m_WinRect.top,
                 m_WinRect.right - m_WinRect.left, m_WinRect.bottom - m_WinRect.top, FALSE);

    // Recreate windowed context with saved settings
    CKRECT rect;
    rect.left = m_FullscreenSettings.m_Rect.left;
    rect.top = m_FullscreenSettings.m_Rect.top;
    rect.right = m_FullscreenSettings.m_Rect.right + rect.left;
    rect.bottom = m_FullscreenSettings.m_Rect.bottom + rect.top;

    CKERROR err = Create(m_WinHandle, m_WindowDriverIndex, &rect, FALSE,
                         m_FullscreenSettings.m_Bpp, m_FullscreenSettings.m_Zbpp,
                         m_FullscreenSettings.m_StencilBpp, 0);

    m_RenderedScene->UpdateViewportSize(FALSE, CK_RENDER_USECURRENTSETTINGS);

    return err;
}

CKBOOL RCKRenderContext::IsFullScreen() {
    return m_Fullscreen;
}

int RCKRenderContext::GetDriverIndex() {
    // IDA: 0x10067647
    return m_DriverIndex;
}

CKBOOL RCKRenderContext::ChangeDriver(int NewDriver) {
    // IDA: 0x1006765b
    // Cannot change driver while fullscreen
    if (m_Fullscreen || m_WindowDetached)
        return FALSE;

    // Already on this driver
    if (NewDriver == m_DriverIndex)
        return FALSE;

    // If -1, use current driver index
    if (NewDriver == -1) {
        NewDriver = m_DriverIndex;
    } else {
        // Check if forced to software
        if (m_RenderManager->m_ForceSoftware.Value != 0) {
            VxDriverDescEx *driverDesc = m_RenderManager->GetDriverDescription(NewDriver);
            if (!driverDesc || driverDesc->Hardware) {
                NewDriver = m_RenderManager->GetPreferredSoftwareDriver();
            }
        }
    }

    // Get the new driver
    CKRasterizerDriver *newDriver = m_RenderManager->GetDriver(NewDriver);
    CKRasterizerDriver *oldDriver = m_RasterizerDriver;

    if (!newDriver)
        return FALSE;

    // Check 2D caps
    VxDriverDescEx *newDriverDesc = m_RenderManager->GetDriverDescription(NewDriver);
    if (!newDriverDesc || !(newDriverDesc->Caps2D.Caps & CKRST_2DCAPS_WINDOWED))
        return FALSE;

    // Save current settings for fallback.
    m_FullscreenSettings = m_WindowSettings;

    m_DeviceDestroying = TRUE;
    ApplyDrawAnnotationDebugFlags(CKRST_DEBUG_NONE);

    if (m_RasterizerContext && !m_RasterizerContext->BeginShutdown()) {
        m_DeviceDestroying = FALSE;
        return FALSE;
    }

    // Destroy old context
    CKRasterizerContext *oldContext = CKRasterizerObservation::Identity(m_RasterizerContext);
    const int oldDriverIndex = m_DriverIndex;
    if (m_RasterizerDriver && oldContext) {
        if (!m_RasterizerDriver->DestroyContext(oldContext)) {
            m_DeviceDestroying = FALSE;
            return FALSE;
        }
    }
    m_RenderManager->ForgetRasterizerContext(oldContext);
    CKRasterizerObservation::Forget(this, oldContext);
    m_TargetTexture = nullptr;
    m_RasterizerContext = nullptr;
    m_RasterizerDriver = nullptr;
    m_ProjectionUpdated = FALSE;

    // A failed replacement may fall back to the previous device only after
    // its owner has acknowledged deletion of the failed candidate.
    for (int attempt = 0; attempt < 2; ++attempt) {
        CKRasterizerDriver *driver = attempt == 0 ? newDriver : oldDriver;
        const int driverIndex = attempt == 0 ? NewDriver : oldDriverIndex;
        const CKRenderContextSettings settings = m_FullscreenSettings;
        m_RasterizerDriver = driver;
        m_RasterizerContext = driver ? driver->CreateContext() : nullptr;
        if (m_RasterizerContext)
            m_RasterizerContext->SetDiagnosticContext(CKRenderDiagnosticsForContext(m_Context));
        if (!m_RasterizerContext) {
            m_RasterizerDriver = nullptr;
            continue;
        }

        ApplyRenderOptions();
        CKBOOL created = m_RasterizerContext->Create(
            m_WinHandle, settings.m_Rect.left, settings.m_Rect.top,
            settings.m_Rect.right, settings.m_Rect.bottom,
            settings.m_Bpp, FALSE, 0, settings.m_Zbpp, settings.m_StencilBpp);
        if (created)
            created = m_RenderManager->RegisterRasterizerContext(m_RasterizerContext, driverIndex);
        if (!created) {
            if (!driver->DestroyContext(m_RasterizerContext)) {
                m_DeviceDestroying = FALSE;
                return FALSE;
            }
            m_RasterizerContext = nullptr;
            m_RasterizerDriver = nullptr;
            continue;
        }

        m_WindowSettings = settings;
        CKRasterizerContextDesc actual = {};
        if (m_RasterizerContext->GetDesc(&actual)) {
            m_WindowSettings.m_Rect.left = actual.PosX;
            m_WindowSettings.m_Rect.top = actual.PosY;
            m_WindowSettings.m_Rect.right = actual.Width;
            m_WindowSettings.m_Rect.bottom = actual.Height;
            m_WindowSettings.m_Bpp = actual.Bpp;
            m_WindowSettings.m_Zbpp = actual.ZBpp;
            m_WindowSettings.m_StencilBpp = actual.StencilBpp;
        }
        m_Settings = m_WindowSettings;
        m_FullscreenSettings = m_WindowSettings;
        ApplyRenderOptions();
        SetFullViewport(&m_ViewportData, m_Settings.m_Rect.right, m_Settings.m_Rect.bottom);
        m_ProjectionUpdated = FALSE;
        m_RenderManager->RefreshDriverCaps(driverIndex);
        m_DriverIndex = driverIndex;
        m_WindowDriverIndex = driverIndex;
        m_DeviceDestroying = FALSE;
        return attempt == 0;
    }
    m_DeviceDestroying = FALSE;
    return FALSE;
}

WIN_HANDLE RCKRenderContext::GetWindowHandle() {
    return m_WinHandle;
}

CKERROR RCKRenderContext::SetWindow(WIN_HANDLE Window, CKRECT *rect) {
    if (m_Fullscreen || m_DeviceDestroying || m_DrawSceneCalls || CKRasterizerCallbackScope::InCallback(this))
        return CKERR_INVALIDOPERATION;

    if (!Window) {
        // A driver may refuse shutdown after releasing some of its resources.
        // Stop drawing immediately but keep the window until shutdown succeeds.
        m_WindowDetached = TRUE;
        if (m_RasterizerContext) {
            m_PendingDevice = m_RasterizerContext;
            m_RasterizerContext = nullptr;
        }
        if (m_PendingDevice && !DestroyDevice())
            return CKERR_INVALIDOPERATION;
        m_WinHandle = nullptr;
        return CK_OK;
    }

    if (!m_WindowDetached || m_PendingDevice)
        return CKERR_INVALIDOPERATION;

    CKRECT client;
    if (!rect) {
        if (!VxGetClientRect(Window, &client))
            return CKERR_INVALIDPARAMETER;
        rect = &client;
    }
    if (rect->right <= rect->left || rect->bottom <= rect->top)
        return CKERR_INVALIDPARAMETER;

    CKERROR err = Create(Window, m_WindowDriverIndex, rect, FALSE, m_WindowSettings.m_Bpp,
                         m_WindowSettings.m_Zbpp, m_WindowSettings.m_StencilBpp, 0);
    if (err != CK_OK) {
        m_PendingDevice = m_RasterizerContext;
        m_RasterizerContext = nullptr;
        if (!m_PendingDevice)
            m_WinHandle = nullptr;
        return err;
    }

    m_RenderedScene->UpdateViewportSize(TRUE, CK_RENDER_USECURRENTSETTINGS);
    m_WindowDetached = FALSE;
    return CK_OK;
}

void RCKRenderContext::ScreenToClient(Vx2DVector *ioPoint) {
    // IDA: 0x1006c075
    if (!ioPoint)
        return;

    CKPOINT origin = {0, 0};
    if (VxScreenToClient(m_WinHandle, &origin)) {
        ioPoint->x += static_cast<float>(origin.x);
        ioPoint->y += static_cast<float>(origin.y);
    }

    CKRECT clientRect;
    if (VxGetClientRect(m_WinHandle, &clientRect)) {
        const int clientWidth = clientRect.right - clientRect.left;
        const int clientHeight = clientRect.bottom - clientRect.top;
        const int renderWidth = m_WindowSettings.m_Rect.right;
        const int renderHeight = m_WindowSettings.m_Rect.bottom;
        if (clientWidth > 0 && clientHeight > 0 && renderWidth > 0 && renderHeight > 0 &&
            (clientWidth != renderWidth || clientHeight != renderHeight)) {
            ioPoint->x *= static_cast<float>(renderWidth) / static_cast<float>(clientWidth);
            ioPoint->y *= static_cast<float>(renderHeight) / static_cast<float>(clientHeight);
        }
    }
}

void RCKRenderContext::ClientToScreen(Vx2DVector *ioPoint) {
    // IDA: 0x1006c096
    if (!ioPoint)
        return;

    CKRECT clientRect;
    if (VxGetClientRect(m_WinHandle, &clientRect)) {
        const int clientWidth = clientRect.right - clientRect.left;
        const int clientHeight = clientRect.bottom - clientRect.top;
        const int renderWidth = m_WindowSettings.m_Rect.right;
        const int renderHeight = m_WindowSettings.m_Rect.bottom;
        if (clientWidth > 0 && clientHeight > 0 && renderWidth > 0 && renderHeight > 0 &&
            (clientWidth != renderWidth || clientHeight != renderHeight)) {
            ioPoint->x *= static_cast<float>(clientWidth) / static_cast<float>(renderWidth);
            ioPoint->y *= static_cast<float>(clientHeight) / static_cast<float>(renderHeight);
        }
    }

    CKPOINT origin = {0, 0};
    if (VxClientToScreen(m_WinHandle, &origin)) {
        ioPoint->x += static_cast<float>(origin.x);
        ioPoint->y += static_cast<float>(origin.y);
    }
}

CKERROR RCKRenderContext::SetWindowRect(VxRect &rect, CKDWORD Flags) {
    return Resize((int) rect.left, (int) rect.top, (int) rect.GetWidth(), (int) rect.GetHeight(), Flags);
}

void RCKRenderContext::GetWindowRect(VxRect &rect, CKBOOL ScreenRelative) {
    // IDA: 0x1006cd2f
    if (ScreenRelative) {
        CKPOINT pt1, pt2;
        pt1.x = m_Settings.m_Rect.left;
        pt1.y = m_Settings.m_Rect.top;
        pt2.x = m_Settings.m_Rect.right + m_Settings.m_Rect.left;
        pt2.y = m_Settings.m_Rect.bottom + m_Settings.m_Rect.top;
        VxClientToScreen(m_WinHandle, &pt1);
        VxClientToScreen(m_WinHandle, &pt2);
        rect.left = (float) pt1.x;
        rect.top = (float) pt1.y;
        rect.right = (float) pt2.x;
        rect.bottom = (float) pt2.y;
    } else {
        rect.left = (float) m_Settings.m_Rect.left;
        rect.top = (float) m_Settings.m_Rect.top;
        rect.right = (float) (m_Settings.m_Rect.right + m_Settings.m_Rect.left);
        rect.bottom = (float) (m_Settings.m_Rect.bottom + m_Settings.m_Rect.top);
    }
}

int RCKRenderContext::GetHeight() {
    // IDA: 0x1006ce44
    return m_Settings.m_Rect.bottom;
}

int RCKRenderContext::GetWidth() {
    // IDA: 0x1006ce30
    return m_Settings.m_Rect.right;
}

CKERROR RCKRenderContext::Resize(int PosX, int PosY, int SizeX, int SizeY, CKDWORD Flags) {
    // IDA: 0x1006cb04
    if (m_DeviceDestroying || m_WindowDetached)
        return CKERR_INVALIDRENDERCONTEXT;
    if (Flags & ~(VX_RESIZE_NOMOVE | VX_RESIZE_NOSIZE))
        return CKERR_INVALIDPARAMETER;

    // If no rasterizer context, try to create one
    if (!m_RasterizerContext) {
        if (SizeX && SizeY) {
            CKRECT rect;
            rect.left = PosX;
            rect.top = PosY;
            rect.bottom = SizeY + PosY;
            rect.right = SizeX + PosX;
            Create(m_WinHandle, m_DriverIndex, &rect, FALSE, -1, -1, -1, 0);
        } else {
            Create(m_WinHandle, m_DriverIndex, nullptr, FALSE, -1, -1, -1, 0);
        }

        if (!m_RasterizerContext)
            return CKERR_INVALIDRENDERCONTEXT;
    }

    if (m_Fullscreen)
        return CKERR_ALREADYFULLSCREEN;

    // Resolve an implicit client size before touching the current settings.
    if ((Flags & VX_RESIZE_NOSIZE) == 0) {
        if (!SizeX || !SizeY) {
            CKRECT clientRect;
            if (!VxGetClientRect(m_WinHandle, &clientRect))
                return CKERR_INVALIDPARAMETER;
            SizeX = clientRect.right;
            SizeY = clientRect.bottom;
        }
    }

    // A rejected resize must leave the viewport and projection consistent
    // with the existing native targets (for example during a window change).
    if (!m_RasterizerContext->Resize(PosX, PosY, SizeX, SizeY, Flags))
        return CKERR_INVALIDOPERATION;
    CKRasterizerObservation::Invalidate(this, m_RasterizerContext);
    if ((Flags & VX_RESIZE_NOMOVE) == 0) {
        m_WindowSettings.m_Rect.left = PosX;
        m_WindowSettings.m_Rect.top = PosY;
    }
    if ((Flags & VX_RESIZE_NOSIZE) == 0 &&
        (SizeX != m_WindowSettings.m_Rect.right ||
         SizeY != m_WindowSettings.m_Rect.bottom)) {
        m_WindowSettings.m_Rect.right = SizeX;
        m_WindowSettings.m_Rect.bottom = SizeY;
        if (!m_TargetTexture) {
            // Viewport fitting reads the active settings, including the new
            // dimensions, rather than the size of the previous frame.
            m_Settings = m_WindowSettings;
            SetFullViewport(&m_ViewportData, SizeX, SizeY);
            m_ProjectionUpdated = FALSE;
            m_RenderedScene->UpdateViewportSize(FALSE,
                                                CK_RENDER_USECURRENTSETTINGS);
        }
    }
    if (!m_TargetTexture)
        m_Settings = m_WindowSettings;
    return CK_OK;
}

void RCKRenderContext::SetViewRect(VxRect &rect) {
    // IDA: 0x1006ce58
    m_ViewportData.ViewX = (int) rect.left;
    m_ViewportData.ViewY = (int) rect.top;
    m_ViewportData.ViewWidth = (int) rect.GetWidth();
    m_ViewportData.ViewHeight = (int) rect.GetHeight();
    if (m_RasterizerContext)
        m_RasterizerContext->SetViewport(&m_ViewportData);
    UpdateProjection(TRUE);
}

void RCKRenderContext::GetViewRect(VxRect &rect) {
    // IDA: 0x1006cec2
    rect.left = (float) m_ViewportData.ViewX;
    rect.top = (float) m_ViewportData.ViewY;
    rect.right = rect.left + (float) m_ViewportData.ViewWidth;
    rect.bottom = rect.top + (float) m_ViewportData.ViewHeight;
}

VX_PIXELFORMAT RCKRenderContext::GetPixelFormat(int *Bpp, int *Zbpp, int *StencilBpp) {
    // IDA: 0x100675f2
    VX_PIXELFORMAT format = UNKNOWN_PF;
    int colorBits = m_Settings.m_Bpp;
    if (m_TargetTexture) {
        // A texture can have a different resident object in each context.
        // Query this target's owner rather than its last selected device.
        colorBits = 0;
        if (m_RasterizerContext &&
            m_RenderManager->SelectTextureObject(m_TargetTexture, m_RasterizerContext)) {
            CKTextureDesc desc;
            if (m_RasterizerContext->GetTextureDesc(m_TargetTexture->GetRstTextureIndex(), &desc)) {
                colorBits = desc.Format.BitsPerPixel;
                format = VxImageDesc2PixelFormat(desc.Format);
            }
        }
    }
    // The window descriptor exposes Bpp but no channel masks. Neither 16 nor
    // 32 bits identifies a pixel format; do not invent one from the bit count.
    if (Bpp) *Bpp = colorBits;
    if (Zbpp) *Zbpp = m_Settings.m_Zbpp;
    if (StencilBpp) *StencilBpp = m_Settings.m_StencilBpp;
    return format;
}

void RCKRenderContext::SetState(VXRENDERSTATETYPE State, CKDWORD Value) {
    if (m_RasterizerContext)
        m_RasterizerContext->SetRenderState(State, Value);
}

CKDWORD RCKRenderContext::GetState(VXRENDERSTATETYPE State) {
    return GetRasterizerRenderState(State);
}

CKBOOL RCKRenderContext::SetTexture(CKTexture *tex, CKBOOL Clamped, int Stage) {
    if (!m_RasterizerContext)
        return FALSE;
    if (tex)
        return tex->SetAsCurrent(this, Clamped, Stage);
    ResetTextureStage(Stage);
    return TRUE;
}

CKTexture *RCKRenderContext::GetTexture(int Stage) {
    CKDWORD texture = 0;
    if (Stage < 0 || Stage >= CKRST_MAX_STAGES || !m_RasterizerContext ||
        !m_RasterizerContext->GetTexture(Stage, &texture))
        return nullptr;
    return m_RenderManager->FindTextureObject(m_RasterizerContext, texture);
}

CKDWORD RCKRenderContext::GetTextureStageState(CKRST_TEXTURESTAGESTATETYPE State, int Stage) {
    CKDWORD value = 0;
    if (Stage >= 0 && Stage < CKRST_MAX_STAGES && m_RasterizerContext)
        m_RasterizerContext->GetTextureStageState(Stage, State, &value);
    return value;
}

void RCKRenderContext::ResetTextureStage(int Stage) {
    if (!m_RasterizerContext || Stage < 0 || Stage >= CKRST_MAX_TEXTURE_STAGES)
        return;
    m_RasterizerContext->ResetTextureStages(Stage, 1);
}

void RCKRenderContext::DisableTextureStagesFrom(int FirstStage) {
    CKRE_PROFILE_SCOPE("CKRE.CK3D.ResetStages");
    if (FirstStage < 0)
        FirstStage = 0;
    if (m_RasterizerContext && FirstStage < CKRST_MAX_TEXTURE_STAGES)
        m_RasterizerContext->ResetTextureStages(FirstStage, CKRST_MAX_TEXTURE_STAGES - FirstStage);
}

// ---------------------------------------------------------------------------
// State guards
// ---------------------------------------------------------------------------

CKRenderContextStateGuard::CKRenderContextStateGuard(CKRasterizerContext *Rst)
    : m_Rst(Rst), m_StateView(dynamic_cast<const CKRasterizerStateView *>(
          CKObservedRasterizerContext::Identity(Rst))) {
    if (!m_Rst)
        return;
    if (m_StateView) {
        memcpy(m_RenderStates, m_StateView->RenderStateValues(), sizeof(m_RenderStates));
    } else {
        for (CKDWORD state = 0; state < (CKDWORD)VXRENDERSTATE_MAXSTATE; ++state)
            m_RenderStateValid[state] = m_Rst->GetRenderState((VXRENDERSTATETYPE)state, &m_RenderStates[state]);
    }
    for (int stage = 0; stage < CKRST_MAX_TEXTURE_STAGES; ++stage) {
        m_TextureValid[stage] = m_Rst->GetTexture(stage, &m_Textures[stage]);
        if (m_StateView) {
            memcpy(m_StageStates[stage], m_StateView->TextureStageValues(stage), sizeof(m_StageStates[stage]));
        } else {
            for (CKDWORD tss = CKRST_TSS_OP; tss < (CKDWORD)CKRST_TSS_MAXSTATE; ++tss)
                m_StageStateValid[stage][tss] = m_Rst->GetTextureStageState(
                    stage, (CKRST_TEXTURESTAGESTATETYPE)tss, &m_StageStates[stage][tss]);
        }
        m_TextureMatrixValid[stage] = m_Rst->GetTransformMatrix(
            (VXMATRIX_TYPE)(VXMATRIX_TEXTURE0 + stage), m_TextureMatrices[stage]);
    }
    m_TransformValid[0] = m_Rst->GetTransformMatrix(VXMATRIX_WORLD, m_World);
    m_TransformValid[1] = m_Rst->GetTransformMatrix(VXMATRIX_VIEW, m_View);
    m_TransformValid[2] = m_Rst->GetTransformMatrix(VXMATRIX_PROJECTION, m_Projection);
}

CKBOOL CKRenderContextStateGuard::HasBoundStageBlend(int stage, CKDWORD blend) const {
    return m_Rst && stage >= 0 && stage < CKRST_MAX_TEXTURE_STAGES &&
        m_TextureValid[stage] && m_Textures[stage] && (m_StateView || m_StageStateValid[stage][CKRST_TSS_STAGEBLEND]) &&
        m_StageStates[stage][CKRST_TSS_STAGEBLEND] == blend;
}

CKBOOL CKRenderContextStateGuard::Restore() {
    if (!m_Rst)
        return TRUE;
    CKRasterizerContext *rst = m_Rst;

    CKBOOL restored = TRUE;
    if (m_TransformValid[0] && !rst->SetTransformMatrix(VXMATRIX_WORLD, m_World))
        restored = FALSE;
    if (m_TransformValid[1] && !rst->SetTransformMatrix(VXMATRIX_VIEW, m_View))
        restored = FALSE;
    if (m_TransformValid[2] && !rst->SetTransformMatrix(VXMATRIX_PROJECTION, m_Projection))
        restored = FALSE;
    const CKDWORD *values = m_StateView ? m_StateView->RenderStateValues() : nullptr;
    if (values) {
        // Most of the legacy state table is unchanged. Compare a block at a
        // time, still applying changes in order against the live state view.
        constexpr CKDWORD blockSize = 16;
        for (CKDWORD first = 0; first < VXRENDERSTATE_MAXSTATE; first += blockSize) {
            const CKDWORD end = XMin(first + blockSize, (CKDWORD)VXRENDERSTATE_MAXSTATE);
            if (!memcmp(values + first, m_RenderStates + first, (end - first) * sizeof(CKDWORD)))
                continue;
            for (CKDWORD state = first; state < end; ++state) {
                if (values[state] != m_RenderStates[state] &&
                    !rst->SetRenderState((VXRENDERSTATETYPE)state, m_RenderStates[state]))
                    restored = FALSE;
            }
        }
    } else {
        for (CKDWORD state = 0; state < VXRENDERSTATE_MAXSTATE; ++state) {
            CKDWORD current = 0;
            const auto type = (VXRENDERSTATETYPE)state;
            if (m_RenderStateValid[state] && (!rst->GetRenderState(type, &current) || current != m_RenderStates[state]) &&
                !rst->SetRenderState(type, m_RenderStates[state]))
                restored = FALSE;
        }
    }
    if (!RestoreTextureStages(0, CKRST_MAX_TEXTURE_STAGES))
        restored = FALSE;
    m_Rst = NULL;
    return restored;
}

CKBOOL CKRenderContextStateGuard::RestoreTextureStages(int firstStage, int count) const {
    if (!m_Rst || firstStage < 0 || firstStage >= CKRST_MAX_TEXTURE_STAGES ||
        count < 0 || count > CKRST_MAX_TEXTURE_STAGES - firstStage)
        return FALSE;
    CKRasterizerContext *rst = m_Rst;
    CKBOOL restored = TRUE;
    for (int stage = firstStage; stage < firstStage + count; ++stage) {
        CKDWORD texture = 0;
        if (m_TextureValid[stage] &&
            (!rst->GetTexture(stage, &texture) || texture != m_Textures[stage]) &&
            !rst->SetTexture(m_Textures[stage], stage))
            restored = FALSE;
        const CKDWORD *values = m_StateView ? m_StateView->TextureStageValues(stage) : nullptr;
        auto restoreState = [&](CKRST_TEXTURESTAGESTATETYPE type) {
            if (!values && !m_StageStateValid[stage][type])
                return;
            CKDWORD current = 0;
            const CKDWORD saved = m_StageStates[stage][type];
            const bool changed = values ? values[type] != saved :
                !rst->GetTextureStageState(stage, type, &current) || current != saved;
            if (changed && !rst->SetTextureStageState(stage, type, saved))
                restored = FALSE;
        };
        // Both legacy blend setters change the combine states. Replay them
        // before the captured explicit OP/ARG values, including manual overrides.
        if (!values || memcmp(values, m_StageStates[stage], sizeof(m_StageStates[stage]))) {
            restoreState(CKRST_TSS_TEXTUREMAPBLEND);
            restoreState(CKRST_TSS_STAGEBLEND);
            for (CKDWORD tss = CKRST_TSS_OP; tss < (CKDWORD)CKRST_TSS_MAXSTATE; ++tss) {
                if (tss != CKRST_TSS_TEXTUREMAPBLEND && tss != CKRST_TSS_STAGEBLEND)
                    restoreState((CKRST_TEXTURESTAGESTATETYPE)tss);
            }
        }
        if (m_TextureMatrixValid[stage] &&
            !rst->SetTransformMatrix((VXMATRIX_TYPE)(VXMATRIX_TEXTURE0 + stage), m_TextureMatrices[stage]))
            restored = FALSE;
    }
    return restored;
}

CKRenderStateGuard::CKRenderStateGuard(CKRasterizerContext *Rst, VXRENDERSTATETYPE State, CKBOOL Active)
    : m_Rst(Active ? Rst : NULL), m_State(State), m_Value(0) {
    if (m_Rst && !m_Rst->GetRenderState(m_State, &m_Value))
        m_Rst = NULL;
}

CKBOOL CKRenderStateGuard::Restore() {
    if (!m_Rst)
        return TRUE;
    CKRasterizerContext *rst = m_Rst;
    m_Rst = NULL;
    CKDWORD current = 0;
    if (!rst->GetRenderState(m_State, &current) || current != m_Value)
        return rst->SetRenderState(m_State, m_Value);
    return TRUE;
}

CKBOOL RCKRenderContext::SetTextureStageState(CKRST_TEXTURESTAGESTATETYPE State, CKDWORD Value, int Stage) {
    if (!m_RasterizerContext)
        return FALSE;
    return m_RasterizerContext->SetTextureStageState(Stage, State, Value);
}

CKRasterizerContext *RCKRenderContext::GetRasterizerContext() {
    return m_WindowDetached ? nullptr : m_RasterizerContext;
}

void RCKRenderContext::ApplyRenderOptions() {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    CKDWORD debugFlags = m_RasterizerDebugFlags;
    const CKRenderDrawMapConfig &drawMap = CKRenderDiagnosticsSettings(m_Context).DrawMap;
    const CKDWORD drawMapMask = CKRST_DEBUG_DRAWMAP |
                                CKRST_DEBUG_DRAWMAP_SUBMITS |
                                CKRST_DEBUG_DRAWMAP_RESOURCES |
                                CKRST_DEBUG_DRAWMAP_PASSES |
                                CKRST_DEBUG_DRAWMAP_MARKERS |
                                CKRST_DEBUG_DRAWMAP_FRAME |
                                CKRST_DEBUG_DRAWMAP_SUMMARY;

    debugFlags &= ~drawMapMask;

    if (drawMap.Enabled)
        debugFlags |= CKRST_DEBUG_DRAWMAP;
    if (drawMap.Submits)
        debugFlags |= CKRST_DEBUG_DRAWMAP_SUBMITS;
    if (drawMap.Resources)
        debugFlags |= CKRST_DEBUG_DRAWMAP_RESOURCES;
    if (drawMap.Passes)
        debugFlags |= CKRST_DEBUG_DRAWMAP_PASSES;
    if (drawMap.Markers)
        debugFlags |= CKRST_DEBUG_DRAWMAP_MARKERS;
    if (drawMap.Frame)
        debugFlags |= CKRST_DEBUG_DRAWMAP_FRAME;
    if (drawMap.Summary) {
        debugFlags |= CKRST_DEBUG_DRAWMAP_FRAME;
        debugFlags |= CKRST_DEBUG_DRAWMAP_SUMMARY;
    }

    if ((debugFlags & CKRST_DEBUG_DRAWMAP) == 0)
        debugFlags &= ~drawMapMask;

    m_RasterizerDebugFlags = debugFlags;
    ApplyDrawAnnotationDebugFlags(debugFlags);

    if (!m_RasterizerContext)
        return;

    // Everything the rasterizer needs to know about presentation and debug
    // output travels in one CKRasterizerOptions. The rasterizer
    // clamps RenderScale / Sharpness itself.
    CKRasterizerOptions options;
    options.MSAASamples = (CKDWORD) m_RenderManager->m_Antialias.Value;
    options.FXAA = CKRenderRootSettings(m_Context).GetBool("FXAA", false) ? TRUE : FALSE;
    XString renderScale;
    if (CKRenderRootSettings(m_Context).GetString("RenderScale", renderScale))
        options.RenderScale = ParseSettingFloat(renderScale.CStr(), 1.0f);
    XString sharpness;
    if (CKRenderRootSettings(m_Context).GetString("Sharpness", sharpness))
        options.Sharpness = ParseSettingFloat(sharpness.CStr(), 0.0f);
    options.DisableTextureFiltering = m_RenderManager->m_DisableFilter.Value != 0;
    options.DisableMipmaps = m_RenderManager->m_DisableMipmap.Value != 0;
    options.ForceAnisotropicFiltering =
        CKRenderRootSettings(m_Context).GetBool("ForceAnisotropicFiltering", false) ? TRUE : FALSE;
    options.DebugFlags = debugFlags;
    m_RasterizerContext->SetOptions(&options);
}

void RCKRenderContext::SetClearBackground(CKBOOL ClearBack) {
    if (ClearBack)
        m_RenderFlags = (CK_RENDER_FLAGS) (m_RenderFlags | CK_RENDER_CLEARBACK);
    else
        m_RenderFlags = (CK_RENDER_FLAGS) (m_RenderFlags & ~CK_RENDER_CLEARBACK);
}

CKBOOL RCKRenderContext::GetClearBackground() {
    return (m_RenderFlags & CK_RENDER_CLEARBACK) != 0;
}

void RCKRenderContext::SetClearZBuffer(CKBOOL ClearZ) {
    if (ClearZ)
        m_RenderFlags = (CK_RENDER_FLAGS) (m_RenderFlags | CK_RENDER_CLEARZ);
    else
        m_RenderFlags = (CK_RENDER_FLAGS) (m_RenderFlags & ~CK_RENDER_CLEARZ);
}

CKBOOL RCKRenderContext::GetClearZBuffer() {
    return (m_RenderFlags & CK_RENDER_CLEARZ) != 0;
}

void RCKRenderContext::GetGlobalRenderMode(VxShadeType *Shading, CKBOOL *Texture, CKBOOL *Wireframe) {
    // IDA: 0x10067b26
    *Shading = (VxShadeType) m_Shading;
    *Texture = m_TextureEnabled;
    *Wireframe = m_DisplayWireframe;
}

void RCKRenderContext::SetGlobalRenderMode(VxShadeType Shading, CKBOOL Texture, CKBOOL Wireframe) {
    // IDA: 0x10067af5
    m_Shading = Shading;
    m_TextureEnabled = Texture;
    m_DisplayWireframe = Wireframe;
}

void RCKRenderContext::SetCurrentRenderOptions(CKDWORD flags) {
    m_RenderFlags = (CK_RENDER_FLAGS) flags;
    SetProjectionFlags(m_RenderFlags);
}

CKDWORD RCKRenderContext::GetCurrentRenderOptions() {
    return m_RenderFlags;
}

void RCKRenderContext::ChangeCurrentRenderOptions(CKDWORD Add, CKDWORD Remove) {
    SetCurrentRenderOptions((m_RenderFlags | Add) & ~Remove);
}

void RCKRenderContext::SetCurrentExtents(VxRect &extents) {
    m_CurrentExtents = extents;
}

void RCKRenderContext::GetCurrentExtents(VxRect &extents) {
    extents = m_CurrentExtents;
}

void RCKRenderContext::SetAmbientLight(float R, float G, float B) {
    // IDA: 0x1006b7c7
    m_RenderedScene->m_AmbientLight = RGBAFTOCOLOR(R, G, B, 1.0f);
}

void RCKRenderContext::SetAmbientLight(CKDWORD Color) {
    // IDA: 0x1006b7f7
    m_RenderedScene->m_AmbientLight = Color;
}

CKDWORD RCKRenderContext::GetAmbientLight() {
    // IDA: 0x1006b810
    return m_RenderedScene->m_AmbientLight;
}

void RCKRenderContext::SetFogMode(VXFOG_MODE Mode) {
    // IDA: 0x1006b824
    m_RenderedScene->m_FogMode = Mode;
}

void RCKRenderContext::SetFogStart(float Start) {
    // IDA: 0x1006b851
    m_RenderedScene->m_FogStart = Start;
}

void RCKRenderContext::SetFogEnd(float End) {
    // IDA: 0x1006b87e
    m_RenderedScene->m_FogEnd = End;
}

void RCKRenderContext::SetFogDensity(float Density) {
    // IDA: 0x1006b8ab
    m_RenderedScene->m_FogDensity = Density;
}

void RCKRenderContext::SetFogColor(CKDWORD Color) {
    // IDA: 0x1006b8d8
    m_RenderedScene->m_FogColor = Color;
}

VXFOG_MODE RCKRenderContext::GetFogMode() {
    // IDA: 0x1006b83d
    return (VXFOG_MODE) m_RenderedScene->m_FogMode;
}

float RCKRenderContext::GetFogStart() {
    // IDA: 0x1006b86a
    return m_RenderedScene->m_FogStart;
}

float RCKRenderContext::GetFogEnd() {
    // IDA: 0x1006b897
    return m_RenderedScene->m_FogEnd;
}

float RCKRenderContext::GetFogDensity() {
    // IDA: 0x1006b8c4
    return m_RenderedScene->m_FogDensity;
}

CKDWORD RCKRenderContext::GetFogColor() {
    // IDA: 0x1006b8f1
    return m_RenderedScene->m_FogColor;
}

CKBOOL RCKRenderContext::DrawPrimitive(VXPRIMITIVETYPE pType, CKWORD *indices, int indexcount, VxDrawPrimitiveData *data) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
#if CKRE_ENABLE_RENDER_STATS
    const bool renderStats = CKRenderPerfStatsEnabled();
    const double perfStart = renderStats ? CKRenderPerfNow() : 0.0;
#endif
    if (!data) {
        RecordFrameRenderError(CKERR_INVALIDPARAMETER);
        return FALSE;
    }
    if (data->VertexCount <= 0) {
        RecordFrameRenderError(CKERR_INVALIDSIZE);
        return FALSE;
    }
    if (!m_RasterizerContext) {
        RecordFrameRenderError(CKERR_INVALIDRENDERCONTEXT);
        return FALSE;
    }
#if CKRE_ENABLE_RENDER_STATS
    if (renderStats)
        ++CKRenderPerfCurrent().DrawPrimitiveCalls;
#endif

    VxDrawPrimitiveData drawData;
    UserDrawPrimitiveDataClass::CopySubmissionData(drawData, data);
    drawData.Flags &= ~CKRST_DP_VBUFFER;

    if (!(drawData.Flags & CKRST_DP_LIGHT) || !drawData.NormalPtr) {
        if (drawData.SpecularColorPtr)
            drawData.Flags |= CKRST_DP_SPECULAR;
        if (drawData.ColorPtr)
            drawData.Flags |= CKRST_DP_DIFFUSE;
    }
    CKMeshDrawCall meshDraw(this, data);
    CKBOOL prepared = TRUE;
    if (meshDraw.PreservesLighting()) {
        // Read the effective stages after virtual delegation: an override may
        // have changed them. Generated normals/reflection need a normal stream
        // even when the channel or its owning callback has disabled lighting.
        if ((drawData.Flags & CKRST_DP_TRANSFORM) && drawData.NormalPtr) {
            for (int stage = 0; stage < CKRST_MAX_TEXTURE_STAGES; ++stage) {
                CKDWORD operation = 0;
                if (!m_RasterizerContext->GetTextureStageState(stage, CKRST_TSS_OP, &operation) ||
                    operation == 0 || operation == CKRST_TOP_DISABLE)
                    break;
                CKDWORD texture = 0, coordinates = 0;
                if (!m_RasterizerContext->GetTexture(stage, &texture) || !texture ||
                    !m_RasterizerContext->GetTextureStageState(stage, CKRST_TSS_TEXCOORDINDEX, &coordinates))
                    continue;
                const CKDWORD generation = CKRSTTexcoordGeneration(coordinates);
                if (generation == CKRST_TEXGEN_CAMERASPACENORMAL ||
                    generation == CKRST_TEXGEN_CAMERASPACEREFLECTIONVECTOR) {
                    drawData.Flags |= CKRST_DP_LIGHT;
                    break;
                }
            }
        }
    } else if ((drawData.Flags & CKRST_DP_LIGHT) != 0 && drawData.NormalPtr) {
        // Ordinary public calls retain the original automatic lighting rule.
        prepared = m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, 1);
    } else {
        prepared = m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, 0);
    }

    if (!indices)
        indexcount = data->VertexCount;

    if (!prepared || !m_RasterizerContext->SetViewport(&m_ViewportData)) {
        RecordFrameRenderError(CKERR_INVALIDOPERATION);
        return FALSE;
    }
    CK_FRAME_COST_ADD_DRAW_PRIMITIVE();

    CK_FRAME_COST_ADD_DRAW_PRIMITIVE_SANITIZE();
    if (m_DrawAnnotationState) {
        ApplyDrawAnnotation(pType, (CKDWORD)indexcount, (CKDWORD)drawData.VertexCount);
    }
    const CKBOOL submitted = m_RasterizerContext->DrawPrimitive(pType, indices, indexcount, &drawData);
    if (submitted) {
        switch (pType) {
        case VX_POINTLIST:
            m_Stats.NbPointsDrawn += data->VertexCount;
            break;
        case VX_LINELIST:
            m_Stats.NbLinesDrawn += indexcount >> 1;
            break;
        case VX_LINESTRIP:
            m_Stats.NbLinesDrawn += indexcount - 1;
            break;
        case VX_TRIANGLELIST:
            m_Stats.NbTrianglesDrawn += indexcount / 3;
            break;
        case VX_TRIANGLESTRIP:
        case VX_TRIANGLEFAN:
            m_Stats.NbTrianglesDrawn += indexcount - 2;
            break;
        default:
            break;
        }
        m_Stats.NbVerticesProcessed += data->VertexCount;
    } else {
        RecordFrameRenderError(CKERR_INVALIDOPERATION);
    }
#if CKRE_ENABLE_RENDER_STATS
    if (renderStats)
        CKRenderPerfCurrent().DrawPrimitiveWrapperUs += CKRenderPerfElapsedUs(perfStart);
#endif
    return submitted;
}

void RCKRenderContext::BeginFrameErrorTracking() {
    m_FrameRenderError = CK_OK;
    m_FrameRejectBaseline = RasterizerDiagnostic(
        m_RasterizerContext, CKRST_DIAG_REJECT_UNSUPPORTED_STATE);
}

CKDWORD RCKRenderContext::RejectedDrawCount() {
    if (!m_RasterizerContext)
        return 0;
    const CKDWORD rejected = RasterizerDiagnostic(
        m_RasterizerContext, CKRST_DIAG_REJECT_UNSUPPORTED_STATE);
    return rejected >= m_FrameRejectBaseline ? rejected - m_FrameRejectBaseline : rejected;
}

void RCKRenderContext::RecordFrameRenderError(CKERROR Error) {
    if (m_FrameRenderError == CK_OK && Error != CK_OK)
        m_FrameRenderError = Error;
}

void RCKRenderContext::SetDrawAnnotation(const CKDrawAnnotation *annotation) {
    if (!m_DrawAnnotationState || !annotation)
        return;
    CKDrawAnnotationStateSetPending(m_DrawAnnotationState, annotation);
}

void RCKRenderContext::ApplyDrawAnnotationDebugFlags(CKDWORD DebugFlags) {
    CKBOOL enabled = (DebugFlags & (CKRST_DEBUG_DRAWMAP_SUBMITS |
                                    CKRST_DEBUG_DRAWMAP_MARKERS)) != 0;
    if (enabled) {
        if (!m_DrawAnnotationState) {
            m_DrawAnnotationState = new CKDrawAnnotationState;
            CKDrawAnnotationStateInit(m_DrawAnnotationState);
        }
    } else if (m_DrawAnnotationState) {
        delete m_DrawAnnotationState;
        m_DrawAnnotationState = nullptr;
    }
}

void RCKRenderContext::ApplyDrawAnnotation(VXPRIMITIVETYPE primitiveType,
                                           CKDWORD indexCount,
                                           CKDWORD vertexCount) {
    CKDrawAnnotation annotation;
    char label[CKDRAW_ANNOTATION_LABEL_SIZE];
    if (!m_DrawAnnotationState || !m_RasterizerContext)
        return;
    ConsumeDrawAnnotation(&annotation, primitiveType, indexCount, vertexCount);
    CKDrawAnnotationFormatLabel(&annotation, label, sizeof(label));
    m_RasterizerContext->SetDebugMarker(label);
}

CKBOOL RCKRenderContext::ConsumeDrawAnnotation(CKDrawAnnotation *annotation,
                                               VXPRIMITIVETYPE primitiveType,
                                               CKDWORD indexCount,
                                               CKDWORD vertexCount) {
    if (!annotation)
        return FALSE;
    if (m_DrawAnnotationState &&
        CKDrawAnnotationStateConsume(m_DrawAnnotationState, annotation))
        return TRUE;
    CKDrawAnnotationStateBuildFallback(m_DrawAnnotationState, annotation,
                                       primitiveType, indexCount, vertexCount);
    return FALSE;
}

void RCKRenderContext::SetDrawCallbackObject(const CKDrawAnnotationObjectRef *object) {
    if (!m_DrawAnnotationState)
        return;
    CKDrawAnnotationStateSetCallbackObject(m_DrawAnnotationState, object);
}

CKBOOL RCKRenderContext::GetDrawCallbackObject(CKDrawAnnotationObjectRef *object) {
    if (!m_DrawAnnotationState)
        return FALSE;
    return CKDrawAnnotationStateGetCallbackObject(m_DrawAnnotationState, object);
}

void RCKRenderContext::TransformVertices(int VertexCount, VxTransformData *data, CK3dEntity *Ref) {
    if (VertexCount <= 0 || !data || !data->InVertices)
        return;

    if (Ref)
        SetWorldTransformationMatrix(Ref->GetWorldMatrix());
    const VxMatrix &world = m_WorldMatrix;
    VxMatrix vp;
    VxMatrix wvp;
    Vx3DMultiplyMatrix4(vp, m_ProjectionMatrix, m_ViewMatrix);
    Vx3DMultiplyMatrix4(wvp, vp, world);

    const unsigned int inStride = data->InStride ? data->InStride : sizeof(VxVector);
    const unsigned int outStride = data->OutStride ? data->OutStride : sizeof(VxVector4);
    const unsigned int screenStride = data->ScreenStride ? data->ScreenStride : sizeof(VxVector4);
    CKBYTE *in = static_cast<CKBYTE *>(data->InVertices);
    CKBYTE *out = static_cast<CKBYTE *>(data->OutVertices);
    CKBYTE *screen = static_cast<CKBYTE *>(data->ScreenVertices);

    CKDWORD allAnd = VXCLIP_ALL;
    float minX = 0.0f;
    float minY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;
    bool haveScreen = false;

    for (int i = 0; i < VertexCount; ++i) {
        const VxVector *src = reinterpret_cast<const VxVector *>(in + i * inStride);
        VxVector4 clip;
        clip.x = src->x * wvp[0][0] + src->y * wvp[1][0] + src->z * wvp[2][0] + wvp[3][0];
        clip.y = src->x * wvp[0][1] + src->y * wvp[1][1] + src->z * wvp[2][1] + wvp[3][1];
        clip.z = src->x * wvp[0][2] + src->y * wvp[1][2] + src->z * wvp[2][2] + wvp[3][2];
        clip.w = src->x * wvp[0][3] + src->y * wvp[1][3] + src->z * wvp[2][3] + wvp[3][3];

        if (out)
            *reinterpret_cast<VxVector4 *>(out + i * outStride) = clip;

        CKDWORD flags = 0;
        if (clip.x < -clip.w) flags |= VXCLIP_LEFT;
        if (clip.x >  clip.w) flags |= VXCLIP_RIGHT;
        if (clip.y < -clip.w) flags |= VXCLIP_BOTTOM;
        if (clip.y >  clip.w) flags |= VXCLIP_TOP;
        if (clip.z < 0.0f)    flags |= VXCLIP_FRONT;
        if (clip.z >  clip.w) flags |= VXCLIP_BACK;

        if (data->ClipFlags)
            data->ClipFlags[i] = flags;
        allAnd &= flags;

        if (screen) {
            VxVector4 dst;
            if (clip.w != 0.0f) {
                const float rhw = 1.0f / clip.w;
                const float ndcX = clip.x * rhw;
                const float ndcY = clip.y * rhw;
                dst.x = (ndcX * 0.5f + 0.5f) * m_ViewportData.ViewWidth + m_ViewportData.ViewX;
                dst.y = (0.5f - ndcY * 0.5f) * m_ViewportData.ViewHeight + m_ViewportData.ViewY;
                dst.z = clip.z * rhw;
                dst.w = rhw;
            } else {
                dst.x = dst.y = dst.z = dst.w = 0.0f;
            }
            *reinterpret_cast<VxVector4 *>(screen + i * screenStride) = dst;

            if (!haveScreen) {
                minX = maxX = dst.x;
                minY = maxY = dst.y;
                haveScreen = true;
            } else {
                if (dst.x < minX) minX = dst.x;
                if (dst.x > maxX) maxX = dst.x;
                if (dst.y < minY) minY = dst.y;
                if (dst.y > maxY) maxY = dst.y;
            }
        }
    }

    data->m_Offscreen = allAnd;
    if (haveScreen) {
        data->m_2dExtents.left = (int)minX;
        data->m_2dExtents.top = (int)minY;
        data->m_2dExtents.right = (int)maxX;
        data->m_2dExtents.bottom = (int)maxY;
    }
}

CKDWORD RCKRenderContext::ComputeBoxVisibility(const VxBbox &box, const VxMatrix &world, VxRect *extents) {
    if (!box.IsValid())
        return 1;

    VxMatrix vp;
    VxMatrix wvp;
    Vx3DMultiplyMatrix4(vp, m_ProjectionMatrix, m_ViewMatrix);
    Vx3DMultiplyMatrix4(wvp, vp, world);

    const float right = (float)m_ViewportData.ViewX + (float)m_ViewportData.ViewWidth;
    const float bottom = (float)m_ViewportData.ViewY + (float)m_ViewportData.ViewHeight;
    VxRect screen((float)m_ViewportData.ViewX, (float)m_ViewportData.ViewY, right, bottom);

    VXCLIP_FLAGS allOr = (VXCLIP_FLAGS)0;
    VXCLIP_FLAGS allAnd = (VXCLIP_FLAGS)VXCLIP_ALL;
    VxRect projected(100000000.0f, 100000000.0f, -100000000.0f, -100000000.0f);
    const XBOOL visible = VxTransformBox2D(wvp, box, &screen, &projected, allOr, allAnd);
    if (!visible)
        return 0;

    if (extents)
        *extents = projected;

    return (allOr & VXCLIP_ALL) ? 1 : 2;
}

void RCKRenderContext::SetWorldTransformationMatrix(const VxMatrix &M) {
    m_WorldMatrix = M;
    if (m_RasterizerContext) m_RasterizerContext->SetTransformMatrix(VXMATRIX_WORLD, M);
}

void RCKRenderContext::SetProjectionTransformationMatrix(const VxMatrix &M) {
    m_ProjectionMatrix = M;
    if (m_RasterizerContext) m_RasterizerContext->SetTransformMatrix(VXMATRIX_PROJECTION, M);
}

void RCKRenderContext::SetViewTransformationMatrix(const VxMatrix &M) {
    m_ViewMatrix = M;
    if (m_RasterizerContext) m_RasterizerContext->SetTransformMatrix(VXMATRIX_VIEW, M);
}

const VxMatrix &RCKRenderContext::GetWorldTransformationMatrix() {
    if (m_RasterizerContext) {
        VxMatrix current;
        if (m_RasterizerContext->GetTransformMatrix(VXMATRIX_WORLD, current)) {
            m_QueriedWorldMatrix = current;
            return m_QueriedWorldMatrix;
        }
    }
    return m_WorldMatrix;
}

const VxMatrix &RCKRenderContext::GetProjectionTransformationMatrix() {
    if (m_RasterizerContext) {
        VxMatrix current;
        if (m_RasterizerContext->GetTransformMatrix(VXMATRIX_PROJECTION, current)) {
            m_QueriedProjectionMatrix = current;
            return m_QueriedProjectionMatrix;
        }
    }
    return m_ProjectionMatrix;
}

const VxMatrix &RCKRenderContext::GetViewTransformationMatrix() {
    if (m_RasterizerContext) {
        VxMatrix current;
        if (m_RasterizerContext->GetTransformMatrix(VXMATRIX_VIEW, current)) {
            m_QueriedViewMatrix = current;
            return m_QueriedViewMatrix;
        }
    }
    return m_ViewMatrix;
}

CKBOOL RCKRenderContext::SetUserClipPlane(CKDWORD ClipPlaneIndex, const VxPlane &PlaneEquation) {
    if (ClipPlaneIndex >= 6)
        return FALSE;

    if (m_RasterizerContext && !m_RasterizerContext->SetUserClipPlane(ClipPlaneIndex, PlaneEquation))
        return FALSE;
    m_UserClipPlanes[ClipPlaneIndex] = PlaneEquation;
    return TRUE;
}

CKBOOL RCKRenderContext::GetUserClipPlane(CKDWORD ClipPlaneIndex, VxPlane &PlaneEquation) {
    if (ClipPlaneIndex >= 6)
        return FALSE;

    if (m_RasterizerContext)
        return m_RasterizerContext->GetUserClipPlane(ClipPlaneIndex, PlaneEquation);
    PlaneEquation = m_UserClipPlanes[ClipPlaneIndex];
    return TRUE;
}

// IDA: 0x1006823b - Internal 2D picking method
CK2dEntity *RCKRenderContext::_Pick2D(const Vx2DVector &pt, CKBOOL ignoreUnpickable) {
    // IDA lines 9-13: Copy point and adjust to local coordinates
    float x = pt.x;
    float y = pt.y;
    x = x - (float) m_Settings.m_Rect.left;
    y = y - (float) m_Settings.m_Rect.top;

    Vx2DVector localPt;
    localPt.x = x;
    localPt.y = y;

    // IDA line 14-15: Try foreground 2D root first (Get2dRoot(0) = foreground)
    RCK2dEntity *root = (RCK2dEntity *) Get2dRoot(FALSE);
    CK2dEntity *result = root->Pick(localPt, ignoreUnpickable);
    if (result)
        return result;

    // IDA line 18-19: Then try background 2D root (Get2dRoot(1) = background)
    root = (RCK2dEntity *) Get2dRoot(TRUE);
    return root->Pick(localPt, ignoreUnpickable);
}

// IDA: 0x100682bc - Internal 3D picking method
CK3dEntity *RCKRenderContext::Pick3D(const Vx2DVector &pt, VxIntersectionDesc *idesc, CK3dEntity *filter, CKBOOL ignoreUnpickable) {
    // IDA line 83-85: Get object extent count, early exit if empty
    const int objCount = m_ObjectExtents.Size();
    if (objCount == 0)
        return nullptr;

    // IDA line 86-89: Copy point to local variable
    Vx2DVector localPt;
    localPt.x = pt.x;
    localPt.y = pt.y;

    // IDA line 89-90: Initialize rayStart to (0,0,0)
    VxVector rayStart(0.0f, 0.0f, 0.0f);
    VxVector rayEnd;

    // IDA line 91-98: Viewport bounds check
    const float viewX = (float) m_ViewportData.ViewX;
    const float viewY = (float) m_ViewportData.ViewY;

    if (localPt.x < viewX || localPt.y < viewY)
        return nullptr;

    const float viewWidth = (float) m_ViewportData.ViewWidth;
    const float viewHeight = (float) m_ViewportData.ViewHeight;

    if (viewWidth <= 0.0f || viewHeight <= 0.0f)
        return nullptr;

    if (viewX + viewWidth < localPt.x || viewY + viewHeight < localPt.y)
        return nullptr;

    // IDA line 99: Calculate inverse view width
    const float invViewWidth = 1.0f / viewWidth;

    // =========================================================================
    // Path 1: Camera-relative picking using m_Extents (IDA: 0x100683b3-0x100687c0)
    // =========================================================================
    const int extCount = m_Extents.Size();
    if (extCount > 0) {
        VxIntersectionDesc tempDesc;

        // IDA line 105: Iterate extents backward
        for (int i = extCount - 1; i >= 0; --i) {
            CKRenderExtents *ext = &m_Extents[i];

            // IDA line 108-118: Check if point is within extent rect
            if (localPt.x < ext->m_Rect.left || ext->m_Rect.right < localPt.x)
                continue;
            if (localPt.y < ext->m_Rect.top || ext->m_Rect.bottom < localPt.y)
                continue;

            // IDA line 120-121: Get camera from extent
            CKCamera *camera = (CKCamera *) m_Context->GetObject(ext->m_Camera);
            if (!camera)
                continue;

            // IDA line 123-124: Get camera back plane and FOV
            const float backPlane = camera->GetBackPlane();
            float cameraFov = camera->GetFov();
            if ((ext->m_Flags & CK_RENDER_ADJUSTFOV) && camera->GetProjectionType() == CK_PERSPECTIVEPROJECTION) {
                const float extentHeight = ext->m_Rect.GetHeight();
                const float extentAspect = extentHeight > 0
                    ? ext->m_Rect.GetWidth() / extentHeight : viewWidth / viewHeight;
                cameraFov = AdjustPerspectiveFov(cameraFov, extentAspect, camera);
            }

            // IDA line 125-126: Initialize ray (VxRay constructor)
            VxRay ray;
            // IDA line 127-129: Get camera position and set ray origin
            camera->GetPosition(&ray.m_Origin);
            const VxMatrix &camMat = camera->GetWorldMatrix();
            ray.m_Direction.x = camMat[2][0];
            ray.m_Direction.y = camMat[2][1];
            ray.m_Direction.z = camMat[2][2];

            // IDA line 130-131: Calculate half FOV tangent
            const float halfFovTan = tanf(cameraFov * 0.5f);

            // IDA line 132: Calculate scale factor
            const float extentWidth = ext->m_Rect.GetWidth();
            const float scale = halfFovTan / (extentWidth * 0.5f);

            // IDA line 133-138: Adjust ray direction by camera right vector
            const VxVector camRight(camMat[0][0], camMat[0][1], camMat[0][2]);
            const float extCenterX = (ext->m_Rect.left + ext->m_Rect.right) * 0.5f;
            const float offsetX = (localPt.x - extCenterX) * scale;
            ray.m_Direction.x += camRight.x * offsetX;
            ray.m_Direction.y += camRight.y * offsetX;
            ray.m_Direction.z += camRight.z * offsetX;

            // IDA line 139-144: Adjust ray direction by camera up vector (subtracted)
            const VxVector camUp(camMat[1][0], camMat[1][1], camMat[1][2]);
            const float extCenterY = (ext->m_Rect.top + ext->m_Rect.bottom) * 0.5f;
            const float offsetY = (localPt.y - extCenterY) * scale;
            ray.m_Direction.x -= camUp.x * offsetY;
            ray.m_Direction.y -= camUp.y * offsetY;
            ray.m_Direction.z -= camUp.z * offsetY;

            // IDA line 145: Normalize ray direction
            ray.m_Direction.Normalize();

            // IDA line 146-147: Calculate ray end point
            VxVector rayEndPt;
            rayEndPt.x = ray.m_Origin.x + ray.m_Direction.x * backPlane;
            rayEndPt.y = ray.m_Origin.y + ray.m_Direction.y * backPlane;
            rayEndPt.z = ray.m_Origin.z + ray.m_Direction.z * backPlane;

            // IDA line 148-149: Initialize best distance and picked entity
            float bestDistance = backPlane;
            CK3dEntity *pickedEntity = nullptr;

            // IDA line 150-165: Iterate through object extents
            for (int j = 0; j < objCount; ++j) {
                CKObjectExtents *objExt = &m_ObjectExtents[j];
                RCK3dEntity *entity = (RCK3dEntity *) objExt->m_Entity;

                // IDA line 153: Skip null entities and apply filter
                if (!entity)
                    continue;
                if (filter && entity != (RCK3dEntity *) filter)
                    continue;
                // IDA: Check pickable flag unless ignoreUnpickable
                if (!ignoreUnpickable && (entity->GetMoveableFlags() & VX_MOVEABLE_PICKABLE) == 0)
                    continue;

                // IDA line 155: Get bounding box
                const VxBbox &bbox = entity->GetBoundingBox(FALSE);

                // IDA line 156-163: Test ray-box intersection, then ray intersection
                if (VxIntersect::RayBox(ray, bbox)) {
                    if (entity->RayIntersection(&ray.m_Origin, &rayEndPt, &tempDesc, nullptr, CKRAYINTERSECTION_SEGMENT)) {
                        if (tempDesc.Distance < bestDistance) {
                            memcpy(idesc, &tempDesc, sizeof(VxIntersectionDesc));
                            bestDistance = tempDesc.Distance;
                            pickedEntity = (CK3dEntity *) entity;
                        }
                    }
                }
            }

            // IDA line 166-167: If found, return picked entity
            if (pickedEntity)
                return pickedEntity;

            // IDA line 168-169: If extent has CLEARBACK flag, return null (stop searching)
            if ((ext->m_Flags & CK_RENDER_CLEARBACK) != 0)
                return nullptr;
        }
    }

    // =========================================================================
    // Path 2: Standard picking using m_ObjectExtents (IDA: 0x100687db-0x10068ab4)
    // =========================================================================

    // IDA line 175-176: Calculate normalized screen coordinates
    const float nx = (localPt.x - viewX + localPt.x - viewX) * invViewWidth - 1.0f;
    const float ny = (viewY - localPt.y + viewY - localPt.y + viewHeight) * invViewWidth;

    // IDA line 177-190: Calculate ray start/end based on perspective mode
    if (m_Perspective) {
        // IDA line 179-182: Perspective projection
        const float halfFovTan = tanf((m_Camera ? m_Fov : ComputeProjectionFov(
            m_Fov, viewWidth / viewHeight, GetAttachedCamera())) * 0.5f);
        rayEnd.x = nx * m_NearPlane * halfFovTan;
        rayEnd.y = ny * m_NearPlane * halfFovTan;
    } else {
        // IDA line 186-189: Orthographic projection
        rayStart.x = nx / m_Zoom;
        rayEnd.x = rayStart.x;
        rayStart.y = ny / m_Zoom;
        rayEnd.y = rayStart.y;
    }

    // IDA line 191: Set ray end Z to near plane
    rayEnd.z = m_NearPlane;

    // IDA line 192-195: Initialize best distance and result entity
    float bestDistance = 1.0e30f;
    CK3dEntity *bestEntity = nullptr;
    RCK3dEntity *currentEntity = nullptr;
    VxIntersectionDesc tempDesc;

    // IDA line 196-248: Iterate through object extents
    for (int k = 0; k < objCount; ++k) {
        CKObjectExtents *ext = &m_ObjectExtents[k];
        currentEntity = (RCK3dEntity *) ext->m_Entity;

        // IDA line 199: Skip null entities and apply filter
        if (!currentEntity)
            continue;
        if (filter && currentEntity != (RCK3dEntity *) filter)
            continue;
        // IDA: Check pickable flag unless ignoreUnpickable
        if (!ignoreUnpickable && (currentEntity->GetMoveableFlags() & VX_MOVEABLE_PICKABLE) == 0)
            continue;

        // IDA line 201-212: Check if point is within object extent rect
        if (localPt.x > ext->m_Rect.right)
            continue;
        if (localPt.x < ext->m_Rect.left)
            continue;
        if (localPt.y > ext->m_Rect.bottom)
            continue;
        if (localPt.y < ext->m_Rect.top)
            continue;

        // IDA line 214-215: Clear temp descriptor
        memset(&tempDesc, 0, sizeof(tempDesc));

        // IDA line 216: Get transformed intersection point
        VxVector transformedPt;

        // IDA line 216-228: Check mesh Pick2D
        if (currentEntity->GetCurrentMesh()) {
            RCKMesh *mesh = (RCKMesh *) currentEntity->GetCurrentMesh();
            if (mesh->Pick2D(localPt, &tempDesc, this, currentEntity)) {
                // IDA line 220: Transform intersection point to root entity space
                currentEntity->Transform(&transformedPt, &tempDesc.IntersectionPoint, m_RenderedScene->m_RootEntity);

                // IDA line 221-222: Calculate distance from rayStart
                VxVector diff;
                diff.x = transformedPt.x - rayStart.x;
                diff.y = transformedPt.y - rayStart.y;
                diff.z = transformedPt.z - rayStart.z;
                const float dist = diff.Magnitude();

                // IDA line 223-227: Update best if closer
                if (dist < bestDistance) {
                    memcpy(idesc, &tempDesc, sizeof(VxIntersectionDesc));
                    bestDistance = dist;
                    bestEntity = (CK3dEntity *) currentEntity;
                }
            }
        }

        // IDA line 231-242: Ray intersection test
        CK3dEntity *refEntity = m_RenderedScene ? m_RenderedScene->m_RootEntity : nullptr;
        if (currentEntity->RayIntersection(&rayStart, &rayEnd, &tempDesc, refEntity, CKRAYINTERSECTION_DEFAULT)) {
            if (tempDesc.Distance < bestDistance) {
                memcpy(idesc, &tempDesc, sizeof(VxIntersectionDesc));
                bestDistance = tempDesc.Distance;
                bestEntity = (CK3dEntity *) currentEntity;
            }
        }
    }

    // IDA line 249: Return best entity found
    return bestEntity;
}

// Native int overload: 0x1006810C. SDL delegates to the point implementation.
CKRenderObject *RCKRenderContext::Pick(int x, int y, CKPICKRESULT *oRes, CKBOOL iIgnoreUnpickable) {
    CKPOINT pt = {x, y};
    return Pick(pt, oRes, iIgnoreUnpickable);
}

// Native CKPOINT wrapper: 0x100680E1; the shared SDL implementation lives here.
CKRenderObject *RCKRenderContext::Pick(CKPOINT pt, CKPICKRESULT *oRes, CKBOOL iIgnoreUnpickable) {
    // IDA line 14: Initialize VxIntersectionDesc
    VxIntersectionDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.FaceIndex = -1;

    // IDA line 15-17: Convert screen point to local coordinates (relative to render context window)
    Vx2DVector localPt;
    localPt.y = (float) (pt.y - m_Settings.m_Rect.top);
    localPt.x = (float) (pt.x - m_Settings.m_Rect.left);

    // IDA line 18: Pick 3D objects
    CK3dEntity *obj = Pick3D(localPt, &desc, nullptr, iIgnoreUnpickable);

    // IDA line 19-34: Fill result structure if provided
    if (oRes) {
        // IDA line 21-22: Convert local coords back to screen coords for 2D picking
        localPt.x = (float) m_Settings.m_Rect.left + localPt.x;
        localPt.y = (float) m_Settings.m_Rect.top + localPt.y;

        // IDA line 23: Also pick 2D entities
        CK2dEntity *sprite = _Pick2D(localPt, iIgnoreUnpickable);

        // IDA line 24-29: Copy intersection data from desc to oRes
        oRes->IntersectionPoint = desc.IntersectionPoint;
        oRes->IntersectionNormal = desc.IntersectionNormal;
        oRes->TexU = desc.TexU;
        oRes->TexV = desc.TexV;
        oRes->Distance = desc.Distance;
        oRes->FaceIndex = desc.FaceIndex;

        // IDA line 30-34: Set Sprite to 2D entity ID if found
        if (sprite) {
            oRes->Sprite = sprite->GetID();
        } else {
            oRes->Sprite = 0;
        }
    }

    // IDA line 36: Return 3D picked object (or null if none)
    return obj;
}

// IDA: 0x1006ED80 - Rectangle intersection test
// Returns: 0 = no intersection, 1 = fully contained, 2 = partial intersection
static int RectIntersectTest(const VxRect *a, const VxRect *b) {
    // IDA line 23-28: Check a.left >= b.right (no intersection)
    if (a->left >= b->right)
        return 0;
    // IDA line 29-30: Check a.right < b.left (no intersection)
    if (a->right < b->left)
        return 0;
    // IDA line 31-36: Check a.top >= b.bottom (no intersection)
    if (a->top >= b->bottom)
        return 0;
    // IDA line 37-38: Check a.bottom < b.top (no intersection)
    if (a->bottom < b->top)
        return 0;

    // IDA line 39-40: Check if a.left < b.left (partial)
    if (a->left < b->left)
        return 2;
    // IDA line 41-46: Check if a.right > b.right (partial)
    if (a->right > b->right)
        return 2;
    // IDA line 47-48: Check if a.top < b.top (partial)
    if (a->top < b->top)
        return 2;
    // IDA line 49-56: Check if a.bottom > b.bottom (partial), else fully inside
    if (a->bottom > b->bottom)
        return 2;

    // Fully contained
    return 1;
}

// IDA: 0x10068abc
CKERROR RCKRenderContext::RectPick(const VxRect &r, XObjectPointerArray &oObjects, CKBOOL Intersect) {
    // IDA line 29-30: Return error if oObjects is null (shouldn't happen with reference, but matches IDA check)
    // In C++ with reference this check is not needed, but we keep the logic flow

    // IDA line 31-34: Convert rect to local integer coordinates
    int localLeft = (int) r.left - m_Settings.m_Rect.left;
    int localTop = (int) r.top - m_Settings.m_Rect.top;
    int localRight = (int) r.right - m_Settings.m_Rect.left;
    int localBottom = (int) r.bottom - m_Settings.m_Rect.top;

    // IDA line 35-36: Initialize temp rects
    VxRect extRect;
    VxRect homogRect;

    // IDA line 37: Copy input rect to pickRect
    VxRect pickRect = r;

    // IDA line 38-41: Create offset and apply to pickRect (sub_10060010)
    Vx2DVector offset;
    offset.x = (float) m_Settings.m_Rect.left;
    offset.y = (float) m_Settings.m_Rect.top;
    pickRect.left -= offset.x;
    pickRect.right -= offset.x;
    pickRect.top -= offset.y;
    pickRect.bottom -= offset.y;

    // IDA line 42: Normalize pickRect (sub_1006ED20)
    pickRect.Normalize();

    // IDA line 43-66: Iterate through 3D entities in rendered scene
    if (m_RenderedScene) {
        for (CK3dEntity **it = (CK3dEntity **) m_RenderedScene->m_3DEntities.Begin();
             it != (CK3dEntity **) m_RenderedScene->m_3DEntities.End(); ++it) {
            CK3dEntity *ent = *it;
            if (!ent)
                continue;

            // IDA line 52: Check if interface object (ObjectFlags & 2) (sub_10060380)
            if ((ent->GetObjectFlags() & CK_OBJECT_INTERFACEOBJ) != 0)
                continue;

            // IDA line 54: Check if visible
            if (!ent->IsVisible())
                continue;

            // IDA line 56: Get render extents
            ent->GetRenderExtents(extRect);

            // IDA line 57-61: Test intersection
            int result = RectIntersectTest(&extRect, &pickRect);
            if (result != 0) {
                // IDA line 60: If not Intersect mode OR result is not partial (2)
                if (!Intersect || result != 2) {
                    // IDA line 61: InsertFront
                    oObjects.PushFront(ent);
                }
            }
        }
    }

    // IDA line 67-85: Iterate through background 2D entities (Get2dRoot(1))
    {
        CK2dEntity *current = nullptr;
        CK2dEntity *root2D = Get2dRoot(TRUE);
        while (true) {
            current = root2D->HierarchyParser(current);
            if (!current)
                break;

            // IDA line 75: Skip interface objects (ObjectFlags & 1)
            if ((current->GetObjectFlags() & CK_OBJECT_INTERFACEOBJ) != 0)
                continue;
            // IDA line 75: Skip non-pickable 2D entities (Flags & 0x80)
            if ((current->GetFlags() & CK_2DENTITY_NOTPICKABLE) != 0)
                continue;

            // IDA line 77: Get extents
            current->GetExtents(homogRect, extRect);

            // IDA line 78-82: Test intersection
            int result = RectIntersectTest(&extRect, &pickRect);
            if (result != 0) {
                if (!Intersect || result != 2) {
                    oObjects.PushFront(current);
                }
            }
        }
    }

    // IDA line 86-104: Iterate through foreground 2D entities (Get2dRoot(0))
    {
        CK2dEntity *current = nullptr;
        CK2dEntity *root2D = Get2dRoot(FALSE);
        while (true) {
            current = root2D->HierarchyParser(current);
            if (!current)
                break;

            // IDA line 94: Skip interface objects
            if ((current->GetObjectFlags() & CK_OBJECT_INTERFACEOBJ) != 0)
                continue;
            // IDA line 94: Skip non-pickable 2D entities
            if ((current->GetFlags() & CK_2DENTITY_NOTPICKABLE) != 0)
                continue;

            // IDA line 96: Get extents
            current->GetExtents(homogRect, extRect);

            // IDA line 97-101: Test intersection
            int result = RectIntersectTest(&extRect, &pickRect);
            if (result != 0) {
                if (!Intersect || result != 2) {
                    oObjects.PushFront(current);
                }
            }
        }
    }

    // IDA line 105: Return CK_OK
    return CK_OK;
}

void RCKRenderContext::AttachViewpointToCamera(CKCamera *cam) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    // IDA: 0x1006b92d
    if (cam) {
        cam->ModifyObjectFlags(0, CK_OBJECT_UPTODATE);
        m_RenderedScene->m_AttachedCamera = cam;

        // Copy camera's world matrix to root entity
        const VxMatrix &worldMat = cam->GetWorldMatrix();
        m_RenderedScene->m_RootEntity->SetWorldMatrix(worldMat);

        int &s_attachLogCount = CKRenderContextLogLimits().CameraAttach;
        if (CameraAttachLogEnabled(m_Context) && s_attachLogCount < 16) {
            CK3dEntity *target = cam->GetClassID() == CKCID_TARGETCAMERA ? cam->GetTarget() : nullptr;
            int aspectWidth = 0;
            int aspectHeight = 0;
            cam->GetAspectRatio(aspectWidth, aspectHeight);
            CK_LOG_FMT("RenderContext",
                       "AttachViewpointToCamera #%d: camera=%p name=%s class=%d target=%p targetName=%s fov=%.3f near=%.3f far=%.3f aspect=%d:%d pos=(%.3f %.3f %.3f) dir=(%.3f %.3f %.3f)",
                       s_attachLogCount,
                       (void *)cam,
                       cam->GetName() ? cam->GetName() : "",
                       cam->GetClassID(),
                       (void *)target,
                       target && target->GetName() ? target->GetName() : "",
                       cam->GetFov(), cam->GetFrontPlane(), cam->GetBackPlane(),
                       aspectWidth, aspectHeight,
                       worldMat[3][0], worldMat[3][1], worldMat[3][2],
                       worldMat[2][0], worldMat[2][1], worldMat[2][2]);
            ++s_attachLogCount;
        }

        if (cam->GetFlags() & CK_3DENTITY_CAMERAIGNOREASPECT) {
            SetFullViewport(&m_ViewportData, m_Settings.m_Rect.right, m_Settings.m_Rect.bottom);
        }
    }
}

void RCKRenderContext::DetachViewpointFromCamera() {
    m_RenderedScene->m_AttachedCamera = nullptr;
}

CKCamera *RCKRenderContext::GetAttachedCamera() {
    // IDA: 0x1006b919
    return (CKCamera *) m_RenderedScene->m_AttachedCamera;
}

CK3dEntity *RCKRenderContext::GetViewpoint() {
    return m_RenderedScene->GetRootEntity();
}

CKMaterial *RCKRenderContext::GetBackgroundMaterial() {
    // IDA: 0x1006b7b3
    return m_RenderedScene->m_BackgroundMaterial;
}

void RCKRenderContext::GetBoundingBox(VxBbox *BBox) {
    // IDA: 0x1006bbd9
    if (!BBox) return;

    BBox->Min = VxVector(1e30f, 1e30f, 1e30f);
    BBox->Max = VxVector(-1e30f, -1e30f, -1e30f);

    // Iterate scene graph root node children
    CKSceneGraphRootNode *rootNode = &m_RenderManager->m_SceneGraphRootNode;
    int count = rootNode->m_Children.Size();
    for (int i = 0; i < count; ++i) {
        CKSceneGraphNode *node = rootNode->m_Children[i];
        if (node && node->m_Entity) {
            RCK3dEntity *ent = node->m_Entity;
            if (ent->IsInRenderContext(this)) {
                node->ComputeHierarchicalBox();
                BBox->Merge(node->m_Bbox);
            }
        }
    }
}

void RCKRenderContext::GetStats(VxStats *stats) {
    // IDA: 0x1006bbb5
    if (stats) memcpy(stats, &m_Stats, sizeof(VxStats));
}

void RCKRenderContext::SetCurrentMaterial(CKMaterial *mat, CKBOOL Lit) {
    if (mat) {
        mat->SetAsCurrent(this, Lit, 0);
    } else if (m_RasterizerContext) {
        m_RasterizerContext->SetMaterial(nullptr);
        DisableTextureStagesFrom(0);
    }
}

void RCKRenderContext::Activate(CKBOOL active) {
    m_Active = active;
}

int RCKRenderContext::DumpToMemory(const VxRect *iRect, VXBUFFER_TYPE buffer, VxImageDescEx &desc) {
    if (!m_RasterizerContext || !m_RasterizerContext->IsIdle())
        return FALSE;
    CKRECT region;
    const CKRECT *regionPtr = VxRectToRegion(iRect, region);
    return m_RasterizerContext->CopyToMemoryBuffer(regionPtr, buffer, desc);
}

int RCKRenderContext::CopyToVideo(const VxRect *iRect, VXBUFFER_TYPE buffer, VxImageDescEx &desc) {
    if (!m_RasterizerContext)
        return FALSE;
    CKRECT region;
    const CKRECT *regionPtr = VxRectToRegion(iRect, region);
    return m_RasterizerContext->CopyFromMemoryBuffer(regionPtr, buffer, desc);
}

CKERROR RCKRenderContext::DumpToFile(CKSTRING filename, const VxRect *rect, VXBUFFER_TYPE buffer) {
    if (!filename)
        return CKERR_INVALIDPARAMETER;
    if (!m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;
    VxImageDescEx image = {};
    image.Size = sizeof(image);
    const int imageSize = DumpToMemory(rect, buffer, image);
    if (imageSize <= 0)
        return CKERR_INVALIDPARAMETER;

    XArray<CKBYTE> pixels(imageSize);
    image.Image = pixels.Begin();
    if (DumpToMemory(rect, buffer, image) <= 0)
        return CKERR_INVALIDPARAMETER;

    return CKSaveBitmap(filename, image) ? CK_OK : CKERR_NOSAVEPLUGINS;
}

CKBOOL RCKRenderContext::QueueTextureCopy(RCKTexture *texture,
                                          const VxRect *source,
                                          const VxRect *destination,
                                          int cubeMapFace) {
    if (!texture || !m_RasterizerContext)
        return FALSE;

    CKRenderContextReadback *request = new CKRenderContextReadback(this, CK_READBACK_TEXTURE);
    request->Target = texture->GetID();
    request->CubeMapFace = cubeMapFace;
    if (destination) {
        request->Destination = *destination;
        request->HasDestination = TRUE;
    }
    CKRECT region;
    const CKRECT *regionPtr = VxRectToRegion(source, region);
    if (!m_RasterizerContext->RequestReadback(regionPtr, VXBUFFER_BACKBUFFER,
                                              &RCKRenderContext::ReadbackCallback, request)) {
        delete request;
        return FALSE;
    }
    return TRUE;
}

CKBOOL RCKRenderContext::QueueSpriteCopy(RCKSprite *sprite,
                                         const VxRect *source,
                                         const VxRect *destination) {
    if (!sprite || !m_RasterizerContext)
        return FALSE;

    CKRenderContextReadback *request = new CKRenderContextReadback(this, CK_READBACK_SPRITE);
    request->Target = sprite->GetID();
    if (destination) {
        request->Destination = *destination;
        request->HasDestination = TRUE;
    }
    CKRECT region;
    const CKRECT *regionPtr = VxRectToRegion(source, region);
    if (!m_RasterizerContext->RequestReadback(regionPtr, VXBUFFER_BACKBUFFER,
                                              &RCKRenderContext::ReadbackCallback, request)) {
        delete request;
        return FALSE;
    }
    return TRUE;
}

void RCKRenderContext::CancelReadbacks() {
    while (m_Readbacks) {
        CKRenderContextReadback *request = m_Readbacks;
        m_Readbacks = request->Next;
        request->Owner = nullptr;
        request->Next = nullptr;
    }
}

void RCKRenderContext::ReadbackCallback(void *user, const CKRECT *rect, VXBUFFER_TYPE buffer,
                                        const VxImageDescEx *image, CKBOOL success) {
    (void) rect;
    (void) buffer;
    CKRenderContextReadback *request = static_cast<CKRenderContextReadback *>(user);
    if (!request)
        return;
    RCKRenderContext *owner = request->Owner;
    if (success && image && image->Image && owner && !owner->m_DeviceDestroying && owner->m_Context) {
        CKObject *object = owner->m_Context->GetObject(request->Target);
        const VxRect *destination = request->HasDestination ? &request->Destination : nullptr;
        if (request->Purpose == CK_READBACK_TEXTURE && object &&
            CKIsChildClassOf(object, CKCID_TEXTURE)) {
            static_cast<RCKTexture *>(object)->ApplyContextCopy(owner, *image, destination,
                                                                request->CubeMapFace);
        } else if (request->Purpose == CK_READBACK_SPRITE && object &&
                   CKIsChildClassOf(object, CKCID_SPRITE)) {
            static_cast<RCKSprite *>(object)->ApplyContextCopy(owner, *image, destination);
        }
    }
    delete request;
}

VxDirectXData *RCKRenderContext::GetDirectXInfo() {
    // IDA: 0x1006bb75
    // No native DirectDraw/Direct3D objects are exposed by the SDL interface.
    return nullptr;
}

void RCKRenderContext::WarnEnterThread() {
    // Legacy API-context thread migration is not supported. The portable
    // engine and rasterizer calls must run on the render thread.
}

void RCKRenderContext::WarnExitThread() {
    // See WarnEnterThread; this does not release or migrate a graphics context.
}

// IDA: 0x10068220
CK2dEntity *RCKRenderContext::Pick2D(const Vx2DVector &v) {
    return _Pick2D(v, FALSE);
}

CKBOOL RCKRenderContext::SetRenderTarget(CKTexture *texture, int CubeMapFace) {
    // IDA: 0x1006c42d
    // Cannot set new texture target while one is already active
    if (m_TargetTexture && texture)
        return FALSE;
    if (!m_RasterizerContext)
        return FALSE;

    if (texture) {
        if (CubeMapFace < CKRST_CUBEFACE_XPOS || CubeMapFace > CKRST_CUBEFACE_ZNEG)
            return FALSE;
        if (!texture->IsCubeMap() && CubeMapFace != CKRST_CUBEFACE_XPOS)
            return FALSE;
        if (texture->IsCubeMap() &&
            (texture->GetSlotCount() != 6 || texture->GetWidth() != texture->GetHeight()))
            return FALSE;
        if (texture->GetWidth() <= 0 || texture->GetHeight() <= 0)
            return FALSE;

        RCKTexture *target = static_cast<RCKTexture *>(texture);
        if (!target->EnsureRenderTarget(this))
            return FALSE;
        // Depth buffer and framebuffer belong to the rasterizer.
        if (!m_RasterizerContext->SetTargetTexture(target->GetRstTextureIndex(),
                                                   texture->GetWidth(), texture->GetHeight(),
                                                   static_cast<CKRST_CUBEFACE>(CubeMapFace)))
            return FALSE;

        m_CubeMapFace = static_cast<CKRST_CUBEFACE>(CubeMapFace);
        m_TargetTexture = target;

        m_Settings.m_Rect.left = 0;
        m_Settings.m_Rect.top = 0;
        m_Settings.m_Rect.right = texture->GetWidth();
        m_Settings.m_Rect.bottom = texture->GetHeight();

        m_ViewportData.ViewX = 0;
        m_ViewportData.ViewY = 0;
        m_ViewportData.ViewWidth = texture->GetWidth();
        m_ViewportData.ViewHeight = texture->GetHeight();

        UpdateProjection(TRUE);
        return TRUE;
    }

    if (!m_RasterizerContext->SetTargetTexture(0, 0, 0, CKRST_CUBEFACE_XPOS))
        return FALSE;

    m_TargetTexture = nullptr;
    m_CubeMapFace = CKRST_CUBEFACE_XPOS;

    m_Settings = m_WindowSettings;

    SetFullViewport(&m_ViewportData, m_Settings.m_Rect.right, m_Settings.m_Rect.bottom);
    UpdateProjection(TRUE);
    return TRUE;
}

void RCKRenderContext::AddRemoveSequence(CKBOOL Start) {
    m_Start = Start;
    if (!Start) {
        m_RenderManager->m_SceneGraphRootNode.Rebuild();
    }
}

void RCKRenderContext::SetTransparentMode(CKBOOL Trans) {
    m_TransparentMode = Trans;
    // Legacy window-background backup/compositing has no portable hook.
}

void RCKRenderContext::AddDirtyRect(CKRECT *Rect) {
    // Applies only to the unsupported legacy window-background backup path.
    (void)Rect;
}

void RCKRenderContext::RestoreScreenBackup() {
    // Applies only to the unsupported legacy window-background backup path.
}

CKDWORD RCKRenderContext::GetStencilFreeMask() {
    return m_StencilFreeMask;
}

void RCKRenderContext::UsedStencilBits(CKDWORD stencilBits) {
    // Original semantics: m_StencilFreeMask is a "used bits" mask (1 = used).
    m_StencilFreeMask |= stencilBits;
}

int RCKRenderContext::GetFirstFreeStencilBits() {
    // Original semantics: return the first bit index where the used mask is 0, else -1.
    for (int i = 0; i < 32; ++i) {
        if (((1u << i) & (CKDWORD) m_StencilFreeMask) == 0)
            return i;
    }
    return -1;
}

VxDrawPrimitiveData *RCKRenderContext::LockCurrentVB(CKDWORD VertexCount) {
    // GetDrawPrimitiveStructure supplies CPU streams and does not acquire a
    // hardware buffer. Its storage must not masquerade as a current VB lock.
    (void) VertexCount;
    return nullptr;
}

CKBOOL RCKRenderContext::ReleaseCurrentVB() {
    // There is no current hardware lock to release on the CPU stream path.
    return FALSE;
}

void RCKRenderContext::SetTextureMatrix(const VxMatrix &M, int Stage) {
    if (m_RasterizerContext)
        m_RasterizerContext->SetTransformMatrix((VXMATRIX_TYPE) (VXMATRIX_TEXTURE0 + Stage), M);
}

const VxMatrix &RCKRenderContext::GetTextureMatrix(int Stage) {
    if (Stage < 0 || Stage >= CKRST_MAX_STAGES) {
        static const VxMatrix identity = VxMatrix::Identity();
        return identity;
    }
    VxMatrix &matrix = m_QueriedTextureMatrices[Stage];
    matrix = VxMatrix::Identity();
    if (m_RasterizerContext)
        m_RasterizerContext->GetTransformMatrix((VXMATRIX_TYPE)(VXMATRIX_TEXTURE0 + Stage), matrix);
    return matrix;
}

void RCKRenderContext::SetStereoParameters(float EyeSeparation, float FocalLength) {
    // IDA: 0x10068093
    m_EyeSeparation = EyeSeparation;
    m_FocalLength = FocalLength;
}

void RCKRenderContext::GetStereoParameters(float &EyeSeparation, float &FocalLength) {
    // IDA: 0x100680b8
    EyeSeparation = m_EyeSeparation;
    FocalLength = m_FocalLength;
}

CKERROR RCKRenderContext::Create(void *Window, int Driver, CKRECT *rect, CKBOOL Fullscreen, int Bpp, int Zbpp, int StencilBpp, int RefreshRate) {
    // Initialize timing and stereo parameters
    m_SmoothedFps = 0.0f;
    m_TimeFpsCalc = 0;
    m_RenderTimeProfiler.Reset();
    if (!m_WindowDetached) {
        m_EyeSeparation = 0.4f;
        m_FocalLength = 100.0f;
    }

    // Check if another context is fullscreen
    if (m_RenderManager->GetFullscreenContext())
        return CKERR_ALREADYFULLSCREEN;

    // Must not have existing rasterizer context
    if (m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;

    // Check if forcing software driver
    if (m_RenderManager->m_ForceSoftware.Value != 0) {
        VxDriverDesc *driverToCheck = m_RenderManager->GetRenderDriverDescription(Driver);
        if (!driverToCheck || driverToCheck->IsHardware) {
            Driver = m_RenderManager->GetPreferredSoftwareDriver();
        }
    }

    // Get the rasterizer driver
    m_RasterizerDriver = m_RenderManager->GetDriver(Driver);
    if (!m_RasterizerDriver)
        return CKERR_INVALIDRENDERCONTEXT;

    m_WinHandle = Window;
    WIN_HANDLE oldParent = nullptr;
    CKRECT oldWindowRect = {0, 0, 0, 0};
    CKBOOL restoreWindowOnFailure = FALSE;

    // Get rect from parameter or window client rect
    CKRECT localRect;
    if (rect) {
        localRect = *rect;
    } else {
        VxGetClientRect(m_WinHandle, &localRect);
    }

    m_DeviceDestroying = TRUE;

    // Fullscreen keeps child render windows attached to their owner.  The Player
    // owns the top-level fullscreen transition; detaching a child render HWND
    // leaves it outside that window and breaks focus, sizing, and restore.
    if (Fullscreen) {
        oldParent = VxGetParent(m_WinHandle);
        VxGetWindowRect(m_WinHandle, &oldWindowRect);
#if !defined(VX_BACKEND_SDL3) || !VX_BACKEND_SDL3
        if (oldParent) {
            VxScreenToClient(oldParent, (CKPOINT *) &oldWindowRect.left);
            VxScreenToClient(oldParent, (CKPOINT *) &oldWindowRect.right);
        }
#endif
        restoreWindowOnFailure = TRUE;
        m_AppHandle = oldParent;
        if (!VxMoveWindow(m_WinHandle, 0, 0, localRect.right, localRect.bottom, FALSE)) {
            if (restoreWindowOnFailure) {
                VxSetParent(m_WinHandle, oldParent);
                VxMoveWindow(m_WinHandle, oldWindowRect.left, oldWindowRect.top,
                             oldWindowRect.right - oldWindowRect.left, oldWindowRect.bottom - oldWindowRect.top, FALSE);
            }
            m_DeviceDestroying = FALSE;
            return CKERR_INVALIDOPERATION;
        }
    }

    // Set viewport
    int width = localRect.right - localRect.left;
    int height = localRect.bottom - localRect.top;
    SetFullViewport(&m_ViewportData, width, height);

    m_RasterizerContext = m_RasterizerDriver->CreateContext();
    if (m_RasterizerContext) m_RasterizerContext->SetDiagnosticContext(CKRenderDiagnosticsForContext(m_Context));
    CKBOOL created = FALSE;
    if (m_RasterizerContext) {
        ApplyRenderOptions();
        created = m_RasterizerContext->Create(
            m_WinHandle, localRect.left, localRect.top,
            width, height, Bpp, Fullscreen, RefreshRate, Zbpp, StencilBpp);
    }
    if (!created) {
        if (!m_RasterizerContext || m_RasterizerDriver->DestroyContext(m_RasterizerContext)) {
            m_RasterizerContext = nullptr;
            m_RasterizerDriver = nullptr;
        }
        if (Fullscreen && restoreWindowOnFailure) {
            VxSetParent(m_WinHandle, oldParent);
            VxMoveWindow(m_WinHandle, oldWindowRect.left, oldWindowRect.top,
                         oldWindowRect.right - oldWindowRect.left,
                         oldWindowRect.bottom - oldWindowRect.top, FALSE);
        }
        m_DeviceDestroying = FALSE;
        return CKERR_CANCREATERENDERCONTEXT;
    }
    m_RenderManager->RefreshDriverCaps(Driver);

    if (!m_RenderManager->RegisterRasterizerContext(
            m_RasterizerContext, Driver)) {
        if (m_RasterizerDriver->DestroyContext(m_RasterizerContext)) {
            m_RasterizerContext = nullptr;
            m_RasterizerDriver = nullptr;
        }
        if (Fullscreen && restoreWindowOnFailure) {
            VxSetParent(m_WinHandle, oldParent);
            VxMoveWindow(m_WinHandle, oldWindowRect.left, oldWindowRect.top,
                         oldWindowRect.right - oldWindowRect.left,
                         oldWindowRect.bottom - oldWindowRect.top, FALSE);
        }
        m_DeviceDestroying = FALSE;
        return CKERR_OUTOFMEMORY;
    }

    ApplyRenderOptions();

    m_Fullscreen = Fullscreen;

    m_WindowSettings.m_Rect.left = localRect.left;
    m_WindowSettings.m_Rect.top = localRect.top;
    m_WindowSettings.m_Rect.right = width;
    m_WindowSettings.m_Rect.bottom = height;
    m_WindowSettings.m_Bpp = Bpp > 0 ? (CKDWORD)Bpp : 32;
    m_WindowSettings.m_Zbpp = Zbpp > 0 ? (CKDWORD)Zbpp : 24;
    m_WindowSettings.m_StencilBpp =
        StencilBpp > 0 ? (CKDWORD)StencilBpp : 8;
    CKRasterizerContextDesc actual = {};
    if (m_RasterizerContext->GetDesc(&actual)) {
        m_WindowSettings.m_Rect.left = actual.PosX;
        m_WindowSettings.m_Rect.top = actual.PosY;
        m_WindowSettings.m_Rect.right = actual.Width;
        m_WindowSettings.m_Rect.bottom = actual.Height;
        m_WindowSettings.m_Bpp = actual.Bpp;
        m_WindowSettings.m_Zbpp = actual.ZBpp;
        m_WindowSettings.m_StencilBpp = actual.StencilBpp;
    }
    m_Settings = m_WindowSettings;

    SetFullViewport(&m_ViewportData, m_Settings.m_Rect.right, m_Settings.m_Rect.bottom);
    m_DriverIndex = Driver;

    // Preserve the windowed driver and settings across a fullscreen switch.
    if (!Fullscreen) {
        m_WindowDriverIndex = Driver;
        m_FullscreenSettings = m_Settings;
    }

    m_DeviceDestroying = FALSE;
    m_ProjectionUpdated = FALSE;
    if (!m_WindowDetached)
        m_Active = TRUE;
    m_VertexBufferCount = 0;
    m_DpFlags = 0;
    m_VertexBufferIndex = 0;
    m_StartIndex = -1;

    // If going fullscreen with uninitialized WinRect, save settings
    if (Fullscreen && m_WinRect.left == -1 && m_WinRect.right == -1) {
        m_FullscreenSettings = m_WindowSettings;
        m_WinRect.left = 0;
        m_WinRect.top = 0;
        m_WinRect.right = m_FullscreenSettings.m_Rect.right;
        m_WinRect.bottom = m_FullscreenSettings.m_Rect.bottom; // IDA bug: sets .right again, we fix it
    }

    return CK_OK;
}

RCKRenderContext::RCKRenderContext(CKContext *Context, CKSTRING name) : CKRenderContext(Context, name) {
    // IDA: 0x10066952

    m_Current3dEntity = nullptr;
    m_RenderManager = (RCKRenderManager *) Context->GetRenderManager();
    m_MaskFree = m_RenderManager->GetRenderContextMaskFree();
    if (!m_MaskFree) {
        m_Context->OutputToConsole("Error: no more render context mask available", TRUE);
    }
    m_WinHandle = nullptr;
    m_AppHandle = nullptr;
    m_RenderFlags = CK_RENDER_DEFAULTSETTINGS;
    m_ProjectionFlags = m_RenderFlags;
    m_RenderOptionsCallBack = nullptr;
    m_RenderOptionsArgument = nullptr;
    m_WindowDetached = FALSE;
    m_PendingDevice = nullptr;

    // Create RenderedScene
    m_RenderedScene = new CKRenderedScene(this);

    // Create UserDrawPrimitiveData
    m_UserDrawPrimitiveData = new UserDrawPrimitiveDataClass();

    m_Fullscreen = FALSE;
    m_Active = FALSE;
    m_Perspective = TRUE;
    m_ProjectionUpdated = FALSE;
    m_DeviceDestroying = FALSE;
    m_Start = FALSE;
    m_TransparentMode = FALSE;
    m_RasterizerContext = nullptr;
    m_RasterizerDriver = nullptr;
    m_DriverIndex = 0;
    m_DisplayWireframe = FALSE;
    m_TextureEnabled = TRUE;
    m_Shading = GouraudShading;
    m_Zoom = 1.0f;
    m_NearPlane = 1.0f;
    m_FarPlane = 4000.0f;
    m_Fov = PI / 4.0f;

    // Initialize viewport
    m_ViewportData.ViewX = 0;
    m_ViewportData.ViewY = 0;
    m_ViewportData.ViewWidth = 0;
    m_ViewportData.ViewHeight = 0;
    m_ViewportData.ViewZMin = 0.0f;
    m_ViewportData.ViewZMax = 1.0f;

    m_ObjectExtents.Reserve(500);

    // Clear stats
    memset(&m_Stats, 0, sizeof(m_Stats));

    // Initialize window rect
    m_WinRect.left = -1;
    m_WinRect.right = -1;
    m_WinRect.top = 0;
    m_WinRect.bottom = 0;

    // Initialize current extents
    m_CurrentExtents.left = 1000000.0f;
    m_CurrentExtents.top = 1000000.0f;
    m_CurrentExtents.bottom = -1000000.0f;
    m_CurrentExtents.right = -1000000.0f;

    m_FpsFrameCount = 0;
    m_TimeFpsCalc = 0;
    m_SmoothedFps = 0.0f;
    m_Flags = 0;
    m_RasterizerDebugFlags = CKRST_DEBUG_NONE;
    m_SceneTraversalCalls = 0;
    m_TargetTexture = nullptr;
    m_CubeMapFace = CKRST_CUBEFACE_XPOS;
    m_DrawSceneCalls = 0;
    m_SortTransparentObjects = 0;
    m_EyeSeparation = 0.4f;
    m_FocalLength = 100.0f;
    m_Camera = nullptr;
    m_PVInformation = (CKDWORD) -1;
    m_NCUTex = nullptr;
    m_DpFlags = 0;
    m_VertexBufferCount = 0;
    m_VertexBufferIndex = 0;
    m_StartIndex = (CKDWORD) -1;

    // Additional fields initialization
    m_StencilFreeMask = 0;
    m_FpsInterval = 0;
    memset(&m_Settings, 0, sizeof(m_Settings));
    memset(&m_FullscreenSettings, 0, sizeof(m_FullscreenSettings));
    memset(&m_WindowSettings, 0, sizeof(m_WindowSettings));
    m_ProjectionMatrix.Identity();
    Vx3DMatrixIdentity(m_WorldMatrix);
    Vx3DMatrixIdentity(m_ViewMatrix);
    m_FrameRenderError = CK_OK;
    m_DrawAnnotationState = nullptr;
    m_FrameRejectBaseline = 0;
    m_WindowDriverIndex = 0;
    m_Readbacks = nullptr;
}

RCKRenderContext::~RCKRenderContext() {
    CancelReadbacks();
    // Based on IDA at 0x10066ebb
    const CKBOOL destroyed = DestroyDevice();
    if (!destroyed && m_RenderManager) {
        m_RenderManager->ForgetRasterizerContext(m_PendingDevice ? m_PendingDevice : m_RasterizerContext);
        m_PendingDevice = nullptr;
        m_RasterizerContext = nullptr;
        m_RasterizerDriver = nullptr;
    }
    CKRasterizerObservation::ForgetOwner(this);
    DetachAll();
    ClearCallbacks();

    if (m_UserDrawPrimitiveData) {
        delete m_UserDrawPrimitiveData;
        m_UserDrawPrimitiveData = nullptr;
    }

    if (m_RenderedScene) {
        delete m_RenderedScene;
        m_RenderedScene = nullptr;
    }

    if (m_DrawAnnotationState) {
        delete m_DrawAnnotationState;
        m_DrawAnnotationState = nullptr;
    }

    // Release the render context mask
    if (m_RenderManager)
        m_RenderManager->ReleaseRenderContextMaskFree(m_MaskFree);
}

CKERROR RCKRenderContext::RemapDependencies(CKDependenciesContext &context) {
    return CKObject::RemapDependencies(context);
}

CKERROR RCKRenderContext::Copy(CKObject &o, CKDependenciesContext &context) {
    return CKObject::Copy(o, context);
}

CKBOOL RCKRenderContext::DestroyDevice() {
    // Based on IDA at 0x10067558
    m_DeviceDestroying = TRUE;
    ApplyDrawAnnotationDebugFlags(CKRST_DEBUG_NONE);

    CKRasterizerContext *device = m_PendingDevice ? m_PendingDevice : m_RasterizerContext;
    if (device && !device->BeginShutdown()) {
        m_DeviceDestroying = FALSE;
        return FALSE;
    }

    // Destroy the rasterizer context
    CKRasterizerContext *destroyedContext = CKRasterizerObservation::Identity(device);
    if (m_RasterizerDriver && destroyedContext &&
        !m_RasterizerDriver->DestroyContext(destroyedContext)) {
        m_DeviceDestroying = FALSE;
        return FALSE;
    }

    if (m_RenderManager)
        m_RenderManager->ForgetRasterizerContext(destroyedContext);
    CKRasterizerObservation::Forget(this, destroyedContext);

    m_PendingDevice = nullptr;
    m_RasterizerContext = nullptr;
    m_RasterizerDriver = nullptr;
    m_TargetTexture = nullptr;
    m_DeviceDestroying = FALSE;
    m_Fullscreen = FALSE;

    return TRUE;
}

void RCKRenderContext::ClearCallbacks() {
    // Based on IDA at 0x1006d7a2
    RCKRenderManager *rm = (RCKRenderManager *) m_Context->GetRenderManager();
    if (rm) {
        rm->RemoveTemporaryCallback(&m_PreRenderCallBacks);
        rm->RemoveTemporaryCallback(&m_PostRenderCallBacks);
        rm->RemoveTemporaryCallback(&m_PostSpriteRenderCallBacks);
    }

    // Clear callback containers
    m_PreRenderCallBacks.Clear();
    m_PostRenderCallBacks.Clear();
    m_PostSpriteRenderCallBacks.Clear();
}

void RCKRenderContext::OnClearAll() {
    ClearCallbacks();
    DetachAll();
    m_NCUTex = nullptr;
    SetFullViewport(&m_ViewportData, m_Settings.m_Rect.right, m_Settings.m_Rect.bottom);
}

void RCKRenderContext::PreSave(CKFile *file, CKDWORD flags) {
    CKRenderContext::PreSave(file, flags);
}

CKStateChunk *RCKRenderContext::Save(CKFile *file, CKDWORD flags) {
    return CKRenderContext::Save(file, flags);
}

CKERROR RCKRenderContext::Load(CKStateChunk *chunk, CKFile *file) {
    return CKRenderContext::Load(chunk, file);
}

void RCKRenderContext::PostLoad() {
    CKRenderContext::PostLoad();
}

void RCKRenderContext::SetFullViewport(CKViewportData *vp, int width, int height) {
    if (!vp) return;
    vp->ViewX = 0;
    vp->ViewY = 0;
    vp->ViewWidth = width;
    vp->ViewHeight = height;
    if (vp == &m_ViewportData && m_RasterizerContext)
        m_RasterizerContext->SetViewport(&m_ViewportData);
}

void RCKRenderContext::SetClipRect(VxRect *rect) {
    // IDA: 0x1006c808
    if (!rect || !m_RasterizerContext)
        return;

    int left = (int) rect->left;
    int top = (int) rect->top;
    int right = (int) rect->right;
    int bottom = (int) rect->bottom;

    const int clipWidth = right - left;
    const int clipHeight = bottom - top;
    if (clipWidth <= 0 || clipHeight <= 0)
        return;

    CKViewportData clippedViewport = m_ViewportData;
    clippedViewport.ViewX = left;
    clippedViewport.ViewY = top;
    clippedViewport.ViewWidth = clipWidth;
    clippedViewport.ViewHeight = clipHeight;
    m_RasterizerContext->SetViewport(&clippedViewport);

    const float invW = (float) (1.0 / (double) clipWidth);
    const float invH = (float) (1.0 / (double) clipHeight);
    const double dx = (double) right + left -
                      ((double) m_ViewportData.ViewWidth + 2.0 * m_ViewportData.ViewX);
    const double dy = (double) top + bottom -
                      ((double) m_ViewportData.ViewHeight + 2.0 * m_ViewportData.ViewY);

    // Crop clip space rather than replacing the camera projection. This also
    // preserves orthographic and off-center projections and their depth range.
    VxMatrix clipProj = m_ProjectionMatrix;
    const double scaleX = (double) m_ViewportData.ViewWidth / clipWidth;
    const double scaleY = (double) m_ViewportData.ViewHeight / clipHeight;
    for (int row = 0; row < 4; ++row) {
        clipProj[row][0] = (float) ((double) m_ProjectionMatrix[row][0] * scaleX -
                                  (double) m_ProjectionMatrix[row][3] * dx * invW);
        clipProj[row][1] = (float) ((double) m_ProjectionMatrix[row][1] * scaleY +
                                  (double) m_ProjectionMatrix[row][3] * dy * invH);
    }

    if (m_RasterizerContext) m_RasterizerContext->SetTransformMatrix(VXMATRIX_PROJECTION, clipProj);
}

void RCKRenderContext::SetProjectionFlags(CK_RENDER_FLAGS Flags) {
    if ((m_ProjectionFlags ^ Flags) & CK_RENDER_ADJUSTFOV)
        m_ProjectionUpdated = FALSE;
    m_ProjectionFlags = Flags;
}

float RCKRenderContext::ComputeProjectionFov(float Fov, float Aspect, CKCamera *Camera) const {
    if (!m_Perspective || !(m_ProjectionFlags & CK_RENDER_ADJUSTFOV))
        return Fov;
    return AdjustPerspectiveFov(Fov, Aspect, Camera);
}

void RCKRenderContext::UpdateProjection(CKBOOL forceUpdate) {
    if (!forceUpdate && m_ProjectionUpdated)
        return;

    if (!m_RasterizerContext)
        return;

    if (m_ViewportData.ViewWidth <= 0 || m_ViewportData.ViewHeight <= 0)
        return;

    const float aspect = (float) ((double) m_ViewportData.ViewWidth / (double) m_ViewportData.ViewHeight);

    if (m_Perspective)
        m_ProjectionMatrix.Perspective(
            ComputeProjectionFov(m_Fov, aspect, GetAttachedCamera()), aspect, m_NearPlane, m_FarPlane);
    else
        m_ProjectionMatrix.Orthographic(m_Zoom, aspect, m_NearPlane, m_FarPlane);

    // The viewport and the projection derived from it travel together: the
    // rasterizer maps clip space into m_ViewportData.
    m_RasterizerContext->SetViewport(&m_ViewportData);
    m_RasterizerContext->SetTransformMatrix(VXMATRIX_PROJECTION, m_ProjectionMatrix);
    m_ProjectionUpdated = TRUE;

    const float right = (float) m_Settings.m_Rect.right;
    const float bottom = (float) m_Settings.m_Rect.bottom;
    VxRect rect(0.0f, 0.0f, right, bottom);

    Update2dRootRect(Get2dRoot(TRUE), rect);
    Update2dRootRect(Get2dRoot(FALSE), rect);
}

void RCKRenderContext::FlushSprite3DBatchesIfNeeded() {
    // IDA: sub_1000D2F0 (0x1000D2F0)
    // Called before rendering entities to flush any pending sprite batches
    // if transparent sorting is enabled
    if (m_SortTransparentObjects) {
        if (m_Sprite3DBatches.Size() > 0) {
            CallSprite3DBatches();
        }
    }
}

void RCKRenderContext::AddSprite3DBatch(RCKSprite3D *sprite) {
    // IDA: 0x1006DBF9
    if (!sprite)
        return;

    RCKMaterial *material = static_cast<RCKMaterial *>(sprite->GetMaterial());
    if (!material)
        return;

    // Add sprite data to material's batch (returns TRUE if this is a new batch)
    if (material->AddSprite3DBatch(sprite)) {
        // If we already have pending batches and sorting is enabled, flush first
        if (m_Sprite3DBatches.Size() > 0 && m_SortTransparentObjects) {
            CallSprite3DBatches();
        }
        // Add material to the batch list
        m_Sprite3DBatches.PushBack(material);
    }
}

void RCKRenderContext::CallSprite3DBatches() {
    // IDA: 0x1006DC61
    if (m_Sprite3DBatches.Size() == 0) {
        return;
    }

    // Use original literals (do not define new constants)
    CKRenderContextStateGuard ffpState(m_RasterizerContext);

    CKBOOL ready = m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, FALSE);
    ready = m_RasterizerContext->SetRenderState(VXRENDERSTATE_WRAP0, FALSE) && ready;
    VxMatrix identity;
    Vx3DMatrixIdentity(identity);
    ready = m_RasterizerContext->SetTransformMatrix(VXMATRIX_WORLD, identity) && ready;
    if (!ready)
        RecordFrameRenderError(CKERR_INVALIDOPERATION);

    VxDrawPrimitiveData dpData{};
    dpData.TexCoordStride = sizeof(CKVertex);
    dpData.SpecularColorStride = sizeof(CKVertex);
    dpData.ColorStride = sizeof(CKVertex);
    dpData.PositionStride = sizeof(CKVertex);

    const int batchCount = m_Sprite3DBatches.Size();
    for (int i = 0; i < batchCount; ++i) {
        RCKMaterial *material = m_Sprite3DBatches[i];
        if (!material) {
            continue;
        }

        CKSprite3DBatch *batch = material->m_Sprite3DBatch;
        if (batch) {
            CKDWORD colors[2];
            colors[0] = RGBAFTOCOLOR(&material->m_MaterialData.Diffuse);
            // IDA: sub_1001BA90 => RGBAFTOCOLOR(spec) | 0xFF000000
            colors[1] = RGBAFTOCOLOR(&material->m_SpecularColor) | 0xFF000000;

            const int spriteCount = batch->m_Vertices.Size() >> 2;
            if (spriteCount && ready) {
                if (!material->SetAsCurrent(this, FALSE, 0)) {
                    RecordFrameRenderError(CKERR_INVALIDOPERATION);
                    material->FlushSprite3DBatch();
                    continue;
                }
                const CKBOOL unlit = m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, FALSE);
                const CKBOOL unwrapped = m_RasterizerContext->SetRenderState(VXRENDERSTATE_WRAP0, FALSE);
                if (!unlit || !unwrapped) {
                    RecordFrameRenderError(CKERR_INVALIDOPERATION);
                    material->FlushSprite3DBatch();
                    continue;
                }

                CKVertex *vertices = batch->m_Vertices.Begin();
                VxFillStructure(4 * spriteCount, &vertices->Diffuse, sizeof(CKVertex), 8, colors);
                batch->m_VertexCount = 4 * spriteCount;

                const int indexCount = 6 * spriteCount;
                batch->m_Indices.Resize(indexCount);

                CKWORD *indices = batch->m_Indices.Begin();
                if (indexCount > (int) batch->m_IndexCount) {
                    int v = 0;
                    for (int j = 0; j < spriteCount; ++j) {
                        indices[0] = (CKWORD) v;
                        indices[1] = (CKWORD) (v + 1);
                        indices[2] = (CKWORD) (v + 2);
                        indices[3] = (CKWORD) v;
                        indices[4] = (CKWORD) (v + 2);
                        indices[5] = (CKWORD) (v + 3);
                        v += 4;
                        indices += 6;
                    }
                    batch->m_IndexCount = indexCount;
                    indices = batch->m_Indices.Begin();
                }

                dpData.Flags = CKRST_DP_TR_VCST;
                if (batch->m_Flags) {
                    dpData.Flags |= CKRST_DP_DOCLIP;
                }
                dpData.VertexCount = 4 * spriteCount;
                dpData.PositionPtr = vertices;
                dpData.ColorPtr = &vertices->Diffuse;
                dpData.SpecularColorPtr = &vertices->Specular;
                dpData.TexCoordPtr = &vertices->tu;

                // The context draw wrapper already counts submitted triangles
                // and vertices; only the sprite-object count belongs here.
                if (DrawPrimitive(VX_TRIANGLELIST, indices, indexCount, &dpData))
                    m_Stats.NbObjectDrawn += spriteCount;
            }
        }

        material->FlushSprite3DBatch();
    }

    m_Sprite3DBatches.Resize(0);
    if (!ffpState.Restore())
        RecordFrameRenderError(CKERR_INVALIDOPERATION);
}

void RCKRenderContext::CheckObjectExtents() {
    // IDA: 0x1006d81f
    for (CKObjectExtents *it = m_ObjectExtents.Begin(); it != m_ObjectExtents.End(); ++it) {
        CK3dEntity *entity = it->m_Entity;
        if (entity) {
            if (entity->IsToBeDeleted())
                it->m_Entity = nullptr;
        }
    }
}

int RCKRenderContext::ClassifyTransparentOrder(const RCK3dEntity *a, const RCK3dEntity *b, const VxVector &cam) {
    // IDA: sub_10009BB9
    const VxBbox &localBox = a->m_LocalBoundingBox;

    const float dz = localBox.Max.z - localBox.Min.z;
    if (dz < EPSILON) {
        const VxPlane plane(a->m_WorldMatrix[2], a->m_WorldMatrix[3]);
        const float prod = plane.Classify(cam) * plane.Classify(b->m_WorldBoundingBox);
        if (prod != 0.0f)
            return (prod >= 0.0f) ? 1 : -1;
        return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cam);
    }

    const float dy = localBox.Max.y - localBox.Min.y;
    if (dy >= EPSILON) {
        const float dx = localBox.Max.x - localBox.Min.x;
        if (dx >= EPSILON)
            return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cam);

        const VxPlane plane(a->m_WorldMatrix[0], a->m_WorldMatrix[3]);
        const float prod = plane.Classify(cam) * plane.Classify(b->m_WorldBoundingBox);
        if (prod == 0.0f)
            return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cam);
        return (prod >= 0.0f) ? 1 : -1;
    }

    const VxPlane plane(a->m_WorldMatrix[1], a->m_WorldMatrix[3]);
    const float prod = plane.Classify(cam) * plane.Classify(b->m_WorldBoundingBox);
    if (prod == 0.0f)
        return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cam);
    return (prod >= 0.0f) ? 1 : -1;
}

void RCKRenderContext::RenderTransparents(CKDWORD flags) {
    // IDA: 0x1006d070
    const int count = m_TransparentObjects.Size();
    if (count <= 0)
        return;

    if (m_RenderManager && m_RenderManager->m_SortTransparentObjects.Value) {
        if (count == 1) {
            RCK3dEntity *entity = m_TransparentObjects[0];
            if (entity)
                entity->Render((CKRenderContext *) this, flags);
            return;
        }

        m_TransparentObjectsSortTimeProfiler.Reset();

        VxMatrix view = m_ViewMatrix, projection = m_ProjectionMatrix;
        if (m_RasterizerContext) {
            VxMatrix current;
            if (m_RasterizerContext->GetTransformMatrix(VXMATRIX_VIEW, current))
                view = current;
            if (m_RasterizerContext->GetTransformMatrix(VXMATRIX_PROJECTION, current))
                projection = current;
        }
        VxMatrix viewProj;
        Vx3DMultiplyMatrix4(viewProj, projection, view);

        struct TransparentItem {
            RCK3dEntity *entity;
            float zhMin;
            float zhMax;
        };

        XArray<TransparentItem> items;
        items.Resize(count);

        for (int i = 0; i < count; ++i) {
            RCK3dEntity *entity = m_TransparentObjects[i];
            items[i].entity = entity;
            items[i].zhMin = 0.0f;
            items[i].zhMax = 0.0f;

            if (!entity)
                continue;

            if (CKIsChildClassOf(entity, CKCID_SPRITE3D)) {
                entity->m_MoveableFlags &= ~VX_MOVEABLE_UPTODATE;
                entity->UpdateBox(TRUE);
            }

            VxMatrix mvp;
            Vx3DMultiplyMatrix4(mvp, viewProj, entity->m_WorldMatrix);
            const VxBbox &bbox = entity->GetBoundingBox(TRUE);
            VxProjectBoxZExtents(mvp, bbox, items[i].zhMin, items[i].zhMax);
        }

        // IDA: uses root entity world position for tie-breaking.
        VxVector cameraPos(0.0f);
        const CK3dEntity *rootEntity = m_RenderedScene ? m_RenderedScene->GetRootEntity() : nullptr;
        if (rootEntity) {
            const VxMatrix &rootWorld = rootEntity->GetWorldMatrix();
            cameraPos = static_cast<VxVector>(rootWorld[3]);
        }

        CKBOOL noSwaps = TRUE;
        for (int i = 1; i < count; ++i) {
            for (int k = count - 1; k >= i; --k) {
                TransparentItem &curr = items[k];
                TransparentItem &prev = items[k - 1];

                if (!curr.entity || !prev.entity)
                    continue;

                const CKSceneGraphNode *currNode = curr.entity ? curr.entity->m_SceneGraphNode : nullptr;
                const CKSceneGraphNode *prevNode = prev.entity ? prev.entity->m_SceneGraphNode : nullptr;

                const CKWORD currPri = currNode ? (CKWORD) currNode->m_MaxPriority : 0;
                const CKWORD prevPri = prevNode ? (CKWORD) prevNode->m_MaxPriority : 0;

                if (currPri > prevPri) {
                    TransparentItem tmp = curr;
                    curr = prev;
                    prev = tmp;
                    noSwaps = FALSE;
                    continue;
                }

                if (currPri == prevPri) {
                    // IDA-aligned behavior (same as CKSceneGraphRootNode::SortTransparentObjects):
                    // - If projected Z ranges do NOT overlap, swap directly.
                    // - If they overlap, use the expensive tie-breaker, then a final EPSILON compare.
                    if (prev.zhMin < curr.zhMax) {
                        if (!(curr.zhMin <= prev.zhMax)) {
                            TransparentItem tmp = curr;
                            curr = prev;
                            prev = tmp;
                            noSwaps = FALSE;
                            continue;
                        }

                        const int cmp1 = ClassifyTransparentOrder(prev.entity, curr.entity, cameraPos);
                        if (cmp1 < 0) {
                            TransparentItem tmp = curr;
                            curr = prev;
                            prev = tmp;
                            noSwaps = FALSE;
                            continue;
                        }
                        if (cmp1 > 0)
                            continue;

                        const int cmp2 = ClassifyTransparentOrder(curr.entity, prev.entity, cameraPos);
                        if (cmp2 < 0)
                            continue;
                        if (cmp2 > 0) {
                            TransparentItem tmp = curr;
                            curr = prev;
                            prev = tmp;
                            noSwaps = FALSE;
                            continue;
                        }

                        if (prev.zhMin + EPSILON < curr.zhMin) {
                            TransparentItem tmp = curr;
                            curr = prev;
                            prev = tmp;
                            noSwaps = FALSE;
                        }
                    }
                }
            }

            if (noSwaps)
                break;
            noSwaps = TRUE;
        }

        m_Stats.TransparentObjectsSortTime = m_TransparentObjectsSortTimeProfiler.Current();

        for (int i = 0; i < count; ++i) {
            if (items[i].entity)
                items[i].entity->Render((CKRenderContext *) this, flags);
        }
    } else {
        for (int i = 0; i < count; ++i) {
            RCK3dEntity *entity = m_TransparentObjects[i];
            if (entity)
                entity->Render((CKRenderContext *) this, flags);
        }
    }
}

void RCKRenderContext::AddExtents2D(const VxRect &rect, CKObject *obj) {
    if (obj) {
        // Add to object extents list
        CKObjectExtents extents;
        extents.m_Rect = rect;
        extents.m_Entity = (CK3dEntity *) obj;
        extents.m_Camera = 0;
        m_ObjectExtents.PushBack(extents);
    } else {
        // Merge with current extents (no associated object)
        if (rect.left < m_CurrentExtents.left)
            m_CurrentExtents.left = rect.left;
        if (rect.top < m_CurrentExtents.top)
            m_CurrentExtents.top = rect.top;
        if (rect.right > m_CurrentExtents.right)
            m_CurrentExtents.right = rect.right;
        if (rect.bottom > m_CurrentExtents.bottom)
            m_CurrentExtents.bottom = rect.bottom;
    }
}

//=============================================================================
// Static Class Registration Methods
//=============================================================================

CKObject *RCKRenderContext::CreateInstance(CKContext *Context) {
    return new RCKRenderContext(Context, nullptr);
}

CKSTRING RCKRenderContext::GetClassName() {
    return "Render Context";
}

int RCKRenderContext::GetDependenciesCount(int mode) {
    return 0;
}

CKSTRING RCKRenderContext::GetDependencies(int i, int mode) {
    return nullptr;
}

void RCKRenderContext::Register() {
    CKCLASSNOTIFYFROMCID(RCKRenderContext, CKCID_RENDEROBJECT);
    CKCLASSNOTIFYFROMCID(RCKRenderContext, CKCID_TEXTURE);
}

void RCKRenderContext::PrepareCameras(CK_RENDER_FLAGS Flags) {
    Flags = ResolveRenderFlags(Flags);
    if (Flags & CK_RENDER_SKIPALL)
        return;
    SetProjectionFlags(Flags);
    m_RenderedScene->PrepareCameras(Flags);
}

// ============================================================
// UserDrawPrimitiveDataClass implementation
// IDA: 0x1006e27e - GetStructure
// IDA: 0x1006e0f7 - ClearStructure
// IDA: 0x1006e18a - AllocateStructure
// ============================================================

UserDrawPrimitiveDataClass::UserDrawPrimitiveDataClass()
    : VxDrawPrimitiveData(),
      m_Indices(nullptr),
      m_MaxIndexCount(0),
      m_MaxVertexCount(0) {
    memset((VxDrawPrimitiveData *) this, 0, sizeof(VxDrawPrimitiveData));
    memset(m_CachedDP, 0, sizeof(m_CachedDP));
}

UserDrawPrimitiveDataClass::~UserDrawPrimitiveDataClass() {
    delete[] m_Indices;
    m_Indices = nullptr;
    m_MaxIndexCount = 0;
    m_MaxVertexCount = 0;
    ClearStructure();
}

VxDrawPrimitiveData *UserDrawPrimitiveDataClass::GetStructure(CKRST_DPFLAGS DpFlags, int VertexCount) {
    // IDA: 0x1006e27e
    // If requested vertex count is larger than current allocation, reallocate
    if (VertexCount > m_MaxVertexCount) {
        ClearStructure();
        m_MaxVertexCount = VertexCount;
        AllocateStructure();
    }

    memcpy(m_CachedDP, (VxDrawPrimitiveData *) this, sizeof(VxDrawPrimitiveData));
    VxDrawPrimitiveData *cached = (VxDrawPrimitiveData *) m_CachedDP;

    cached->VertexCount = VertexCount;
    cached->Flags = DpFlags;

    // Match original behavior: null out optional pointers based on flags.
    if (!(DpFlags & CKRST_DP_SPECULAR))
        cached->SpecularColorPtr = nullptr;
    if (!(DpFlags & CKRST_DP_DIFFUSE))
        cached->ColorPtr = nullptr;
    if (!(DpFlags & CKRST_DP_LIGHT))
        cached->NormalPtr = nullptr;
    if (!(DpFlags & CKRST_DP_TWEEN)) {
        cached->TweenPositionPtr = nullptr;
        cached->TweenNormalPtr = nullptr;
    } else if (!(DpFlags & CKRST_DP_LIGHT)) {
        cached->TweenNormalPtr = nullptr;
    }

    if ((DpFlags & CKRST_DP_SPECULAR) && cached->SpecularColorPtr) {
        const bool positionT = (DpFlags & CKRST_DP_TRANSFORM) == 0;
        CKDWORD defaultSpecular = positionT ? 0xFF000000 : 0x00000000;
        VxFillStructure(VertexCount,
                        cached->SpecularColorPtr,
                        cached->SpecularColorStride,
                        sizeof(CKDWORD),
                        &defaultSpecular);
    }

    return cached;
}

void UserDrawPrimitiveDataClass::ClearStructure() {
    // IDA: 0x1006e0f7
    VxDeleteAligned(PositionPtr);
    VxDeleteAligned(NormalPtr);
    VxDeleteAligned(TweenPositionPtr);
    VxDeleteAligned(TweenNormalPtr);
    VxDeleteAligned(ColorPtr);
    VxDeleteAligned(SpecularColorPtr);
    VxDeleteAligned(TexCoordPtr);

    for (int i = 0; i < 7; ++i) {
        VxDeleteAligned(TexCoordPtrs[i]);
    }

    // Re-initialize the base structure
    memset((VxDrawPrimitiveData *) this, 0, sizeof(VxDrawPrimitiveData));
    memset(m_CachedDP, 0, sizeof(m_CachedDP));
    m_MaxVertexCount = 0;
}

void UserDrawPrimitiveDataClass::AllocateStructure() {
    // IDA: 0x1006e18a
    const int maxVertices = m_MaxVertexCount;

    // Strides must be valid; many callers rely on them.
    PositionStride = sizeof(VxVector4);
    NormalStride = sizeof(VxVector);
    TweenPositionStride = sizeof(VxVector);
    TweenNormalStride = sizeof(VxVector);
    ColorStride = sizeof(CKDWORD);
    SpecularColorStride = sizeof(CKDWORD);
    TexCoordStride = sizeof(Vx2DVector);
    for (int i = 0; i < (CKRST_MAX_STAGES - 1); ++i)
        TexCoordStrides[i] = 8;

    ColorPtr = VxNewAligned(sizeof(CKDWORD) * maxVertices, 16);         // DWORD per vertex
    SpecularColorPtr = VxNewAligned(sizeof(CKDWORD) * maxVertices, 16); // DWORD per vertex
    NormalPtr = VxNewAligned(sizeof(VxVector) * maxVertices, 16);       // VxVector (12 bytes) per vertex
    TweenPositionPtr = VxNewAligned(sizeof(VxVector) * maxVertices, 16);
    TweenNormalPtr = VxNewAligned(sizeof(VxVector) * maxVertices, 16);
    PositionPtr = VxNewAligned(sizeof(VxVector4) * maxVertices, 16);     // VxVector4 (16 bytes) per vertex
    TexCoordPtr = VxNewAligned(sizeof(Vx2DVector) * maxVertices, 16);      // Vx2DVector (8 bytes) per vertex

    for (int i = 0; i < 7; ++i) {
        TexCoordPtrs[i] = VxNewAligned(8 * maxVertices, 16); // Vx2DVector per vertex
    }

    memcpy(m_CachedDP, (VxDrawPrimitiveData *) this, sizeof(VxDrawPrimitiveData));
}

void UserDrawPrimitiveDataClass::CopySubmissionData(
    VxDrawPrimitiveData &destination,
    const VxDrawPrimitiveData *source) {
    memset(&destination, 0, sizeof(destination));
    if (!source)
        return;

    const CKDWORD extendedFlags =
        (CKRST_DP_STAGESMASK & ~CKRST_DP_STAGES0) | CKRST_DP_TWEEN;
    if ((source->Flags & extendedFlags) != 0) {
        destination = *source;
    } else {
        memcpy(&destination, source, sizeof(VxDrawPrimitiveDataSimple));
    }
}

CKWORD *UserDrawPrimitiveDataClass::GetIndices(int IndicesCount) {
    // IDA: 0x1006e332
    if (IndicesCount > m_MaxIndexCount) {
        delete[] m_Indices;
        m_Indices = new CKWORD[IndicesCount];
        m_MaxIndexCount = IndicesCount;
    }
    return m_Indices;
}
