#include "CKRenderContextDiagnostics.h"
#include "CKMaterialBindingScope.h"
#include "CKMeshDrawScope.h"
#include "CKMeshRenderScope.h"
#include "CKMeshChannelScope.h"
#include "CKMeshContextScope.h"
#include "RCKMesh.h"

#include "CKMemoryPool.h"
#include "CKStateChunk.h"
#include "CKFile.h"
#include "CKContext.h"
#include "CKScene.h"
#include "CKMaterial.h"
#include "CK3dEntity.h"
#include "CKSkin.h"
#include "CKObjectAnimation.h"
#include "CKKeyframeData.h"
#include "RCKKeyframeData.h"
#include "CKRasterizer.h"
#include "CKVertexPacking.h"
#include "RCKRenderManager.h"
#include "RCKRenderContext.h"
#include "RCK3dEntity.h"
#include "RCKMaterial.h"
#include "CKDebugLogger.h"
#include "CKRenderSettings.h"
#include "CKRenderPerfStats.h"
#include "CKRenderFrameCostStats.h"
#include "CKRenderDrawAnnotation.h"
#include "MeshStriper.h"
#include "NvStripifier.h"

#include <limits.h>
#include <stdio.h>
#include <math.h>

// External global for transparency update flag
extern CKBOOL g_UpdateTransparency;

// External VxMath normal building functions
extern void (*g_BuildNormalsFunc)(CKFace *, CKWORD *, int, VxVertex *, int);
extern void (*g_BuildFaceNormalsFunc)(CKFace *, CKWORD *, int, VxVertex *, int);

static void RestoreSceneSpecularState(RCKRenderContext *rc) {
    if (!rc || !rc->m_RenderManager)
        return;

    rc->m_RasterizerContext->SetRenderState(
        VXRENDERSTATE_SPECULARENABLE,
        rc->m_RenderManager->m_DisableSpecular.Value != 0 ? FALSE : TRUE);
}

static void CKMeshSetDrawAnnotation(RCKRenderContext *rc,
                                    CKSTRING path,
                                    CKObject *entity,
                                    RCKMesh *mesh,
                                    RCKMaterial *material,
                                    int groupIndex,
                                    int primitiveIndex,
                                    VXPRIMITIVETYPE primitiveType,
                                    CKDWORD indexCount,
                                    CKDWORD vertexCount) {
    if (!rc || !rc->m_DrawAnnotationState)
        return;

    CKDrawAnnotation annotation;
    CKDrawAnnotationInit(&annotation, CKDRAW_SOURCE_MESH);
    annotation.PrimitiveType = primitiveType;
    annotation.IndexCount = indexCount;
    annotation.VertexCount = vertexCount;
    annotation.GroupIndex = groupIndex;
    annotation.PrimitiveIndex = primitiveIndex;
    CKDrawAnnotationCopyText(annotation.Path, sizeof(annotation.Path),
                             path ? path : (CKSTRING)"");
    CKDrawAnnotationSetObject(&annotation.Entity, entity);
    CKDrawAnnotationSetObject(&annotation.Mesh, (CKObject *)mesh);
    CKDrawAnnotationSetObject(&annotation.Material, (CKObject *)material);
    rc->SetDrawAnnotation(&annotation);
}

// Mono-pass texture channels: the rasterizer folds a channel into one texture
// stage only for the two modulate blends (STAGEBLEND semantics).
static CKBOOL CKMeshMonoPassStageBlend(CKDWORD stageBlend) {
    const CKDWORD src = (stageBlend >> 4) & 0xF;
    const CKDWORD dst = stageBlend & 0xF;
    return (src == VXBLEND_ZERO && dst == VXBLEND_SRCCOLOR) ||
           (src == VXBLEND_DESTCOLOR && dst == VXBLEND_ZERO);
}

// Positive texture stages owned by an already applied built-in base effect.
// These channel ordinals supply extra mesh UV streams; they are not extra
// independently blended color layers while the base effect owns their stages.
static int CKMeshEffectStagePrefix(CKMaterial *material) {
    if (!material || !material->GetTexture(0))
        return 0;
    switch (material->GetEffect()) {
    case VXEFFECT_NONE:
    case VXEFFECT_TEXGEN:
    case VXEFFECT_TEXGENREF:
        return 0;
    case VXEFFECT_DP3:
        return 1;
    case VXEFFECT_BUMPENV:
        return material->GetTexture(1) && material->GetTexture(2) ? 2 :
            (material->GetTexture(1) || material->GetTexture(2) ? 1 : 0);
    case VXEFFECT_2TEXTURES:
        return material->GetTexture(1) ? 1 : 0;
    case VXEFFECT_3TEXTURES:
        return material->GetTexture(1) ? (material->GetTexture(2) ? 2 : 1) : 0;
    default:
        return -1; // Custom effect footprint is not determined by UV-count metadata.
    }
}

static CKBOOL CKMeshChannelEffectCanFold(CKMaterial *material) {
    const VX_EFFECT effect = material->GetEffect();
    return effect == VXEFFECT_NONE || effect == VXEFFECT_TEXGEN || effect == VXEFFECT_TEXGENREF;
}

void RCKMesh::BindMonoPassTextureChannels(RCKRenderContext *dev) {
    if (dev)
        BindMonoPassTextureChannelsChecked(dev);
}

CKDWORD RCKMesh::BindMonoPassTextureChannelsChecked(RCKRenderContext *dev, int effectStagePrefix) {
    CKRasterizerContext *rst = dev->m_RasterizerContext;
    CKWORD failedChannels = 0;
    CKBOOL deferSuffix = FALSE;
    for (int i = 0; i < m_ActiveTextureChannels.Size() && i < CKRST_MAX_TEXTURE_STAGES - 1; ++i) {
        const int channelIndex = m_ActiveTextureChannels[i];
        if (channelIndex < 0 || channelIndex >= m_MaterialChannels.Size())
            continue;
        VxMaterialChannel &channel = m_MaterialChannels[channelIndex];
        if (!channel.m_Material || !(channel.m_Flags & VXCHANNEL_ACTIVE))
            continue;
        if (i + 1 <= effectStagePrefix)
            continue; // The applied base effect owns these texture stages, including operations.
        if (!CKMeshMonoPassStageBlend(STAGEBLEND(channel.m_SourceBlend, channel.m_DestBlend)))
            continue;
        if (deferSuffix) {
            failedChannels |= static_cast<CKWORD>(1u << channelIndex);
            continue;
        }

        // A positive-stage material applies callbacks/effects through the real
        // virtual entry. Its ordinary material states must not replace the base
        // group's depth, blend, alpha-test or fill state.
        const VXRENDERSTATETYPE materialStates[] = {
            VXRENDERSTATE_CULLMODE, VXRENDERSTATE_FILLMODE, VXRENDERSTATE_SHADEMODE,
            VXRENDERSTATE_ZWRITEENABLE, VXRENDERSTATE_ZFUNC, VXRENDERSTATE_ALPHABLENDENABLE,
            VXRENDERSTATE_ALPHATESTENABLE,
            VXRENDERSTATE_ALPHAFUNC, VXRENDERSTATE_ALPHAREF, VXRENDERSTATE_TEXTUREPERSPECTIVE
        };
        const int stateCount = sizeof(materialStates) / sizeof(materialStates[0]);
        CKDWORD renderStates[sizeof(materialStates) / sizeof(materialStates[0])];
        CKBOOL readable[sizeof(materialStates) / sizeof(materialStates[0])];
        for (int state = 0; state < stateCount; ++state)
            readable[state] = rst->GetRenderState(materialStates[state], &renderStates[state]);
        const int stage = i + 1;
        CKMaterialBindingScope binding(channel.m_Material, dev, stage);
        CKBOOL accepted = channel.m_Material->SetAsCurrent(dev, FALSE, stage);
        if (binding.AllowsRenderStateOverrides()) {
            CKBOOL restored = TRUE;
            for (int state = 0; state < stateCount; ++state) {
                if (!readable[state])
                    restored = FALSE;
                else if (!rst->SetRenderState(materialStates[state], renderStates[state]))
                    restored = FALSE;
            }
            // Low 16 bits identify retryable channels. Bit 16 means the base
            // group's state could not be preserved; a texture retry cannot fix it.
            if (!restored)
                return 0x10000u | failedChannels;
        }
        if (accepted && binding.UsesDefaultTextures())
            accepted = rst->SetTextureStageState(stage, CKRST_TSS_STAGEBLEND,
                STAGEBLEND(channel.m_SourceBlend, channel.m_DestBlend));
        if (!accepted) {
            // The accepted prefix remains in the base pass. Only this group
            // retries the failed channel and its suffix in authored order.
            dev->DisableTextureStagesFrom(stage);
            failedChannels |= static_cast<CKWORD>(1u << channelIndex);
            deferSuffix = TRUE;
        }
    }
    return failedChannels;
}

CKVBuffer *RCKMesh::GetVBuffer(CKMaterialGroup *group) const {
    if (!group || !group->m_RemapData)
        return nullptr;
    return reinterpret_cast<CKVBuffer *>(group->m_RemapData);
}

void RCKMesh::DeleteVBuffer(CKMaterialGroup *group) {
    if (!group || !group->m_RemapData)
        return;
    delete reinterpret_cast<CKVBuffer *>(group->m_RemapData);
    group->m_RemapData = 0;
}

void RCKMesh::ResetMaterialGroup(CKMaterialGroup *group, int a2) {
    if (!group)
        return;

    group->m_Primitives.Resize(1);
    if (group->m_Primitives.Size() > 0) {
        // IDA: Resize to 3*a2 then back to 0 (reserve semantics)
        group->m_Primitives[0].m_Indices.Resize(3 * a2);
        group->m_Primitives[0].m_Indices.Resize(0);
        group->m_Primitives[0].m_Type = VX_TRIANGLELIST;
        group->m_Primitives[0].m_IndexBufferOffset = -1;
    }

    group->m_FaceIndices.Resize(0);
    group->m_HasValidPrimitives = 0;
    group->m_MinVertexIndex = 0x10000;
    group->m_MaxVertexIndex = 0;
    group->m_BaseVertex = 0;

    DeleteVBuffer(group);
    group->m_VertexCount = 0;
}

void RCKMesh::UpdateHasValidPrimitives(CKMaterialGroup *group) {
    if (!group)
        return;
    group->m_HasValidPrimitives = 0;
    for (int i = 0; i < group->m_Primitives.Size(); ++i) {
        if (group->m_Primitives[i].m_Indices.Size() > 0) {
            group->m_HasValidPrimitives = 1;
            return;
        }
    }
}

void RCKMesh::InvalidateHardwareBuffers(CKBOOL PreserveOnFailure) {
    RCKRenderManager *renderManager = m_Context
        ? static_cast<RCKRenderManager *>(m_Context->GetRenderManager())
        : nullptr;
    if (renderManager) {
        renderManager->DeleteMeshBuffers(this, PreserveOnFailure);
        return;
    } else if (m_RasterizerContext) {
        if (m_VertexBuffer && (m_RasterizerContext->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER) || !PreserveOnFailure))
            m_VertexBuffer = 0;
        if (m_IndexBuffer && (m_RasterizerContext->DeleteObject(m_IndexBuffer, CKRST_OBJ_INDEXBUFFER) || !PreserveOnFailure))
            m_IndexBuffer = 0;
    }

    if (!m_VertexBuffer && !m_IndexBuffer) {
        RCKMeshBufferState rasterizerState = {};
        SetRasterizerBufferState(rasterizerState);
    } else {
        m_VertexBufferReady = 0;
        m_IndexBufferReady = FALSE;
    }
}

CKVBuffer::CKVBuffer(int vertexCount) : m_Vertices(0), m_Colors(0), m_UVs(0), m_VertexRemap(0) {
    if (vertexCount)
        Resize(vertexCount);
}

CKVBuffer::~CKVBuffer() = default;

void CKVBuffer::Resize(int vertexCount) {
    m_Vertices.Resize(vertexCount);
    m_Colors.Resize(vertexCount);
    m_VertexRemap.Resize(vertexCount);
}

void CKVBuffer::Update(RCKMesh *mesh, int force) {
    if (!mesh)
        return;

    const int vertexCount = m_VertexRemap.Size();
    if (vertexCount <= 0)
        return;

    // Ensure storage matches remap size
    if (m_Vertices.Size() != vertexCount || m_Colors.Size() != vertexCount)
        Resize(vertexCount);

    const CKDWORD flags = mesh->GetFlags();

    // IDA masks: 0x28000 (pos+normal), 0x10000 (color), 0x4000 (uv + channels)
    if (force || (flags & 0x3C000) != 0) {
        if (force || (flags & 0x28000) != 0) {
            CKDWORD srcStride = 0;
            void *srcPtr = mesh->GetPositionsPtr(&srcStride);
            if (srcPtr && srcStride) {
                VxStridedData dst(&m_Vertices[0].m_Position, sizeof(VxVertex));
                VxStridedData src(srcPtr, srcStride);
                VxIndexedCopy(dst, src, sizeof(VxVector), m_VertexRemap.Begin(), vertexCount);
            }
            srcStride = 0;
            srcPtr = mesh->GetNormalsPtr(&srcStride);
            if (srcPtr && srcStride) {
                VxStridedData dst(&m_Vertices[0].m_Normal, sizeof(VxVertex));
                VxStridedData src(srcPtr, srcStride);
                VxIndexedCopy(dst, src, sizeof(VxVector), m_VertexRemap.Begin(), vertexCount);
            }
        }

        if (force || (flags & 0x10000) != 0) {
            CKDWORD srcStride = 0;
            void *srcPtr = mesh->GetColorsPtr(&srcStride);
            if (srcPtr && srcStride) {
                VxStridedData dst(&m_Colors[0].Color, sizeof(VxColors));
                VxStridedData src(srcPtr, srcStride);
                VxIndexedCopy(dst, src, sizeof(CKDWORD), m_VertexRemap.Begin(), vertexCount);
            }
            srcStride = 0;
            srcPtr = mesh->GetSpecularColorsPtr(&srcStride);
            if (srcPtr && srcStride) {
                VxStridedData dst(&m_Colors[0].Specular, sizeof(VxColors));
                VxStridedData src(srcPtr, srcStride);
                VxIndexedCopy(dst, src, sizeof(CKDWORD), m_VertexRemap.Begin(), vertexCount);
            }
        }

        if (force || (flags & 0x4000) != 0) {
            // Copy main UVs into m_Vertices UV field
            CKDWORD srcStride = 0;
            void *srcPtr = mesh->GetTextureCoordinatesPtr(&srcStride, -1);
            if (srcPtr && srcStride) {
                VxStridedData dst(&m_Vertices[0].m_UV, 32);
                VxStridedData src(srcPtr, srcStride);
                VxIndexedCopy(dst, src, 8u, m_VertexRemap.Begin(), vertexCount);
            }

            const int channelCount = mesh->GetChannelCount();
            m_UVs.Resize(channelCount);

            for (int c = 0; c < channelCount; ++c) {
                CKDWORD channelStride = 0;
                void *channelPtr = mesh->GetTextureCoordinatesPtr(&channelStride, c);
                if (!channelPtr || !channelStride) {
                    m_UVs[c].Resize(0);
                    continue;
                }

                m_UVs[c].Resize(vertexCount);
                VxStridedData dstUv(m_UVs[c].Begin(), 8);
                VxStridedData srcUv(channelPtr, channelStride);
                VxIndexedCopy(dstUv, srcUv, 8u, m_VertexRemap.Begin(), vertexCount);
            }
        }
    }
}

static CKBOOL IsRenderableMaterialGroup(const CKMaterialGroup *group) {
    return group && group->m_HasValidPrimitives && group->m_Primitives.Size() > 0;
}

static CKBOOL CKMeshAccumulateCount(CKDWORD count, CKDWORD limit, CKDWORD &total) {
    if (count > limit - total)
        return FALSE;
    total += count;
    return TRUE;
}

static CKBOOL CKMeshGroupIndicesFit(const CKMaterialGroup *group, CKDWORD vertexCount) {
    if (!group || vertexCount == 0)
        return FALSE;
    for (int primitiveIndex = 0; primitiveIndex < group->m_Primitives.Size(); ++primitiveIndex) {
        const CKPrimitiveEntry &primitive = group->m_Primitives[primitiveIndex];
        for (int index = 0; index < primitive.m_Indices.Size(); ++index) {
            if ((CKDWORD)primitive.m_Indices[index] >= vertexCount)
                return FALSE;
        }
    }
    return TRUE;
}

/**
 * @brief Progressive mesh pre-render callback for LOD processing.
 *
 * Called before rendering to update progressive mesh level based on distance/criteria.
 */
static int SnapPMVertexCount(int target, int maxVertices, int morphStep) {
    int clamped = target;
    if (clamped < 3)
        clamped = 3;
    if (clamped > maxVertices)
        clamped = maxVertices;

    if (morphStep <= 0) {
        int level = maxVertices;
        while ((level / 2) >= 3 && clamped <= (level / 2)) {
            level /= 2;
        }
        return level;
    }

    int step = morphStep;
    int offset = (maxVertices - clamped + step - 1) / step;
    int snapped = maxVertices - offset * step;
    if (snapped < 3)
        snapped = 3;
    return snapped;
}

static int ClampPMVertexCount(RCKMesh *mesh, int target) {
    if (!mesh)
        return 0;
    int maxVertices = mesh->GetVertexCount();
    int morphStep = mesh->GetPMGeoMorphStep();
    return SnapPMVertexCount(target, maxVertices, morphStep);
}

void ProgressiveMeshPreRenderCallback(CKRenderContext *ctx, CK3dEntity *entity, CKMesh *meshObj, void *data) {
    // Match IDA at 0x100238dd
    // The original callback simply calls BuildRenderMesh
    RCKMesh *mesh = (RCKMesh *) (meshObj ? meshObj : data);
    if (mesh)
        mesh->BuildRenderMesh();
}

// Constructor
RCKMesh::RCKMesh(CKContext *Context, CKSTRING name) : CKMesh(Context, name) {
    // Match IDA at 0x1001bab0

    m_ObjectFlags = CK_OBJECT_VISIBLE;

    m_VertexWeights = nullptr;
    m_Flags = VXMESH_VISIBLE | VXMESH_RENDERCHANNELS;
    m_Radius = 0.0f;
    m_ProgressiveMesh = nullptr;

    // Reserve space for material groups and create initial group
    m_MaterialGroups.Reserve(2);
    CreateNewMaterialGroup(nullptr);

    m_RasterizerContext = nullptr;
    m_VertexBuffer = 0;
    m_IndexBuffer = 0;

    // Clear local box
    memset(&m_LocalBox, 0, sizeof(m_LocalBox));

    // Initialize callback containers and other fields
    m_RenderCallbacks = nullptr;
    m_SubMeshCallbacks = nullptr;
    m_FaceChannelMask = 0;
    m_Valid = 0;
    m_VertexBufferReady = 0;
    m_IndexBufferReady = FALSE;
    m_IndexBufferIndexCount = 0;
    m_VertexBufferDpFlags = 0;
    m_VertexBufferVertexFormat = 0;
    m_VertexBufferStride = 0;
    m_VertexBufferVertexCount = 0;
    m_VertexBufferWrapAware = FALSE;
}

// Destructor
RCKMesh::~RCKMesh() {
    // Match IDA at 0x1001bc99

    // Clean up material channels (sub_1001BE0B in IDA)
    for (int i = 0; i < m_MaterialChannels.Size(); i++) {
        m_MaterialChannels[i].Clear();
    }

    // Delete render groups
    DeleteRenderGroup();

    // Remove all callbacks
    RemoveAllCallbacks();

    // Clean up vertex weights array
    if (m_VertexWeights) {
        delete m_VertexWeights;
        m_VertexWeights = nullptr;
    }

    delete m_ProgressiveMesh;
    m_ProgressiveMesh = nullptr;

    InvalidateHardwareBuffers(FALSE);
}

void RCKMesh::GetRasterizerBufferState(RCKMeshBufferState &State) const {
    State.Context = m_RasterizerContext;
    State.VertexBufferReady = m_VertexBufferReady;
    State.IndexBufferReady = m_IndexBufferReady;
    State.VertexBuffer = m_VertexBuffer;
    State.IndexBuffer = m_IndexBuffer;
    State.IndexBufferIndexCount = m_IndexBufferIndexCount;
    State.VertexBufferDpFlags = m_VertexBufferDpFlags;
    State.VertexBufferVertexFormat = m_VertexBufferVertexFormat;
    State.VertexBufferStride = m_VertexBufferStride;
    State.VertexBufferVertexCount = m_VertexBufferVertexCount;
    State.VertexBufferWrapAware = m_VertexBufferWrapAware;
}

void RCKMesh::SetRasterizerBufferState(const RCKMeshBufferState &State) {
    m_RasterizerContext = State.Context;
    m_VertexBufferReady = State.VertexBufferReady;
    m_IndexBufferReady = State.IndexBufferReady;
    m_VertexBuffer = State.VertexBuffer;
    m_IndexBuffer = State.IndexBuffer;
    m_IndexBufferIndexCount = State.IndexBufferIndexCount;
    m_VertexBufferDpFlags = State.VertexBufferDpFlags;
    m_VertexBufferVertexFormat = State.VertexBufferVertexFormat;
    m_VertexBufferStride = State.VertexBufferStride;
    m_VertexBufferVertexCount = State.VertexBufferVertexCount;
    m_VertexBufferWrapAware = State.VertexBufferWrapAware;
}

// Get class ID
// Match IDA at 0x10028ac8
CK_CLASSID RCKMesh::GetClassID() {
    return m_ClassID;
}

// Show/Hide mesh
void RCKMesh::Show(CK_OBJECT_SHOWOPTION show) {
    // Match IDA at 0x1001cdc3
    CKObject::Show(show);

    // Update mesh visibility flag
    if ((show & CKSHOW) != 0) {
        m_Flags |= VXMESH_VISIBLE; // Set visible flag
    } else {
        m_Flags &= ~VXMESH_VISIBLE; // Clear visible flag
    }
}

// Transparency methods
CKBOOL RCKMesh::IsTransparent() {
    // Match IDA at 0x1001cf38
    // Check FORCETRANSPARENCY flag
    if ((m_Flags & VXMESH_FORCETRANSPARENCY) != 0) {
        return TRUE;
    }

    // Check if transparency is up to date and not forcing update
    if (!(m_Flags & VXMESH_TRANSPARENCYUPTODATE) || g_UpdateTransparency) {
        // Set TRANSPARENCYUPTODATE flag
        m_Flags |= VXMESH_TRANSPARENCYUPTODATE;

        // Create render groups if not optimized
        if ((m_Flags & VXMESH_OPTIMIZED) == 0) {
            CreateRenderGroups();
        }

        // Clear transparency flag
        m_Flags &= ~VXMESH_HASTRANSPARENCY;

        // Check each material group for transparency (starting from index 1)
        for (int i = 1; i < m_MaterialGroups.Size(); ++i) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (group && group->m_Material && group->m_Material->IsAlphaTransparent()) {
                m_Flags |= VXMESH_HASTRANSPARENCY;
                return TRUE;
            }
        }
    }

    return (m_Flags & VXMESH_HASTRANSPARENCY) != 0;
}

void RCKMesh::SetTransparent(CKBOOL Transparency) {
    // Match IDA at 0x1001cf05
    if (Transparency) {
        m_Flags |= VXMESH_FORCETRANSPARENCY;
    } else {
        m_Flags &= ~VXMESH_FORCETRANSPARENCY;
    }
}

// Wrap mode methods
void RCKMesh::SetWrapMode(VXTEXTURE_WRAPMODE Mode) {
    // Match IDA at 0x1001ce5b
    // Bit 0 of Mode = WRAPU (0x100), Bit 1 = WRAPV (0x200)
    if ((Mode & VXTEXTUREWRAP_U) != 0) {
        m_Flags |= VXMESH_WRAPU;
    } else {
        m_Flags &= ~VXMESH_WRAPU;
    }

    if ((Mode & VXTEXTUREWRAP_V) != 0) {
        m_Flags |= VXMESH_WRAPV;
    } else {
        m_Flags &= ~VXMESH_WRAPV;
    }
}

VXTEXTURE_WRAPMODE RCKMesh::GetWrapMode() {
    // Match IDA at 0x1001cebc
    int result = 0;
    if ((m_Flags & VXMESH_WRAPU) != 0) {
        result |= VXTEXTUREWRAP_U;
    }
    if ((m_Flags & VXMESH_WRAPV) != 0) {
        result |= VXTEXTUREWRAP_V;
    }
    return (VXTEXTURE_WRAPMODE) result;
}

// Lighting mode methods
void RCKMesh::SetLitMode(VXMESH_LITMODE Mode) {
    // Match IDA at 0x1001ce04
    if (Mode) {
        m_Flags &= ~VXMESH_PRELITMODE;
    } else {
        m_Flags |= VXMESH_PRELITMODE;
    }
}

VXMESH_LITMODE RCKMesh::GetLitMode() {
    // Match IDA at 0x1001ce37
    // Returns 1 (LIT) if PRELITMODE bit is clear, 0 (PRELIT) if set
    return (m_Flags & VXMESH_PRELITMODE) ? VX_PRELITMESH : VX_LITMESH;
}

// Flags methods
CKDWORD RCKMesh::GetFlags() {
    return m_Flags;
}

void RCKMesh::SetFlags(CKDWORD Flags) {
    // Match IDA at 0x1001cd80
    m_Flags = Flags;
    // Update object transparency flag based on mesh transparency flag
    if ((m_Flags & VXMESH_VISIBLE) != 0) {
        m_ObjectFlags |= CK_OBJECT_VISIBLE;
    } else {
        m_ObjectFlags &= ~CK_OBJECT_VISIBLE;
    }
}

// Vertex data access methods
void *RCKMesh::GetPositionsPtr(CKDWORD *Stride) {
    *Stride = sizeof(VxVertex);
    return m_Vertices.Begin();
}

void *RCKMesh::GetNormalsPtr(CKDWORD *Stride) {
    // Match IDA at 0x1001c3b4
    *Stride = sizeof(VxVertex);
    if (m_Vertices.Size() > 0) {
        // Return pointer to m_Normal field (offset 12 in VxVertex)
        return &m_Vertices[0].m_Normal;
    }
    return nullptr;
}

void *RCKMesh::GetColorsPtr(CKDWORD *Stride) {
    // Match IDA at 0x1001c130
    if (m_VertexColors.Size() == 0) {
        return nullptr;
    }
    *Stride = sizeof(VxColors);
    return m_VertexColors.Begin();
}

void *RCKMesh::GetSpecularColorsPtr(CKDWORD *Stride) {
    // Match IDA at 0x1001c1f7
    *Stride = sizeof(VxColors);
    if (m_VertexColors.Size() > 0) {
        // Return pointer to specular color (offset +4 in VxColors)
        return (CKBYTE *) m_VertexColors.Begin() + 4;
    }
    return nullptr;
}

void *RCKMesh::GetTextureCoordinatesPtr(CKDWORD *Stride, int channel) {
    // Match IDA at 0x1001c59a
    if (!Stride) {
        return nullptr;
    }

    // channel == -1 means use vertex UVs
    if (channel == -1) {
        *Stride = sizeof(VxVertex);
        if (m_Vertices.Size() == 0) {
            return nullptr;
        }
        return &m_Vertices[0].m_UV;
    }

    if (channel < 0 || channel >= m_MaterialChannels.Size()) {
        return nullptr;
    }

    VxMaterialChannel &matChannel = m_MaterialChannels[channel];

    // If flag 0x800000 is set, use vertex UVs
    if ((matChannel.m_Flags & VXCHANNEL_SAMEUV) != 0) {
        *Stride = sizeof(VxVertex);
        if (m_Vertices.Size() == 0) {
            return nullptr;
        }
        return &m_Vertices[0].m_UV;
    }

    // Use channel-specific UV array
    *Stride = sizeof(VxUV);
    return matChannel.m_UVs;
}

// Vertex manipulation notifications
void RCKMesh::VertexMove() {
    // Match IDA at 0x1001e115
    m_Flags &= ~(VXMESH_BOUNDINGUPTODATE | VXMESH_PROCEDURALPOS);
    m_Flags |= VXMESH_POS_CHANGED;
    m_Valid = FALSE;
}

void RCKMesh::UVChanged() {
    // Match IDA at 0x1001e14e
    m_Flags &= ~VXMESH_PROCEDURALUV;
    m_Flags |= VXMESH_UV_CHANGED;
    m_Valid = FALSE;
}

void RCKMesh::NormalChanged() {
    // Match IDA at 0x1001e175
    m_Flags &= ~VXMESH_GENNORMALS;
    m_Flags |= VXMESH_NORMAL_CHANGED;
    m_Valid = FALSE;
}

void RCKMesh::ColorChanged() {
    // Match IDA at 0x1001e1ae
    m_Flags |= VXMESH_COLOR_CHANGED;
    m_Valid = FALSE;
}

// Normal building methods
void RCKMesh::BuildNormals() {
    // Match IDA at 0x1001e39e
    if (m_Faces.Size() == 0) return;
    if (m_Vertices.Size() == 0) return;

    m_Flags |= VXMESH_NORMAL_CHANGED | VXMESH_GENNORMALS;

    // Call the VxMath normal building function
    g_BuildNormalsFunc(m_Faces.Begin(),
                       m_FaceVertexIndices.Begin(),
                       m_Faces.Size(),
                       m_Vertices.Begin(),
                       m_Vertices.Size());
}

void RCKMesh::BuildFaceNormals() {
    // Match IDA at 0x1001e42e
    if (m_Faces.Size() == 0) return;
    if (m_Vertices.Size() == 0) return;

    // Call the VxMath face normal building function
    g_BuildFaceNormalsFunc(m_Faces.Begin(),
                           m_FaceVertexIndices.Begin(),
                           m_Faces.Size(),
                           m_Vertices.Begin(),
                           m_Vertices.Size());
}

// Vertex count management
CKBOOL RCKMesh::SetVertexCount(int Count) {
    // Match IDA at 0x1001be5f
    if (Count < 0) {
        Count = 0;
    }

    // Align to 4-byte boundary with 3 extra
    int alignedCount = (Count + 3) & ~0x03;

    int currentCount = m_Vertices.Size();
    if (currentCount == Count) {
        return TRUE;
    }

    // Resize vertex arrays - first to aligned, then to actual count
    m_Vertices.Resize(alignedCount);
    m_VertexColors.Resize(alignedCount);
    m_Vertices.Resize(Count);
    m_VertexColors.Resize(Count);

    // Initialize new vertices
    if (currentCount < Count) {
        // Initialize new vertices to zero
        VxVertex *newVertices = &m_Vertices[currentCount];
        memset(newVertices, 0, sizeof(VxVertex) * (Count - currentCount));

        // Initialize new colors with VxFillStructure pattern: {0xFFFFFFFF, 0}
        CKDWORD defaultColor[2] = {0xFFFFFFFF, 0};
        VxFillStructure(Count - currentCount, &m_VertexColors[currentCount], 8, 8, defaultColor);
    }

    // Update material channels UV data
    for (VxMaterialChannel *channel = m_MaterialChannels.Begin();
         channel != m_MaterialChannels.End();
         channel++) {
        Vx2DVector *oldUVs = channel->m_UVs;
        channel->m_UVs = nullptr;

        if (!(channel->m_Flags & VXCHANNEL_SAMEUV)) {
            channel->m_UVs = Count > 0 ? new Vx2DVector[Count] : nullptr;
            int copyCount = currentCount < Count ? currentCount : Count;
            for (int i = 0; i < copyCount; ++i) {
                if (oldUVs) {
                    channel->m_UVs[i] = oldUVs[i];
                } else {
                    channel->m_UVs[i].x = 0.0f;
                    channel->m_UVs[i].y = 0.0f;
                }
            }
            for (int i = copyCount; i < Count; ++i) {
                channel->m_UVs[i].x = 0.0f;
                channel->m_UVs[i].y = 0.0f;
            }
        }
        delete[] oldUVs;
    }

    // Update vertex weights if present
    if (m_VertexWeights) {
        const int oldWeightCount = m_VertexWeights->Size();
        m_VertexWeights->Resize(Count);
        if (oldWeightCount < Count) {
            // A partial explicit weight stream may be shorter than the vertex stream.
            memset(&(*m_VertexWeights)[oldWeightCount], 0, sizeof(float) * (Count - oldWeightCount));
        }
    }

    if (Count < currentCount) {
        int faceCount = m_Faces.Size();
        int writeFace = 0;
        for (int readFace = 0; readFace < faceCount; ++readFace) {
            CKWORD i0 = m_FaceVertexIndices[readFace * 3];
            CKWORD i1 = m_FaceVertexIndices[readFace * 3 + 1];
            CKWORD i2 = m_FaceVertexIndices[readFace * 3 + 2];
            if (i0 < Count && i1 < Count && i2 < Count) {
                if (writeFace != readFace) {
                    m_Faces[writeFace] = m_Faces[readFace];
                    m_FaceVertexIndices[writeFace * 3] = i0;
                    m_FaceVertexIndices[writeFace * 3 + 1] = i1;
                    m_FaceVertexIndices[writeFace * 3 + 2] = i2;
                }
                ++writeFace;
            }
        }
        if (writeFace != faceCount) {
            m_Faces.Resize(writeFace);
            m_FaceVertexIndices.Resize(writeFace * 3);
            m_FaceChannelMask = 0xFFFF;
        }

        int lineCount = GetLineCount();
        int writeLine = 0;
        for (int readLine = 0; readLine < lineCount; ++readLine) {
            CKWORD i0 = m_LineIndices[readLine * 2];
            CKWORD i1 = m_LineIndices[readLine * 2 + 1];
            if (i0 < Count && i1 < Count) {
                if (writeLine != readLine) {
                    m_LineIndices[writeLine * 2] = i0;
                    m_LineIndices[writeLine * 2 + 1] = i1;
                }
                ++writeLine;
            }
        }
        if (writeLine != lineCount) {
            m_LineIndices.Resize(writeLine * 2);
        }
    }

    m_Flags &= ~VXMESH_BOUNDINGUPTODATE;
    m_Flags |= VXMESH_POS_CHANGED | VXMESH_UV_CHANGED | VXMESH_COLOR_CHANGED;
    m_Valid = FALSE;
    UnOptimize();
    return TRUE;
}

int RCKMesh::GetVertexCount() {
    return m_Vertices.Size();
}

// Vertex position methods
void RCKMesh::SetVertexPosition(int Index, VxVector *Vector) {
    if (Index >= 0 && Index < m_Vertices.Size()) {
        m_Vertices[Index].m_Position = *Vector;
        VertexMove();
    }
}

void RCKMesh::GetVertexPosition(int Index, VxVector *Vector) {
    if (Index >= 0 && Index < m_Vertices.Size()) {
        *Vector = m_Vertices[Index].m_Position;
    }
}

// Vertex normal methods
void RCKMesh::SetVertexNormal(int Index, VxVector *Vector) {
    if (Index >= 0 && Index < m_Vertices.Size()) {
        m_Vertices[Index].m_Normal = *Vector;
        NormalChanged();
    }
}

void RCKMesh::GetVertexNormal(int Index, VxVector *Vector) {
    if (Index >= 0 && Index < m_Vertices.Size()) {
        *Vector = m_Vertices[Index].m_Normal;
    }
}

// Vertex color methods
void RCKMesh::SetVertexColor(int Index, CKDWORD Color) {
    if (Index >= 0 && Index < m_VertexColors.Size()) {
        m_VertexColors[Index].Color = Color;
        ColorChanged();
    }
}

// Match IDA at 0x1001c0f2
CKDWORD RCKMesh::GetVertexColor(int Index) {
    if (Index >= 0 && Index < m_VertexColors.Size()) {
        return m_VertexColors[Index].Color;
    }
    return 0;
}

// Vertex texture coordinate methods
// Match IDA at 0x1001c3f3
void RCKMesh::SetVertexTextureCoordinates(int Index, float u, float v, int channel) {
    if (Index >= 0 && Index < m_Vertices.Size()) {
        if (channel >= 0) {
            if (channel < m_MaterialChannels.Size()) {
                if (m_MaterialChannels[channel].m_UVs) {
                    m_MaterialChannels[channel].m_UVs[Index].x = u;
                    m_MaterialChannels[channel].m_UVs[Index].y = v;
                }
            }
        } else {
            // channel < 0 means set the vertex's own UV
            m_Vertices[Index].m_UV.x = u;
            m_Vertices[Index].m_UV.y = v;
        }
        UVChanged();
    }
}

void RCKMesh::GetVertexTextureCoordinates(int Index, float *u, float *v, int channel) {
    // Match IDA at 0x1001c4c7
    if (Index < 0 || Index >= m_Vertices.Size())
        return;

    if (channel < 0) {
        // channel < 0 means use default UV from m_Vertices
        *u = m_Vertices[Index].m_UV.x;
        *v = m_Vertices[Index].m_UV.y;
    } else {
        // IDA shows unsigned comparison for channel bounds check
        if (channel >= m_MaterialChannels.Size())
            return;
        if (m_MaterialChannels[channel].m_UVs != nullptr) {
            *u = m_MaterialChannels[channel].m_UVs[Index].x;
            *v = m_MaterialChannels[channel].m_UVs[Index].y;
        }
    }
}

// Face count management
CKBOOL RCKMesh::SetFaceCount(int Count) {
    // Match IDA at 0x1001c646
    if (Count < 0) {
        Count = 0;
    }

    int oldCount = m_Faces.Size();

    m_Faces.Resize(Count);
    m_FaceVertexIndices.Resize(Count * 3);

    // Initialize new faces
    if (oldCount < Count) {
        // Clear new face vertex indices
        memset(&m_FaceVertexIndices[oldCount * 3], 0, sizeof(CKWORD) * 3 * (Count - oldCount));

        // Set channel mask to all channels
        m_FaceChannelMask = 0xFFFF;
    }

    // Initialize new faces with channel mask -1 (0xFFFF)
    // Note: IDA shows this loop runs even if oldCount >= Count (just won't execute)
    for (int i = oldCount; i < Count; i++) {
        m_Faces[i].m_Normal = VxVector(0.0f, 0.0f, 0.0f);
        m_Faces[i].m_MatIndex = 0;
        m_Faces[i].m_ChannelMask = 0xFFFF;
    }

    UnOptimize();
    return TRUE;
}

int RCKMesh::GetFaceCount() {
    return m_Faces.Size();
}

// Face vertex index methods
void RCKMesh::SetFaceVertexIndex(int FaceIndex, int Vertex1, int Vertex2, int Vertex3) {
    // Match IDA at 0x1001c70d
    if (FaceIndex >= 0 && FaceIndex < m_Faces.Size()) {
        if (Vertex1 < 0 || Vertex1 > 0xFFFF || Vertex2 < 0 || Vertex2 > 0xFFFF || Vertex3 < 0 || Vertex3 > 0xFFFF)
            return;
        int vertexCount = m_Vertices.Size();
        if (Vertex1 >= vertexCount || Vertex2 >= vertexCount || Vertex3 >= vertexCount)
            return;
        m_FaceVertexIndices[FaceIndex * 3] = Vertex1;
        m_FaceVertexIndices[FaceIndex * 3 + 1] = Vertex2;
        m_FaceVertexIndices[FaceIndex * 3 + 2] = Vertex3;
        UnOptimize();
    }
}

void RCKMesh::GetFaceVertexIndex(int FaceIndex, int &Vertex1, int &Vertex2, int &Vertex3) {
    // Match IDA at 0x1001c7f0
    if (FaceIndex >= 0 && FaceIndex < m_Faces.Size()) {
        Vertex1 = m_FaceVertexIndices[FaceIndex * 3];
        Vertex2 = m_FaceVertexIndices[FaceIndex * 3 + 1];
        Vertex3 = m_FaceVertexIndices[FaceIndex * 3 + 2];
    }
}

// Face material methods
// Match IDA at 0x1001c892
void RCKMesh::SetFaceMaterial(int FaceIndex, CKMaterial *Mat) {
    if (FaceIndex >= 0 && FaceIndex < m_Faces.Size()) {
        const int matGroupIndex = GetMaterialGroupIndex(Mat, TRUE);
        if (matGroupIndex != m_Faces[FaceIndex].m_MatIndex)
            UnOptimize();
        m_Faces[FaceIndex].m_MatIndex = matGroupIndex;
    }
}

// Match IDA at 0x1001c909
CKMaterial *RCKMesh::GetFaceMaterial(int Index) {
    if (Index < 0 || Index >= m_Faces.Size())
        return nullptr;
    int matIndex = m_Faces[Index].m_MatIndex;
    if (matIndex < 0 || matIndex >= m_MaterialGroups.Size())
        return nullptr;
    return m_MaterialGroups[matIndex]->m_Material;
}

// Face indices access
CKWORD *RCKMesh::GetFacesIndices() {
    return m_FaceVertexIndices.Begin();
}

// Geometry calculations
float RCKMesh::GetRadius() {
    // Match IDA at 0x1001f13d
    if (!(m_Flags & VXMESH_BOUNDINGUPTODATE)) {
        UpdateBoundingVolumes(FALSE);
    }
    return m_Radius;
}

const VxBbox &RCKMesh::GetLocalBox() {
    // Match IDA at 0x1001f163
    if (!(m_Flags & VXMESH_BOUNDINGUPTODATE)) {
        UpdateBoundingVolumes(FALSE);
    }
    return m_LocalBox;
}

void RCKMesh::GetBaryCenter(VxVector *Vector) {
    // Match IDA at 0x1001f189
    if (!(m_Flags & VXMESH_BOUNDINGUPTODATE)) {
        UpdateBoundingVolumes(FALSE);
    }
    *Vector = m_BaryCenter;
}

// Line operations
// Match IDA at 0x1001e2cd
CKBOOL RCKMesh::SetLineCount(int Count) {
    if (Count < 0) {
        Count = 0;
    }
    int oldIndexCount = m_LineIndices.Size();
    m_LineIndices.Resize(2 * Count);
    for (int i = oldIndexCount; i < m_LineIndices.Size(); ++i) {
        m_LineIndices[i] = 0;
    }
    return TRUE;
}

// Match IDA at 0x1001e2f3
int RCKMesh::GetLineCount() {
    return m_LineIndices.Size() >> 1;
}

// Match IDA at 0x1001e30e
void RCKMesh::SetLine(int LineIndex, int VIndex1, int VIndex2) {
    if (LineIndex < 0 || LineIndex >= GetLineCount())
        return;
    if (VIndex1 < 0 || VIndex1 > 0xFFFF || VIndex2 < 0 || VIndex2 > 0xFFFF)
        return;
    m_LineIndices[2 * LineIndex] = VIndex1;
    m_LineIndices[2 * LineIndex + 1] = VIndex2;
}

// Match IDA at 0x1001e353
void RCKMesh::GetLine(int LineIndex, int *VIndex1, int *VIndex2) {
    if (LineIndex < 0 || LineIndex >= GetLineCount() || !VIndex1 || !VIndex2)
        return;
    *VIndex1 = m_LineIndices[2 * LineIndex];
    *VIndex2 = m_LineIndices[2 * LineIndex + 1];
}

CKWORD *RCKMesh::GetLineIndices() {
    return m_LineIndices.Begin();
}

// Vertex weight system
void RCKMesh::SetVertexWeightsCount(int count) {
    if (count <= 0) {
        if (m_VertexWeights) {
            delete m_VertexWeights;
            m_VertexWeights = nullptr;
        }
        return;
    }

    if (!m_VertexWeights) {
        m_VertexWeights = new XArray<float>();
        m_VertexWeights->Resize(count);
        for (int i = 0; i < count; i++) {
            (*m_VertexWeights)[i] = 1.0f;
        }
    } else {
        // Resize existing weights
        int oldCount = (int) m_VertexWeights->Size();
        m_VertexWeights->Resize(count);

        // Initialize new weights to 1.0f
        for (int i = oldCount; i < count; i++) {
            (*m_VertexWeights)[i] = 1.0f;
        }
    }
}

int RCKMesh::GetVertexWeightsCount() {
    return m_VertexWeights ? (int) m_VertexWeights->Size() : 0;
}

void RCKMesh::SetVertexWeight(int index, float w) {
    // Match IDA at 0x1001f5dd
    if (m_VertexWeights && index >= 0 && index < m_VertexWeights->Size()) {
        (*m_VertexWeights)[index] = w;
    }
}

float RCKMesh::GetVertexWeight(int index) {
    // Match IDA at 0x1001f60d
    if (m_VertexWeights && index >= 0 && index < m_VertexWeights->Size()) {
        return (*m_VertexWeights)[index];
    }
    return 0.0f;
}

// Mesh operations
void RCKMesh::Clean(CKBOOL KeepVertices) {
    // Match IDA at 0x1001f09a
    m_Faces.Clear();
    m_FaceVertexIndices.Clear();
    m_LineIndices.Clear();

    DeleteRenderGroup();

    // Clear material channels (sub_1001BE0B in IDA)
    for (int i = 0; i < m_MaterialChannels.Size(); i++) {
        m_MaterialChannels[i].Clear();
    }
    m_MaterialChannels.Clear();
    CreateNewMaterialGroup(nullptr);

    if (!KeepVertices) {
        m_Vertices.Clear();
        m_VertexColors.Clear();

        if (m_VertexWeights) {
            delete m_VertexWeights;
            m_VertexWeights = nullptr;
        }
        VertexMove();
    }
}

void RCKMesh::InverseWinding() {
    // Match IDA at 0x1001eaf1
    int faceCount = m_Faces.Size();
    int secondVertexOffset = 1; // Start at index 1 (second vertex of first face)
    for (int i = 0; i < faceCount; ++i) {
        // Swap vertices at indices secondVertexOffset and secondVertexOffset+1 (i.e., indices 1&2, 4&5, 7&8, ...)
        CKWORD temp = m_FaceVertexIndices[secondVertexOffset];
        m_FaceVertexIndices[secondVertexOffset] = m_FaceVertexIndices[secondVertexOffset + 1];
        m_FaceVertexIndices[secondVertexOffset + 1] = temp;
        secondVertexOffset += 3;
    }
    UnOptimize();
    ModifierVertexMove(TRUE, TRUE);
}

// Keys are indexed by mesh vertex identity, including optional normal-only
// keys. Preserve key addresses/times while changing their owned vertex payload.
static void MeshRemapMorphVertices(CKContext *context, CKMesh *mesh,
                                   const XArray<int> &sources, int oldCount) {
    CK_ID *ids = context->GetObjectsListByClassID(CKCID_OBJECTANIMATION);
    const int count = context->GetObjectsCountByClassID(CKCID_OBJECTANIMATION);
    for (int i = 0; i < count; ++i) {
        CKObjectAnimation *animation = static_cast<CKObjectAnimation *>(context->GetObject(ids[i]));
        if (!animation || !animation->Get3dEntity() || animation->Get3dEntity()->GetCurrentMesh() != mesh)
            continue;
        RCKMorphController *controller = static_cast<RCKMorphController *>(animation->GetMorphController());
        if (!controller || controller->GetMorphVertexCount() != oldCount)
            continue;
        XArray<VxVector *> positions;
        XArray<VxCompressedVector *> normals;
        const int keys = controller->GetKeyCount();
        positions.Resize(keys); normals.Resize(keys);
        for (int keyIndex = 0; keyIndex < keys; ++keyIndex) {
            CKMorphKey *key = static_cast<CKMorphKey *>(controller->GetKey(keyIndex));
            positions[keyIndex] = key->PosArray ? new VxVector[sources.Size()] : nullptr;
            normals[keyIndex] = key->NormArray ? new VxCompressedVector[sources.Size()] : nullptr;
            for (int vertex = 0; vertex < sources.Size(); ++vertex) {
                if (positions[keyIndex]) positions[keyIndex][vertex] = key->PosArray[sources[vertex]];
                if (normals[keyIndex]) normals[keyIndex][vertex] = key->NormArray[sources[vertex]];
            }
        }
        controller->SetMorphVertexCount(sources.Size());
        const CKBOOL resized = controller->GetMorphVertexCount() == sources.Size();
        for (int keyIndex = 0; keyIndex < keys; ++keyIndex) {
            if (resized) {
                CKMorphKey *key = static_cast<CKMorphKey *>(controller->GetKey(keyIndex));
                delete[] key->PosArray; delete[] key->NormArray;
                key->PosArray = positions[keyIndex]; key->NormArray = normals[keyIndex];
            } else {
                delete[] positions[keyIndex]; delete[] normals[keyIndex];
            }
        }
    }
}

void RCKMesh::Consolidate() {
    const int vertexCount = m_Vertices.Size();
    const int faceCount = m_Faces.Size();
    int retainedFaces = 0;
    for (int i = 0; i < faceCount; ++i) {
        const VxVector &normal = m_Faces[i].m_Normal;
        if (normal.x == 0.0f && normal.y == 0.0f && normal.z == 0.0f)
            continue;
        if (retainedFaces != i) {
            m_Faces[retainedFaces] = m_Faces[i];
            for (int corner = 0; corner < 3; ++corner)
                m_FaceVertexIndices[retainedFaces * 3 + corner] = m_FaceVertexIndices[i * 3 + corner];
        }
        ++retainedFaces;
    }
    m_Faces.Resize(retainedFaces);
    m_FaceVertexIndices.Resize(retainedFaces * 3);

    XArray<int> vertexMap;
    vertexMap.Resize(vertexCount);
    for (int i = 0; i < vertexCount; ++i)
        vertexMap[i] = -1;
    for (int i = 0; i < m_FaceVertexIndices.Size(); ++i)
        vertexMap[m_FaceVertexIndices[i]] = 0;
    for (int i = 0; i < m_LineIndices.Size(); ++i)
        vertexMap[m_LineIndices[i]] = 0;

    XArray<float> remappedWeights;
    if (m_VertexWeights)
        remappedWeights.Resize(vertexCount);
    XArray<int> retainedSources;
    int retainedVertices = 0;
    for (int i = 0; i < vertexCount; ++i) {
        if (vertexMap[i] < 0)
            continue;
        retainedSources.PushBack(i);
        vertexMap[i] = retainedVertices;
        if (retainedVertices != i) {
            m_Vertices[retainedVertices] = m_Vertices[i];
            m_VertexColors[retainedVertices] = m_VertexColors[i];
            for (int channel = 0; channel < m_MaterialChannels.Size(); ++channel) {
                Vx2DVector *uvs = m_MaterialChannels[channel].m_UVs;
                if (uvs)
                    uvs[retainedVertices] = uvs[i];
            }
        }
        if (m_VertexWeights)
            remappedWeights[retainedVertices] = GetVertexWeight(i);
        ++retainedVertices;
    }

    if (retainedVertices != vertexCount) {
        m_Vertices.Resize(retainedVertices);
        m_VertexColors.Resize(retainedVertices);
        if (m_VertexWeights) {
            remappedWeights.Resize(retainedVertices);
            *m_VertexWeights = remappedWeights;
        }
        for (int channel = 0; channel < m_MaterialChannels.Size(); ++channel) {
            Vx2DVector *oldUVs = m_MaterialChannels[channel].m_UVs;
            if (oldUVs) {
                Vx2DVector *newUVs = retainedVertices ? new Vx2DVector[retainedVertices] : nullptr;
                for (int i = 0; i < retainedVertices; ++i)
                    newUVs[i] = oldUVs[i];
                delete[] oldUVs;
                m_MaterialChannels[channel].m_UVs = newUVs;
            }
        }
        for (int i = 0; i < m_FaceVertexIndices.Size(); ++i)
            m_FaceVertexIndices[i] = static_cast<CKWORD>(vertexMap[m_FaceVertexIndices[i]]);
        for (int i = 0; i < m_LineIndices.Size(); ++i)
            m_LineIndices[i] = static_cast<CKWORD>(vertexMap[m_LineIndices[i]]);

        const XObjectPointerArray &entities = m_Context->GetObjectListByType(CKCID_3DENTITY, TRUE);
        for (CKObject **it = entities.Begin(); it != entities.End(); ++it) {
            CK3dEntity *entity = static_cast<CK3dEntity *>(*it);
            if (entity && entity->GetCurrentMesh() == this) {
                CKSkin *skin = entity->GetSkin();
                if (skin)
                    skin->RemapVertices(vertexMap);
            }
        }
        MeshRemapMorphVertices(m_Context, this, retainedSources, vertexCount);
        VertexMove();
        UVChanged();
        NormalChanged();
        ColorChanged();
    }
    if (retainedFaces != faceCount || retainedVertices != vertexCount) {
        m_FaceChannelMask = 0xFFFF;
        UnOptimize();
        DestroyPM();
    }
}

void RCKMesh::UnOptimize() {
    // Native 0x1002a980 invalidates ordinary groups and transparency.
    m_Flags &= ~(VXMESH_OPTIMIZED | VXMESH_TRANSPARENCYUPTODATE);
    // PM groups also depend on face material assignments. Rebuild the current
    // LOD instead of replacing its topology with ordinary authored groups.
    if (m_ProgressiveMesh)
        CKObject::ModifyObjectFlags(0, CK_OBJECT_UPTODATE);
}

// Callback system methods
CKBOOL RCKMesh::AddPreRenderCallBack(CK_MESHRENDERCALLBACK Function, void *Argument, CKBOOL Temporary) {
    if (!m_RenderCallbacks) {
        m_RenderCallbacks = new CKCallbacksContainer();
    }
    return m_RenderCallbacks->AddPreCallback((void *) Function, Argument, Temporary, m_Context->GetRenderManager());
}

CKBOOL RCKMesh::RemovePreRenderCallBack(CK_MESHRENDERCALLBACK Function, void *Argument) {
    if (!m_RenderCallbacks) {
        return FALSE;
    }
    return m_RenderCallbacks->RemovePreCallback((void *) Function, Argument);
}

CKBOOL RCKMesh::AddPostRenderCallBack(CK_MESHRENDERCALLBACK Function, void *Argument, CKBOOL Temporary) {
    if (!m_RenderCallbacks) {
        m_RenderCallbacks = new CKCallbacksContainer();
    }
    return m_RenderCallbacks->AddPostCallback((void *) Function, Argument, Temporary, m_Context->GetRenderManager());
}

CKBOOL RCKMesh::RemovePostRenderCallBack(CK_MESHRENDERCALLBACK Function, void *Argument) {
    if (!m_RenderCallbacks) {
        return FALSE;
    }
    return m_RenderCallbacks->RemovePostCallback((void *) Function, Argument);
}

void RCKMesh::SetRenderCallBack(CK_MESHRENDERCALLBACK Function, void *Argument) {
    // Match IDA at 0x1001de07
    if (!m_RenderCallbacks) {
        m_RenderCallbacks = new CKCallbacksContainer();
    }

    // Allocate m_Callback if not present
    if (!m_RenderCallbacks->m_Callback) {
        m_RenderCallbacks->m_Callback = new VxCallBack();
    }

    // Set the main callback
    m_RenderCallbacks->m_Callback->callback = (void *) Function;
    m_RenderCallbacks->m_Callback->argument = Argument;
    m_RenderCallbacks->m_Callback->temp = FALSE;
}

void RCKMesh::SetDefaultRenderCallBack() {
    // Match IDA at 0x1001df02
    if (m_RenderCallbacks) {
        delete m_RenderCallbacks->m_Callback;
        m_RenderCallbacks->m_Callback = nullptr;
    }
}

void RCKMesh::RemoveAllCallbacks() {
    // Match IDA at 0x1001df48
    RCKRenderManager *rm = m_Context ? (RCKRenderManager *) m_Context->GetRenderManager() : nullptr;

    if (m_RenderCallbacks && rm) {
        rm->RemoveTemporaryCallback(m_RenderCallbacks);
    }

    if (m_RenderCallbacks) {
        delete m_RenderCallbacks;
    }

    if (m_SubMeshCallbacks && rm) {
        rm->RemoveTemporaryCallback(m_SubMeshCallbacks);
    }

    if (m_SubMeshCallbacks) {
        delete m_SubMeshCallbacks;
    }

    m_SubMeshCallbacks = nullptr;
    m_RenderCallbacks = nullptr;
}

// Sub-mesh callback methods
CKBOOL RCKMesh::AddSubMeshPreRenderCallBack(CK_SUBMESHRENDERCALLBACK Function, void *Argument, CKBOOL Temporary) {
    if (!m_SubMeshCallbacks) {
        m_SubMeshCallbacks = new CKCallbacksContainer();
    }
    return m_SubMeshCallbacks->AddPreCallback((void *) Function, Argument, Temporary, m_Context->GetRenderManager());
}

CKBOOL RCKMesh::RemoveSubMeshPreRenderCallBack(CK_SUBMESHRENDERCALLBACK Function, void *Argument) {
    if (!m_SubMeshCallbacks) {
        return FALSE;
    }
    return m_SubMeshCallbacks->RemovePreCallback((void *) Function, Argument);
}

CKBOOL RCKMesh::AddSubMeshPostRenderCallBack(CK_SUBMESHRENDERCALLBACK Function, void *Argument, CKBOOL Temporary) {
    if (!m_SubMeshCallbacks) {
        m_SubMeshCallbacks = new CKCallbacksContainer();
    }
    return m_SubMeshCallbacks->AddPostCallback((void *) Function, Argument, Temporary, m_Context->GetRenderManager());
}

CKBOOL RCKMesh::RemoveSubMeshPostRenderCallBack(CK_SUBMESHRENDERCALLBACK Function, void *Argument) {
    if (!m_SubMeshCallbacks) {
        return FALSE;
    }
    return m_SubMeshCallbacks->RemovePostCallback((void *) Function, Argument);
}

// Material management
// Match IDA at 0x1001e01b
int RCKMesh::GetMaterialCount() {
    if (!(m_Flags & VXMESH_OPTIMIZED))
        CreateRenderGroups();
    return m_MaterialGroups.Size() - 1;
}

// Match IDA at 0x1001e04c
CKMaterial *RCKMesh::GetMaterial(int index) {
    if (!(m_Flags & VXMESH_OPTIMIZED))
        CreateRenderGroups();
    if ((index + 1) < m_MaterialGroups.Size())
        return m_MaterialGroups[index + 1]->m_Material;
    else
        return nullptr;
}

// Progressive mesh methods (skipped as requested)
void RCKMesh::SetVerticesRendered(int count) {
    // Match IDA at 0x100246d9
    if (!m_ProgressiveMesh)
        return;

    // Clamp count between 0 and vertex count
    int maxCount = m_Vertices.Size();
    int minCount = 0;
    if (count < minCount) count = minCount;
    if (count > maxCount) count = maxCount;

    if (m_ProgressiveMesh->m_VertexCount != count) {
        m_ProgressiveMesh->m_VertexCount = count;
        CKObject::ModifyObjectFlags(0, CK_OBJECT_UPTODATE);
    }
}

int RCKMesh::GetVerticesRendered() {
    // Match IDA at 0x10024751
    if (m_ProgressiveMesh)
        return m_ProgressiveMesh->m_VertexCount;
    return 0;
}

void RCKMesh::EnablePMGeoMorph(CKBOOL enable) {
    // Match IDA at 0x100256aa
    if (!m_ProgressiveMesh)
        return;

    if (m_ProgressiveMesh->m_MorphEnabled != enable) {
        m_ProgressiveMesh->m_MorphEnabled = enable;
        CKObject::ModifyObjectFlags(0, CK_OBJECT_UPTODATE);
    }
}

CKBOOL RCKMesh::IsPMGeoMorphEnabled() {
    return (m_ProgressiveMesh && m_ProgressiveMesh->m_MorphEnabled) ? TRUE : FALSE;
}

void RCKMesh::SetPMGeoMorphStep(int gs) {
    // Match IDA at 0x10025731
    if (!m_ProgressiveMesh)
        return;

    if (m_ProgressiveMesh->m_MorphStep != gs) {
        m_ProgressiveMesh->m_MorphStep = gs;
        CKObject::ModifyObjectFlags(0, CK_OBJECT_UPTODATE);
    }
}

int RCKMesh::GetPMGeoMorphStep() {
    return m_ProgressiveMesh ? m_ProgressiveMesh->m_MorphStep : 0;
}

/**
 * @brief Optimized vertex loading using buffer-based approach.
 *
 * Based on IDA decompilation at 0x10027E1E (RCKMesh::ILoadVertices).
 * Uses LockReadBuffer and VxCopyStructure for efficient bulk memory operations.
 *
 * @param chunk The state chunk to read from
 * @param loadFlags Output parameter for save flags
 * @return 0 on success, -1 on error
 */
int RCKMesh::ILoadVertices(CKStateChunk *chunk, CKDWORD *loadFlags) {
    if (chunk->GetDataVersion() < 9)
        return -1;

    if (!chunk->SeekIdentifier(CK_STATESAVE_MESHVERTICES))
        return 0;

    int vertexCount = chunk->ReadInt();
    SetVertexCount(vertexCount);

    if (vertexCount == 0)
        return 0;

    // Read save flags
    *loadFlags = chunk->ReadDword();

    // Lock read buffer for direct access
    CKDWORD *buffer = (CKDWORD *) chunk->LockReadBuffer();
    CKDWORD *ptr = buffer + 1;

    // Get buffer size and convert endianness
    CKDWORD bufferSize = CKConvertEndian32(*buffer);
    CKConvertEndianArray32(buffer, bufferSize);

    // Read positions (if not skipped via flag 0x10)
    if (!(*loadFlags & 0x10)) {
        VxCopyStructure(vertexCount, m_Vertices.Begin(), 0x20, 0x0C, ptr, 0x0C);
        ptr += 3 * vertexCount;
    }

    // Read diffuse colors
    if (*loadFlags & 0x01) {
        // Only first value - fill all with same color
        m_VertexColors[0].Color = *ptr++;
        VxFillStructure(vertexCount - 1, &m_VertexColors[1].Color, 8, 4, &m_VertexColors[0].Color);
    } else {
        // All colors differ
        VxCopyStructure(vertexCount, &m_VertexColors[0].Color, 8, 4, ptr, 4);
        ptr += vertexCount;
    }

    // Read specular colors
    if (*loadFlags & 0x02) {
        // Only first value - fill all with same color
        m_VertexColors[0].Specular = *ptr++;
        VxFillStructure(vertexCount - 1, &m_VertexColors[1].Specular, 8, 4, &m_VertexColors[0].Specular);
    } else {
        // All specular colors differ
        VxCopyStructure(vertexCount, &m_VertexColors[0].Specular, 8, 4, ptr, 4);
        ptr += vertexCount;
    }

    // Read normals (if not skipped via flag 0x04)
    if (!(*loadFlags & 0x04)) {
        // Copy normals to m_Vertices[i].m_Normal (offset 12 from start of VxVertex)
        char *normalDst = (char *) m_Vertices.Begin() + 12;
        VxCopyStructure(vertexCount, normalDst, 0x20, 0x0C, ptr, 0x0C);
        ptr += 3 * vertexCount;
    }

    // Read UV coordinates
    float *fptr = (float *) ptr;
    if (*loadFlags & 0x08) {
        // Only first value - fill all with same UV
        m_Vertices[0].m_UV.x = *fptr++;
        m_Vertices[0].m_UV.y = *fptr++;
        VxFillStructure(vertexCount - 1, &m_Vertices[1].m_UV, 0x20, 8, &m_Vertices[0].m_UV);
    } else {
        // All UVs differ - copy all
        VxCopyStructure(vertexCount, &m_Vertices[0].m_UV, 0x20, 8, fptr, 8);
    }

    // Restore endianness for buffer and return
    CKConvertEndianArray32(buffer, bufferSize);

    // Bulk loading can replace same-sized arrays without SetVertexCount
    // invalidating their cached bounds or uploaded vertex streams.
    if (!(*loadFlags & 0x10)) {
        m_Flags &= ~VXMESH_BOUNDINGUPTODATE;
        m_Flags |= VXMESH_POS_CHANGED;
    }
    if (!(*loadFlags & 0x04))
        m_Flags |= VXMESH_NORMAL_CHANGED;
    m_Flags |= VXMESH_COLOR_CHANGED | VXMESH_UV_CHANGED;
    m_Valid = FALSE;

    return 0;
}

// CKObject overrides
void RCKMesh::PreSave(CKFile *file, CKDWORD flags) {
    CKBeObject::PreSave(file, flags);

    const int groupCount = (int) m_MaterialGroups.Size();
    for (int i = 0; i < groupCount; ++i) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        file->SaveObject(group ? (CKObject *) group->m_Material : nullptr, flags);
    }

    const int channelCount = GetChannelCount();
    for (int j = 0; j < channelCount; ++j) {
        CKMaterial *mat = GetChannelMaterial(j);
        file->SaveObject((CKObject *) mat, flags);
    }
}

CKStateChunk *RCKMesh::Save(CKFile *file, CKDWORD flags) {
    // Call base class save
    CKStateChunk *baseChunk = CKBeObject::Save(file, flags);

    // Early return check - based on IDA at 0x100273bb
    if (!file && !(flags & CK_STATESAVE_MESHONLY))
        return baseChunk;

    // Create mesh-specific chunk
    CKStateChunk *chunk = CreateCKStateChunk(CKCID_MESH, file);
    chunk->StartWrite();
    chunk->AddChunkAndDelete(baseChunk);

    // Write mesh flags - always written
    chunk->WriteIdentifier(CK_STATESAVE_MESHFLAGS);
    chunk->WriteDword(m_Flags);

    // Only write mesh geometry if not a patch mesh
    if (GetClassID() != CKCID_PATCHMESH) {
        // Write material groups
        int groupCount = (int) m_MaterialGroups.Size();
        if (groupCount > 0) {
            chunk->WriteIdentifier(CK_STATESAVE_MESHMATERIALS);
            chunk->WriteInt(groupCount);
            for (int i = 0; i < groupCount; i++) {
                CKMaterialGroup *group = m_MaterialGroups[i];
                chunk->WriteObject(group ? group->m_Material : nullptr);
                chunk->WriteInt(0); // Reserved
            }
        }

        // Write face data
        int faceCount = GetFaceCount();
        if (faceCount > 0) {
            chunk->WriteIdentifier(CK_STATESAVE_MESHFACES);
            chunk->WriteInt(faceCount);
            for (int j = 0; j < faceCount; j++) {
                // Pack vertex indices: first two as DWORD
                CKWORD idx0 = m_FaceVertexIndices[3 * j];
                CKWORD idx1 = m_FaceVertexIndices[3 * j + 1];
                CKDWORD indices01 = idx0 | (idx1 << 16);
                chunk->WriteDwordAsWords(indices01);

                // Third index and material index
                CKWORD idx2 = m_FaceVertexIndices[3 * j + 2];
                CKWORD matIdx = (CKWORD) m_Faces[j].m_MatIndex;
                CKDWORD idx2AndMat = idx2 | (matIdx << 16);
                chunk->WriteDwordAsWords(idx2AndMat);
            }
        }

        // Write line data using bulk write
        int lineCount = GetLineCount();
        if (lineCount > 0) {
            chunk->WriteIdentifier(CK_STATESAVE_MESHLINES);
            chunk->WriteInt(lineCount);
            // Bulk write line indices - based on IDA at 0x100275b5
            chunk->WriteBuffer_LEndian16(lineCount * 2 * sizeof(CKWORD), m_LineIndices.Begin());
        }

        // Write vertex data using optimized buffer write
        int vertexCount = GetVertexCount();
        if (vertexCount > 0) {
            chunk->WriteIdentifier(CK_STATESAVE_MESHVERTICES);
            CKDWORD saveFlags = GetSaveFlags();
            chunk->WriteInt(vertexCount);
            chunk->WriteDword(saveFlags);

            // Lock write buffer for optimized vertex data - 11 dwords max per vertex
            // Based on IDA at 0x10027632
            CKDWORD *buffer = (CKDWORD *) chunk->LockWriteBuffer(11 * vertexCount);
            float *ptr = (float *) (buffer + 1);

            // Write positions (skip if flag 0x10 set)
            if (!(saveFlags & 0x10)) {
                VxVertex *vtx = m_Vertices.Begin();
                for (int k = 0; k < vertexCount; k++) {
                    *ptr++ = vtx->m_Position.x;
                    *ptr++ = vtx->m_Position.y;
                    *ptr++ = vtx->m_Position.z;
                    vtx++;
                }
            }

            // Write diffuse colors - first value always, rest if flag 0x1 not set
            CKDWORD *dptr = (CKDWORD *) ptr;
            *dptr++ = m_VertexColors[0].Color;
            if (!(saveFlags & 0x01)) {
                for (int k = 1; k < vertexCount; k++)
                    *dptr++ = m_VertexColors[k].Color;
            }

            // Write specular colors - first value always, rest if flag 0x2 not set
            *dptr++ = m_VertexColors[0].Specular;
            if (!(saveFlags & 0x02)) {
                for (int k = 1; k < vertexCount; k++)
                    *dptr++ = m_VertexColors[k].Specular;
            }

            // Write normals (skip if flag 0x4 set)
            if (!(saveFlags & 0x04)) {
                ptr = (float *) dptr;
                VxVertex *vtx = m_Vertices.Begin();
                for (int k = 0; k < vertexCount; k++) {
                    *ptr++ = vtx->m_Normal.x;
                    *ptr++ = vtx->m_Normal.y;
                    *ptr++ = vtx->m_Normal.z;
                    vtx++;
                }
                dptr = (CKDWORD *) ptr;
            }

            // Write UV coordinates - first value always, rest if flag 0x8 not set
            ptr = (float *) dptr;
            *ptr++ = m_Vertices[0].m_UV.x;
            *ptr++ = m_Vertices[0].m_UV.y;
            if (!(saveFlags & 0x08)) {
                for (int k = 1; k < vertexCount; k++) {
                    *ptr++ = m_Vertices[k].m_UV.x;
                    *ptr++ = m_Vertices[k].m_UV.y;
                }
            }

            // Calculate written size and finalize buffer
            int written = (int) (((char *) ptr - (char *) buffer) >> 2);
            *buffer = (CKDWORD) written;
            CKConvertEndianArray32(buffer, written);
            chunk->Skip(written);
        }

        // Write material channels
        int channelCount = GetChannelCount();
        if (channelCount > 0) {
            chunk->WriteIdentifier(CK_STATESAVE_MESHCHANNELS);
            chunk->WriteInt(channelCount);
            for (int ch = 0; ch < channelCount; ch++) {
                VxMaterialChannel &channel = m_MaterialChannels[ch];
                chunk->WriteObject(channel.m_Material);
                chunk->WriteDword(channel.m_Flags);
                chunk->WriteDword((CKDWORD) channel.m_SourceBlend);
                chunk->WriteDword((CKDWORD) channel.m_DestBlend);

                int uvCount = channel.m_UVs ? GetVertexCount() : 0;
                chunk->WriteInt(uvCount);
                for (int uv = 0; uv < uvCount; uv++) {
                    chunk->WriteFloat(channel.m_UVs[uv].x);
                    chunk->WriteFloat(channel.m_UVs[uv].y);
                }
            }
        }
    }

    // Write vertex weights
    if (m_VertexWeights && m_VertexWeights->Size() > 0) {
        chunk->WriteIdentifier(CK_STATESAVE_MESHWEIGHTS);

        // Check if all weights are equal (optimization)
        float *begin = (float *) m_VertexWeights->Begin();
        float *end = (float *) m_VertexWeights->End();
        float *p = begin;
        for (; p < end && *p == *begin; ++p);

        int weightCount = (int) m_VertexWeights->Size();
        chunk->WriteInt(weightCount);

        if (p != end) {
            // Weights differ - write buffer
            chunk->WriteBuffer_LEndian(weightCount * sizeof(float), begin);
        }
        chunk->WriteFloat(*begin); // Always write first weight
    }

    // Write face channel masks if not all 0xFFFF
    CKWORD maskAnd = 0xFFFF;
    for (int i = 0; i < GetFaceCount(); i++)
        maskAnd &= m_Faces[i].m_ChannelMask;

    if (maskAnd != 0xFFFF && m_MaterialChannels.Size() > 0) {
        chunk->WriteIdentifier(CK_STATESAVE_MESHFACECHANMASK);
        int faceCount = GetFaceCount();
        chunk->WriteInt(faceCount);

        // Pack two channel masks per DWORD
        for (int i = 0; i < faceCount / 2; i++) {
            CKDWORD packed = m_Faces[2 * i].m_ChannelMask |
                ((CKDWORD) m_Faces[2 * i + 1].m_ChannelMask << 16);
            chunk->WriteDwordAsWords(packed);
        }
        // Handle odd face count
        if (faceCount & 1)
            chunk->WriteWord(m_Faces[faceCount - 1].m_ChannelMask);
    }

    // Write progressive mesh data
    if (m_ProgressiveMesh && m_ProgressiveMesh->m_Data.Size() > 0) {
        chunk->WriteIdentifier(CK_STATESAVE_PROGRESSIVEMESH);
        chunk->WriteInt(m_ProgressiveMesh->m_VertexCount);
        chunk->WriteInt(m_ProgressiveMesh->m_MorphEnabled);
        chunk->WriteInt(m_ProgressiveMesh->m_MorphStep);
        int dataSize = (int) m_ProgressiveMesh->m_Data.Size();
        chunk->WriteBufferNoSize_LEndian(dataSize * sizeof(CKDWORD), m_ProgressiveMesh->m_Data.Begin());
    }

    // Close the chunk
    if (GetClassID() == CKCID_MESH)
        chunk->CloseChunk();
    else
        chunk->UpdateDataSize();

    return chunk;
}

// CK2_3D.dll 0x1007C340: versions before 9 use different vertex and face layouts.
static void LoadLegacyMesh(RCKMesh &mesh, CKStateChunk *chunk) {
    const int version = chunk->GetDataVersion();
    CKDWORD saveFlags = 0;
    if (chunk->SeekIdentifier(CK_STATESAVE_MESHVERTICES)) {
        const int vertexCount = chunk->ReadInt();
        mesh.SetVertexCount(vertexCount);
        if (version >= 5 && vertexCount > 0) {
            saveFlags = chunk->ReadDword();
            if (!(saveFlags & 0x10)) {
                for (int i = 0; i < vertexCount; ++i) {
                    VxVector position;
                    chunk->ReadVector(&position);
                    mesh.SetVertexPosition(i, &position);
                }
            }
            if (mesh.GetLitMode() == VX_LITMESH) {
                if (!(saveFlags & 0x04)) {
                    for (int i = 0; i < vertexCount; ++i) {
                        VxVector normal;
                        chunk->ReadVector(&normal);
                        mesh.SetVertexNormal(i, &normal);
                    }
                }
            } else {
                CKDWORD color = 0;
                for (int i = 0; i < vertexCount; ++i) {
                    if (i == 0 || !(saveFlags & 0x01))
                        color = chunk->ReadDword();
                    mesh.SetVertexColor(i, color);
                }
                for (int i = 0; i < vertexCount; ++i) {
                    if (i == 0 || !(saveFlags & 0x02))
                        color = chunk->ReadDword();
                    mesh.SetVertexSpecularColor(i, color);
                }
            }
            float u = 0.0f, v = 0.0f;
            for (int i = 0; i < vertexCount; ++i) {
                if (i == 0 || !(saveFlags & 0x08)) {
                    u = chunk->ReadFloat();
                    v = chunk->ReadFloat();
                }
                mesh.SetVertexTextureCoordinates(i, u, v, -1);
            }
        } else {
            for (int i = 0; i < vertexCount; ++i) {
                VxVector position, normal;
                if (version < 1) {
                    // Skip oversized blocks instead of overflowing the vectors.
                    int size = chunk->ReadInt();
                    chunk->ReadAndFillBuffer_LEndian(size, size >= 0 && size <= (int) sizeof(position) ? &position : nullptr);
                    size = chunk->ReadInt();
                    chunk->ReadAndFillBuffer_LEndian(size, size >= 0 && size <= (int) sizeof(normal) ? &normal : nullptr);
                    mesh.SetVertexNormal(i, &normal);
                } else {
                    chunk->ReadVector(&position);
                    if (mesh.GetLitMode() == VX_LITMESH) {
                        chunk->ReadVector(&normal);
                        mesh.SetVertexNormal(i, &normal);
                    }
                }
                mesh.SetVertexPosition(i, &position);
                if (version < 1 || mesh.GetLitMode() == VX_PRELITMESH) {
                    mesh.SetVertexColor(i, chunk->ReadDword());
                    mesh.SetVertexSpecularColor(i, chunk->ReadDword());
                }
                const float u = chunk->ReadFloat();
                const float v = chunk->ReadFloat();
                mesh.SetVertexTextureCoordinates(i, u, v, -1);
            }
        }
    }

    if (chunk->SeekIdentifier(CK_STATESAVE_MESHFACES)) {
        const int faceCount = chunk->ReadInt();
        if (faceCount > 0) {
            mesh.SetFaceCount(faceCount);
            if (version >= 1) {
                const int groupCount = chunk->ReadInt();
                int faceIndex = 0;
                XArray<int> groupFaces;
                for (int group = 0; group < groupCount; ++group) {
                    CKMaterial *material = static_cast<CKMaterial *>(chunk->ReadObject(mesh.GetCKContext()));
                    const int groupFaceCount = chunk->ReadInt();
                    groupFaces.Resize(groupFaceCount);
                    for (int i = 0; i < groupFaceCount; ++i) {
                        const CKDWORD indices01 = chunk->ReadDwordAsWords();
                        const CKDWORD index2 = chunk->ReadDwordAsWords();
                        mesh.SetFaceVertexIndex(faceIndex, indices01 & 0xFFFF, indices01 >> 16, index2 & 0xFFFF);
                        groupFaces[i] = faceIndex++;
                    }
                    mesh.SetFaceMaterialEx(groupFaces.Begin(), groupFaceCount, material);
                }
            } else {
                for (int i = 0; i < faceCount; ++i) {
                    const int a = chunk->ReadInt();
                    const int b = chunk->ReadInt();
                    const int c = chunk->ReadInt();
                    chunk->ReadDword(); // Obsolete face data.
                    CKMaterial *material = static_cast<CKMaterial *>(chunk->ReadObject(mesh.GetCKContext()));
                    mesh.SetFaceMaterial(i, material);
                    mesh.SetFaceVertexIndex(i, a, b, c);
                }
            }
        }
    }

    mesh.UnOptimize();
    if (saveFlags & 0x04)
        mesh.BuildNormals();
    else
        mesh.BuildFaceNormals();

    if (chunk->SeekIdentifier(CK_STATESAVE_MESHLINES)) {
        const int lineCount = chunk->ReadInt();
        mesh.SetLineCount(lineCount);
        if (version >= 1) {
            // Skip a block larger than the allocated indices instead of overflowing them.
            const int size = chunk->ReadInt();
            const bool fits = size >= 0 &&
                static_cast<size_t>(size) <= static_cast<size_t>(mesh.GetLineCount()) * 2 * sizeof(CKWORD);
            chunk->ReadAndFillBuffer_LEndian16(size, fits ? mesh.GetLineIndices() : nullptr);
        } else {
            for (int i = 0; i < lineCount; ++i) {
                const int a = chunk->ReadInt();
                const int b = chunk->ReadInt();
                mesh.SetLine(i, a, b);
            }
        }
    }
}

CKERROR RCKMesh::Load(CKStateChunk *chunk, CKFile *file) {
    if (!chunk)
        return CKERR_INVALIDPARAMETER;

    // Call base class load
    CKBeObject::Load(chunk, file);

    // Clear existing channels if not loading from file
    if (!file) {
        while (GetChannelCount() > 0)
            RemoveChannel(0);
    }

    // Get data version for format handling
    int dataVersion = chunk->GetDataVersion();
    CKDWORD loadFlags = 0;

    // Read mesh flags
    if (chunk->SeekIdentifier(CK_STATESAVE_MESHFLAGS)) {
        CKDWORD flags = chunk->ReadDword();
        flags &= VXMESH_ALLFLAGS;
        const CKDWORD allowedMeshFlags =
            VXMESH_VISIBLE |
            VXMESH_RENDERCHANNELS |
            VXMESH_HASTRANSPARENCY |
            VXMESH_PRELITMODE |
            VXMESH_WRAPU |
            VXMESH_WRAPV |
            VXMESH_FORCETRANSPARENCY |
            VXMESH_TRANSPARENCYUPTODATE |
            VXMESH_UV_CHANGED |
            VXMESH_NORMAL_CHANGED |
            VXMESH_COLOR_CHANGED |
            VXMESH_POS_CHANGED |
            VXMESH_HINTDYNAMIC |
            VXMESH_GENNORMALS |
            VXMESH_PROCEDURALUV |
            VXMESH_PROCEDURALPOS |
            VXMESH_STRIPIFY |
            VXMESH_MONOMATERIAL |
            VXMESH_PM_BUILDNORM |
            VXMESH_BWEIGHTS_CHANGED;
        flags &= allowedMeshFlags;
        SetFlags(flags);
    }

    // Temporary material group index mapping
    XArray<int> groupIndices;
    groupIndices.Resize(0);

    if (dataVersion >= 9) {
        // New format (version 9+)
        if (GetClassID() != CKCID_PATCHMESH) {
            // Load material groups
            if (chunk->SeekIdentifier(CK_STATESAVE_MESHMATERIALS)) {
                int groupCount = chunk->ReadInt();

                // Clear existing material groups - IDA calls DeleteRenderGroup here
                DeleteRenderGroup();

                groupIndices.Resize(groupCount);

                for (int i = 0; i < groupCount; i++) {
                    CKMaterial *mat = (CKMaterial *) chunk->ReadObject(m_Context);
                    if (i > 0 && !mat) {
                        // Null material after first - use group 0
                        groupIndices[i] = 0;
                    } else {
                        CKMaterialGroup *group = new CKMaterialGroup();
                        group->m_Material = (RCKMaterial *) mat;
                        groupIndices[i] = (int) m_MaterialGroups.Size();
                        m_MaterialGroups.PushBack(group);
                    }
                    chunk->ReadInt(); // Reserved
                }

                if (m_MaterialGroups.Size() == 0) {
                    CreateNewMaterialGroup(nullptr);
                }
            }

            // Load vertex data using optimized buffer read
            ILoadVertices(chunk, &loadFlags);

            // Load face data
            if (chunk->SeekIdentifier(CK_STATESAVE_MESHFACES)) {
                int faceCount = chunk->ReadInt();
                if (faceCount > 0) {
                    SetFaceCount(faceCount);
                    for (int j = 0; j < faceCount; j++) {
                        // Read packed indices
                        CKDWORD indices01 = chunk->ReadDwordAsWords();
                        int idx0 = (int) (indices01 & 0xFFFF);
                        int idx1 = (int) (indices01 >> 16);

                        CKDWORD idx2AndMat = chunk->ReadDwordAsWords();
                        int idx2 = (int) (idx2AndMat & 0xFFFF);
                        SetFaceVertexIndex(j, idx0, idx1, idx2);

                        // Map material index through group indices if available
                        int matIdx = (idx2AndMat >> 16);
                        if (groupIndices.Size() > 0 && matIdx < groupIndices.Size())
                            matIdx = groupIndices[matIdx];
                        if (matIdx < 0 || matIdx >= m_MaterialGroups.Size())
                            matIdx = 0;
                        m_Faces[j].m_MatIndex = (CKWORD) matIdx;
                    }
                }
            }

            // Load line data using bulk read
            if (chunk->SeekIdentifier(CK_STATESAVE_MESHLINES)) {
                int lineCount = chunk->ReadInt();
                SetLineCount(lineCount);
                // Skip a block larger than the allocated indices instead of overflowing them.
                const int size = chunk->ReadInt();
                const bool fits = size >= 0 && size <= m_LineIndices.Size() * (int) sizeof(CKWORD);
                chunk->ReadAndFillBuffer_LEndian16(size, fits ? m_LineIndices.Begin() : nullptr);
            }

            // Rebuild geometry
            UnOptimize();
            if (loadFlags & 0x04)
                BuildNormals();
            else
                BuildFaceNormals();
        }
    } else if (GetClassID() != CKCID_PATCHMESH) {
        LoadLegacyMesh(*this, chunk);
    }

    // Load material channels - applies to all versions
    if (GetClassID() != CKCID_PATCHMESH && chunk->SeekIdentifier(CK_STATESAVE_MESHCHANNELS)) {
        int channelCount = chunk->ReadInt();
        for (int k = 0; k < channelCount; k++) {
            CKMaterial *material = (CKMaterial *) chunk->ReadObject(m_Context);
            int channelIndex = -1;
            if (file) {
                // File reloads merge material groups by material identity as in the original engine.
                channelIndex = AddChannel(material, TRUE);
            } else if (m_MaterialChannels.Size() < 16) {
                // State chunks describe stored slots, including null or duplicate
                // materials. Their ordinals are used by the face channel masks.
                VxMaterialChannel channel;
                channel.m_Material = material;
                const int vertexCount = GetVertexCount();
                if (vertexCount > 0) {
                    channel.m_UVs = new Vx2DVector[vertexCount];
                    for (int vertex = 0; vertex < vertexCount; ++vertex)
                        channel.m_UVs[vertex] = m_Vertices[vertex].m_UV;
                }
                m_MaterialChannels.PushBack(channel);
                channelIndex = m_MaterialChannels.Size() - 1;
                UVChanged();
                m_FaceChannelMask = 0xFFFF;
                const CKWORD channelBit = static_cast<CKWORD>(1u << channelIndex);
                for (CKFace *face = m_Faces.Begin(); face != m_Faces.End(); ++face)
                    face->m_ChannelMask |= channelBit;
            }

            if (channelIndex < 0) {
                // Skip channel data if channel wasn't added
                chunk->ReadDword(); // flags
                chunk->ReadDword(); // source blend
                chunk->ReadDword(); // dest blend
                int uvCount = chunk->ReadInt();
                for (int m = 0; m < uvCount; m++) {
                    chunk->ReadFloat();
                    chunk->ReadFloat();
                }
            } else {
                CKDWORD channelFlags = chunk->ReadDword();
                m_MaterialChannels[channelIndex].m_SourceBlend = (VXBLEND_MODE) chunk->ReadDword();
                m_MaterialChannels[channelIndex].m_DestBlend = (VXBLEND_MODE) chunk->ReadDword();
                SetChannelFlags(channelIndex, channelFlags);

                int uvCount = chunk->ReadInt();
                int vertexCount = GetVertexCount();
                if (uvCount > 0) {
                    CKDWORD stride;
                    float *uvPtr = (float *) GetTextureCoordinatesPtr(&stride, channelIndex);
                    int writeCount = uvCount < vertexCount ? uvCount : vertexCount;
                    CKBOOL writeUVs = uvPtr && !(m_MaterialChannels[channelIndex].m_Flags & VXCHANNEL_SAMEUV);
                    for (int m = 0; m < uvCount; m++) {
                        float u = chunk->ReadFloat();
                        float v = chunk->ReadFloat();
                        if (writeUVs && m < writeCount) {
                            uvPtr[0] = u;
                            uvPtr[1] = v;
                            uvPtr = (float *) ((char *) uvPtr + stride);
                        }
                    }
                }
            }
        }
    }

    // Load vertex weights
    int weightSize = chunk->SeekIdentifierAndReturnSize(CK_STATESAVE_MESHWEIGHTS);
    if (weightSize > 0) {
        int weightCount = chunk->ReadInt();

        // Format is either:
        // - constant: [int count][float w0]                         => 8 bytes
        // - full:     [int count][int bytes][float[count] ...]      => 8 + 4*count bytes
        // - full+tail:[int count][int bytes][float[count] ...][w0]  => 12 + 4*count bytes
        const int expectedConstantSize = (int) (sizeof(CKDWORD) + sizeof(float));
        if (weightSize == expectedConstantSize) {
            SetVertexWeightsCount(weightCount);
            float weight = chunk->ReadFloat();
            if (m_VertexWeights) {
                float *begin = (float *) m_VertexWeights->Begin();
                float *end = (float *) m_VertexWeights->End();
                for (float *p = begin; p < end; ++p)
                    *p = weight;
            }
        } else {
            SetVertexWeightsCount(weightCount);
            // Skip a block larger than the allocated weights instead of overflowing them.
            const int size = chunk->ReadInt();
            const bool fits = m_VertexWeights && size >= 0 && size <= m_VertexWeights->Size() * (int) sizeof(float);
            chunk->ReadAndFillBuffer_LEndian(size, fits ? m_VertexWeights->Begin() : nullptr);

            const int expectedNoTail = (int) (sizeof(CKDWORD) + sizeof(CKDWORD) + weightCount * sizeof(float));
            if (weightSize >= expectedNoTail + (int) sizeof(float)) {
                // Some formats (and our Save path) append w0; consume it to keep parsing aligned.
                (void) chunk->ReadFloat();
            }
        }
    }

    // Consume the complete packed mask stream and copy its available prefix,
    // including an odd target face after truncating a larger source mesh.
    if (chunk->SeekIdentifier(CK_STATESAVE_MESHFACECHANMASK)) {
        const int maskCount = chunk->ReadInt();
        const int faceCount = GetFaceCount();
        for (int i = 0; i < maskCount / 2; ++i) {
            const CKDWORD packed = chunk->ReadDwordAsWords();
            const int face = 2 * i;
            if (face < faceCount)
                m_Faces[face].m_ChannelMask = static_cast<CKWORD>(packed);
            if (face + 1 < faceCount)
                m_Faces[face + 1].m_ChannelMask = static_cast<CKWORD>(packed >> 16);
        }
        if (maskCount & 1) {
            const CKWORD mask = chunk->ReadWord();
            if (maskCount - 1 < faceCount)
                m_Faces[maskCount - 1].m_ChannelMask = mask;
        }
    }

    // Load progressive mesh data
    int pmSize = chunk->SeekIdentifierAndReturnSize(CK_STATESAVE_PROGRESSIVEMESH);
    if (pmSize == -1) {
        DestroyPM();
    } else {
        if (!m_ProgressiveMesh)
            m_ProgressiveMesh = new CKProgressiveMesh();

        m_ProgressiveMesh->m_VertexCount = chunk->ReadInt();
        m_ProgressiveMesh->m_MorphEnabled = chunk->ReadInt();
        m_ProgressiveMesh->m_MorphStep = chunk->ReadInt();
        pmSize -= 12;

        m_ProgressiveMesh->m_Data.Resize(pmSize / sizeof(CKDWORD));
        chunk->ReadAndFillBuffer_LEndian(pmSize, m_ProgressiveMesh->m_Data.Begin());

        AddPreRenderCallBack(ProgressiveMeshPreRenderCallback, this, FALSE);
    }

    return CK_OK;
}

void RCKMesh::CheckPreDeletion() {
    // Match IDA at 0x10026521
    // Call base class first
    CKObject::CheckPreDeletion();

    // Collect materials that need to be removed (checking IsToBeDeleted flag)
    XArray<CKMaterial *> materialsToRemove;
    int matCount = GetMaterialCount();
    for (int i = 0; i < matCount; ++i) {
        CKMaterial *mat = GetMaterial(i);
        if (mat && mat->IsToBeDeleted()) {
            materialsToRemove.PushBack(mat);
        }
    }

    // Replace marked materials with NULL
    for (CKMaterial **it = materialsToRemove.Begin(); it != materialsToRemove.End(); ++it) {
        ReplaceMaterial(*it, NULL);
    }

    // Clear channel materials that are being deleted
    int channelCount = GetChannelCount();
    for (int i = 0; i < channelCount; ++i) {
        CKMaterial *mat = GetChannelMaterial(i);
        if (mat && mat->IsToBeDeleted()) {
            SetChannelMaterial(i, NULL);
        }
    }
}

int RCKMesh::GetMemoryOccupation() {
    // Count owned host storage using this platform's layouts and capacities.
    int size = CKBeObject::GetMemoryOccupation() + (sizeof(RCKMesh) - sizeof(CKBeObject));
    size += m_Vertices.GetMemoryOccupation(FALSE);
    size += m_VertexColors.GetMemoryOccupation(FALSE);
    size += m_Faces.GetMemoryOccupation(FALSE);
    size += m_FaceVertexIndices.GetMemoryOccupation(FALSE);
    size += m_LineIndices.GetMemoryOccupation(FALSE);
    size += m_ActiveTextureChannels.GetMemoryOccupation(FALSE);
    if (m_VertexWeights)
        size += m_VertexWeights->GetMemoryOccupation(TRUE);

    CKCallbacksContainer *callbacks[2] = {m_RenderCallbacks, m_SubMeshCallbacks};
    for (int i = 0; i < 2; ++i) {
        if (callbacks[i]) {
            size += sizeof(CKCallbacksContainer);
            size += callbacks[i]->m_PreCallBacks.GetMemoryOccupation(FALSE);
            size += callbacks[i]->m_PostCallBacks.GetMemoryOccupation(FALSE);
            if (callbacks[i]->m_Callback)
                size += sizeof(VxCallBack);
        }
    }

    size += m_MaterialGroups.GetMemoryOccupation(FALSE);
    for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        if (!group)
            continue;
        size += sizeof(CKMaterialGroup);
        size += group->m_FaceIndices.GetMemoryOccupation(FALSE);
        size += group->m_Primitives.GetMemoryOccupation(FALSE);
        // XClassArray retains constructed tail entries and their nested storage.
        for (int j = 0; j < group->m_Primitives.Allocated(); ++j)
            size += group->m_Primitives.Begin()[j].m_Indices.GetMemoryOccupation(FALSE);
        CKVBuffer *buffer = GetVBuffer(group);
        if (buffer) {
            size += sizeof(CKVBuffer);
            size += buffer->m_Vertices.GetMemoryOccupation(FALSE);
            size += buffer->m_Colors.GetMemoryOccupation(FALSE);
            size += buffer->m_VertexRemap.GetMemoryOccupation(FALSE);
            size += buffer->m_UVs.GetMemoryOccupation(FALSE);
            for (int j = 0; j < buffer->m_UVs.Allocated(); ++j)
                size += buffer->m_UVs.Begin()[j].GetMemoryOccupation(FALSE);
        }
    }

    size += m_MaterialChannels.GetMemoryOccupation(FALSE);
    for (int i = 0; i < m_MaterialChannels.Size(); ++i) {
        VxMaterialChannel &channel = m_MaterialChannels[i];
        if (channel.m_UVs)
            size += m_Vertices.Size() * sizeof(Vx2DVector);
        if (channel.m_FaceIndices)
            size += channel.m_FaceIndices->GetMemoryOccupation(TRUE);
    }

    if (m_ProgressiveMesh) {
        size += sizeof(CKProgressiveMesh);
        size += m_ProgressiveMesh->m_Data.GetMemoryOccupation(FALSE);
        size += m_ProgressiveMesh->m_EdgeCollapseData.GetMemoryOccupation(FALSE);
        PMEdgeCollapseData *edges = m_ProgressiveMesh->m_EdgeCollapseStruct;
        if (edges) {
            size += sizeof(PMEdgeCollapseData);
            size += edges->vertices.GetMemoryOccupation(FALSE);
            size += edges->heap.GetMemoryOccupation(FALSE);
            size += edges->faces.GetMemoryOccupation(FALSE);
            for (int i = 0; i < edges->vertices.Size(); ++i) {
                PMVertexEx *vertex = edges->vertices[i];
                if (vertex) {
                    size += sizeof(PMVertexEx);
                    size += vertex->neighbors.GetMemoryOccupation(FALSE);
                    size += vertex->faces.GetMemoryOccupation(FALSE);
                }
            }
            for (int i = 0; i < edges->faces.Size(); ++i)
                if (edges->faces[i])
                    size += sizeof(PMFace);
        }
    }
    return size;
}

CKBOOL RCKMesh::IsObjectUsed(CKObject *o, CK_CLASSID cid) {
    // Match IDA at 0x10026869
    // Check if object is a material
    if (cid == CKCID_MATERIAL) {
        // Check material groups first (not channels!)
        int matCount = GetMaterialCount();
        for (int i = 0; i < matCount; ++i) {
            if (o == GetMaterial(i)) {
                return TRUE;
            }
        }
    }
    // Call base class for other checks
    return CKBeObject::IsObjectUsed(o, cid);
}

// Dependencies Functions
CKERROR RCKMesh::PrepareDependencies(CKDependenciesContext &context) {
    // Call base class first - matches IDA at 0x10028c2a
    CKERROR result = CKBeObject::PrepareDependencies(context);
    if (result != CK_OK)
        return result;

    // Check if material dependencies should be processed (flag bit 0)
    // Corresponds to IDA's GetClassDependencies(a2, 32) & 1
    if ((context.GetClassDependencies(CKCID_MESH) & 1) != 0) {
        // Iterate through all materials in material groups
        int materialCount = GetMaterialCount();
        for (int i = 0; i < materialCount; ++i) {
            CKMaterial *mat = GetMaterial(i);
            if (mat) {
                mat->PrepareDependencies(context);
            }
        }

        // Iterate through material channels
        for (int i = 0; i < m_MaterialChannels.Size(); ++i) {
            if (m_MaterialChannels[i].m_Material) {
                m_MaterialChannels[i].m_Material->PrepareDependencies(context);
            }
        }
    }

    return context.FinishPrepareDependencies(this, m_ClassID);
}

CKERROR RCKMesh::RemapDependencies(CKDependenciesContext &context) {
    // Call base class first - matches IDA at 0x10028d3c
    CKERROR result = CKBeObject::RemapDependencies(context);
    if (result != CK_OK)
        return result;

    // Check if material dependencies should be remapped (flag bit 0)
    // Corresponds to IDA's GetClassDependencies(a2, 32) & 1
    if ((context.GetClassDependencies(CKCID_MESH) & 1) != 0) {
        // Remap material groups
        for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (group && group->m_Material) {
                group->m_Material = (RCKMaterial *) context.Remap(group->m_Material);
            }
        }

        // Remap material channel materials
        for (int i = 0; i < m_MaterialChannels.Size(); ++i) {
            if (m_MaterialChannels[i].m_Material) {
                m_MaterialChannels[i].m_Material = (RCKMaterial *) context.Remap(m_MaterialChannels[i].m_Material);
            }
        }
    }

    return CK_OK;
}

CKERROR RCKMesh::Copy(CKObject &o, CKDependenciesContext &context) {
    if (&o == this)
        return CK_OK;

    // Match IDA at 0x10028e2b
    // Call base class first
    CKERROR result = CKBeObject::Copy(o, context);
    if (result != CK_OK)
        return result;

    RCKMesh *source = (RCKMesh *) &o;

    // Copy starts from source state; clear target-only mutable runtime state first.
    while (GetChannelCount() > 0)
        RemoveChannel(0);
    if (m_ProgressiveMesh) {
        delete m_ProgressiveMesh;
        m_ProgressiveMesh = nullptr;
        RemovePreRenderCallBack((CK_MESHRENDERCALLBACK) ProgressiveMeshPreRenderCallback, this);
    }

    const CKDWORD copiedSemanticFlags =
        source->m_Flags & (VXMESH_VISIBLE |
                           VXMESH_RENDERCHANNELS |
                           VXMESH_PRELITMODE |
                           VXMESH_WRAPU |
                           VXMESH_WRAPV |
                           VXMESH_FORCETRANSPARENCY |
                           VXMESH_HINTDYNAMIC |
                           VXMESH_GENNORMALS |
                           VXMESH_PROCEDURALUV |
                           VXMESH_PROCEDURALPOS |
                           VXMESH_STRIPIFY |
                           VXMESH_PM_BUILDNORM);

    // Copy vertex data using memcpy for efficiency
    int vertexCount = source->GetVertexCount();
    SetVertexCount(vertexCount);
    if (vertexCount > 0) {
        // Copy vertices (VxVertex = 32 bytes)
        if (m_Vertices.Size() > 0 && source->m_Vertices.Size() > 0) {
            memcpy(&m_Vertices[0], &source->m_Vertices[0], 32 * vertexCount);
        }
        // Copy vertex colors (VxColors = 8 bytes)
        if (m_VertexColors.Size() > 0 && source->m_VertexColors.Size() > 0) {
            memcpy(&m_VertexColors[0], &source->m_VertexColors[0], 8 * vertexCount);
        }
    }

    // Delete existing render groups and copy material groups from source
    DeleteRenderGroup();
    for (int i = 0; i < source->m_MaterialGroups.Size(); ++i) {
        CKMaterialGroup *srcGroup = source->m_MaterialGroups[i];
        // Create new group and copy from source (matches IDA VxMaterial copy pattern)
        CKMaterialGroup *newGroup = new CKMaterialGroup();
        if (newGroup) {
            // Copy material pointer
            newGroup->m_Material = srcGroup->m_Material;
            // Copy all other fields from source group
            newGroup->m_HasValidPrimitives = srcGroup->m_HasValidPrimitives;
            newGroup->m_MinVertexIndex = srcGroup->m_MinVertexIndex;
            newGroup->m_MaxVertexIndex = srcGroup->m_MaxVertexIndex;
            newGroup->m_BaseVertex = srcGroup->m_BaseVertex;
            newGroup->m_VertexCount = srcGroup->m_VertexCount;
            newGroup->m_RemapData = 0;
            if (srcGroup->m_RemapData) {
                CKVBuffer *srcVb = GetVBuffer(srcGroup);
                if (srcVb) {
                    CKVBuffer *dstVb = new CKVBuffer();
                    if (dstVb) {
                        dstVb->m_Vertices = srcVb->m_Vertices;
                        dstVb->m_Colors = srcVb->m_Colors;
                        dstVb->m_UVs = srcVb->m_UVs;
                        dstVb->m_VertexRemap = srcVb->m_VertexRemap;
                        newGroup->m_RemapData = reinterpret_cast<CKUINTPTR>(dstVb);
                    }
                }
            }
            m_MaterialGroups.PushBack(newGroup);
        }
    }

    // Copy face data
    int faceCount = source->GetFaceCount();
    m_Faces.Resize(faceCount);
    m_FaceVertexIndices.Resize(3 * faceCount);
    if (faceCount > 0) {
        // Copy face structures (CKFace = sizeof(CKFace) bytes per face)
        if (m_Faces.Size() > 0 && source->m_Faces.Size() > 0) {
            memcpy(&m_Faces[0], &source->m_Faces[0], sizeof(CKFace) * faceCount);
        }
        // Copy face vertex indices (3 WORDs per face)
        if (m_FaceVertexIndices.Size() > 0 && source->m_FaceVertexIndices.Size() > 0) {
            memcpy(&m_FaceVertexIndices[0], &source->m_FaceVertexIndices[0], sizeof(CKWORD) * 3 * faceCount);
        }
    }
    SetFaceCount(faceCount);

    // Copy line topology.
    m_LineIndices = source->m_LineIndices;

    // Channel ordinals and face membership remain meaningful after material deletion
    // or dependency remapping. Clone stored slots instead of merging by material.
    const int channelCount = source->GetChannelCount();
    for (int i = 0; i < channelCount; ++i) {
        const VxMaterialChannel &srcChannel = source->m_MaterialChannels[i];
        VxMaterialChannel channel;
        channel.m_Material = srcChannel.m_Material;
        channel.m_SourceBlend = srcChannel.m_SourceBlend;
        channel.m_DestBlend = srcChannel.m_DestBlend;
        channel.m_Flags = srcChannel.m_Flags;
        if (srcChannel.m_UVs && vertexCount > 0) {
            channel.m_UVs = new Vx2DVector[vertexCount];
            memcpy(channel.m_UVs, srcChannel.m_UVs, sizeof(Vx2DVector) * vertexCount);
        }
        m_MaterialChannels.PushBack(channel);
    }

    // Copy vertex weights
    int weightsCount = source->GetVertexWeightsCount();
    SetVertexWeightsCount(weightsCount);
    if (weightsCount > 0) {
        float *destWeights = GetVertexWeightsPtr();
        float *srcWeights = source->GetVertexWeightsPtr();
        if (destWeights && srcWeights) {
            memcpy(destWeights, srcWeights, sizeof(float) * weightsCount);
        }
    }

    // Copy progressive mesh if present
    // Match IDA at 0x10029251-0x100292cc
    if (source->m_ProgressiveMesh) {
        // Allocate and copy using the copy constructor (matches IDA sub_100298F0)
        m_ProgressiveMesh = new CKProgressiveMesh(*source->m_ProgressiveMesh);
        // Add the pre-render callback
        AddPreRenderCallBack(ProgressiveMeshPreRenderCallback, this, FALSE);
    }

    SetFlags(copiedSemanticFlags);
    // New PM data needs its own groups even when the destination was already
    // up-to-date before Copy. The pre-render callback performs the rebuild.
    CKObject::ModifyObjectFlags(0, CK_OBJECT_UPTODATE);
    m_Valid = FALSE;
    InvalidateHardwareBuffers();

    return CK_OK;
}

// Scene management
void RCKMesh::AddToScene(CKScene *scene, CKBOOL dependencies) {
    // Match IDA at 0x10026411
    if (!scene)
        return;

    CKBeObject::AddToScene(scene, dependencies);

    if (dependencies) {
        // Add all materials to the scene
        int materialCount = GetMaterialCount();
        for (int i = 0; i < materialCount; ++i) {
            CKMaterial *mat = GetMaterial(i);
            if (mat) {
                mat->AddToScene(scene, dependencies);
            }
        }
    }
}

void RCKMesh::RemoveFromScene(CKScene *scene, CKBOOL dependencies) {
    // Match IDA at 0x10026499
    if (!scene)
        return;

    CKBeObject::RemoveFromScene(scene, dependencies);

    if (dependencies) {
        // Remove all materials from the scene
        int materialCount = GetMaterialCount();
        for (int i = 0; i < materialCount; ++i) {
            CKMaterial *mat = GetMaterial(i);
            if (mat) {
                mat->RemoveFromScene(scene, dependencies);
            }
        }
    }
}

// Class Registering
CKSTRING RCKMesh::GetClassName() {
    return "Mesh";
}

int RCKMesh::GetDependenciesCount(int mode) {
    int count;
    switch (mode) {
    case 1:
        count = 1;
        break;
    case 2:
        count = 1;
        break;
    case 3:
        count = 0;
        break;
    case 4:
        count = 1;
        break;
    default:
        count = 0;
        break;
    }
    return count;
}

CKSTRING RCKMesh::GetDependencies(int i, int mode) {
    if (i == 0) {
        return "Material";
    }
    return nullptr;
}

void RCKMesh::Register() {
    // Based on IDA decompilation at 0x10028b53
    CKCLASSNOTIFYFROMCID(RCKMesh, CKCID_MATERIAL);
    CKPARAMETERFROMCLASS(RCKMesh, CKPGUID_MESH);
    CKCLASSDEFAULTOPTIONS(RCKMesh, CK_GENERALOPTIONS_CANUSECURRENTOBJECT);
}

CKMesh *RCKMesh::CreateInstance(CKContext *Context) {
    return new RCKMesh(Context);
}

CK_CLASSID RCKMesh::m_ClassID = CKCID_MESH;

// Helper methods
CKDWORD RCKMesh::GetSaveFlags() {
    // Match IDA at 0x10026f1f
    // Start with all save flags enabled (binary 1111)
    // Bit 0 (0x01): All diffuse colors identical - only save first
    // Bit 1 (0x02): All specular colors identical - only save first
    // Bit 2 (0x04): Normals can be rebuilt from faces and are skipped
    // Bit 3 (0x08): All UVs identical - only save first
    // Bit 4 (0x10): Skip positions (flag 0x200000 set)
    CKDWORD flags = 0x0F;

    int vertexCount = m_Vertices.Size();
    int faceCount = m_Faces.Size();

    // Get first vertex color and specular for comparison
    CKDWORD firstColor = m_VertexColors.Size() > 0 ? m_VertexColors[0].Color : 0;
    CKDWORD firstSpecular = m_VertexColors.Size() > 0 ? m_VertexColors[0].Specular : 0;

    // Check flag 0x200000 - if set, add flag 0x10 (skip positions)
    if ((m_Flags & VXMESH_PROCEDURALPOS) != 0)
        flags |= 0x10;

    // Check if all UVs are identical (if not 0x100000 flag set)
    // IDA: if UV differs, clear bit 3 (0x08)
    if (!(m_Flags & VXMESH_PROCEDURALUV) && vertexCount > 0) {
        float firstU = m_Vertices[0].m_UV.x;
        float firstV = m_Vertices[0].m_UV.y;
        for (int i = 0; i < vertexCount; ++i) {
            if (m_Vertices[i].m_UV.x != firstU || m_Vertices[i].m_UV.y != firstV) {
                flags &= ~0x08; // UVs differ, clear bit 3
                break;
            }
        }
    }

    // Check if all diffuse colors are identical
    // IDA: if color differs, clear bit 0 (0x01)
    for (int j = 0; j < vertexCount; ++j) {
        if (m_VertexColors[j].Color != firstColor) {
            flags &= ~0x01;
            break;
        }
    }

    // Check if all specular colors are identical
    // IDA: if specular differs, clear bit 1 (0x02)
    for (int j = 0; j < vertexCount; ++j) {
        if (m_VertexColors[j].Specular != firstSpecular) {
            flags &= ~0x02;
            break;
        }
    }

    // Check if normals can be rebuilt (0x280000 flag check)
    // IDA: when (m_Flags & 0x280000) == 0, it calls BuildFaceNormals and then
    // tries to determine whether vertex normals can be regenerated from faces.
    if (!(m_Flags & (VXMESH_GENNORMALS | VXMESH_PROCEDURALPOS)) && vertexCount > 0) {
        if (faceCount <= 0) {
            flags &= ~0x04;
            return flags;
        }

        BuildFaceNormals();

        // Build vertex normals from face normals
        XArray<VxVector> vertexNormals;
        vertexNormals.Resize(vertexCount);
        for (int i = 0; i < vertexCount; ++i) {
            vertexNormals[i] = VxVector(0, 0, 0);
        }

        CKBOOL canRebuildNormals = TRUE;
        CKWORD *faceIndices = m_FaceVertexIndices.Begin();
        for (int f = 0; f < faceCount; ++f) {
            VxVector &faceNormal = m_Faces[f].m_Normal;
            for (int i = 0; i < 3; ++i) {
                if (faceIndices[i] >= vertexCount) {
                    canRebuildNormals = FALSE;
                    continue;
                }
                vertexNormals[faceIndices[i]] += faceNormal;
            }
            faceIndices += 3;
        }

        // 0x10026F1F compares the magnitude of the mean absolute error.
        // Stored normals retain their length; only the reconstructed normals
        // are normalized. Normalizing both would discard non-unit normals.
        VxVector averageError(0.0f, 0.0f, 0.0f);
        for (int i = 0; i < vertexCount && canRebuildNormals; ++i) {
            VxVector computed = vertexNormals[i];
            if (computed.SquareMagnitude() > 0.0f) {
                computed.Normalize();
            }
            const VxVector &stored = m_Vertices[i].m_Normal;
            averageError.x += std::fabs(stored.x - computed.x);
            averageError.y += std::fabs(stored.y - computed.y);
            averageError.z += std::fabs(stored.z - computed.z);
        }
        averageError /= static_cast<float>(vertexCount);

        if (!canRebuildNormals || averageError.Magnitude() > 0.001) {
            flags &= ~0x04;
        }
    }

    return flags;
}

void RCKMesh::UpdateBoundingVolumes(CKBOOL force) {
    // Match IDA at 0x1001f1c4
    // IDA version always computes (no early return based on flag check)
    // The 'force' parameter is passed but not used in the original

    int vertexCount = m_Vertices.Size();
    if (vertexCount <= 0) {
        // IDA: Zero everything and set valid flag
        m_BaryCenter = VxVector(0, 0, 0);
        m_LocalBox.Min = VxVector(0, 0, 0);
        m_LocalBox.Max = VxVector(0, 0, 0);
        m_Radius = 0.0f;
        m_Flags |= 0x01; // Set valid flag
        return;
    }

    // Initialize with first vertex
    VxVector minPos = m_Vertices[0].m_Position;
    VxVector maxPos = m_Vertices[0].m_Position;
    VxVector center = m_Vertices[0].m_Position;

    // Calculate bounding box and accumulate center
    for (int i = 1; i < vertexCount; i++) {
        VxVector &pos = m_Vertices[i].m_Position;
        center += pos;

        if (pos.x < minPos.x) minPos.x = pos.x;
        if (pos.y < minPos.y) minPos.y = pos.y;
        if (pos.z < minPos.z) minPos.z = pos.z;
        if (pos.x > maxPos.x) maxPos.x = pos.x;
        if (pos.y > maxPos.y) maxPos.y = pos.y;
        if (pos.z > maxPos.z) maxPos.z = pos.z;
    }

    // Calculate barycenter
    center *= (1.0f / (float) vertexCount);
    m_BaryCenter = center;

    // Calculate radius squared (distance from barycenter to farthest vertex)
    float radiusSq = 0.0f;
    for (int i = 0; i < vertexCount; i++) {
        VxVector diff = m_Vertices[i].m_Position - m_BaryCenter;
        float distSq = diff.x * diff.x + diff.y * diff.y + diff.z * diff.z;
        if (distSq > radiusSq) {
            radiusSq = distSq;
        }
    }
    m_Radius = sqrtf(radiusSq);

    // Set bounding box
    m_LocalBox.Min = minPos;
    m_LocalBox.Max = maxPos;

    m_Flags |= VXMESH_BOUNDINGUPTODATE;
}

// Material channel management
int RCKMesh::AddChannel(CKMaterial *material, CKBOOL CopySrcUv) {
    // Match IDA at 0x1001d034
    if (!material)
        return -1;

    // Check if channel already exists
    int existingIndex = RCKMesh::GetChannelByMaterial(material);
    if (existingIndex >= 0)
        return existingIndex;

    // Face membership is stored in CKFace::m_ChannelMask.
    if (m_MaterialChannels.Size() >= (int)(sizeof(CKWORD) * 8))
        return -1;

    VxMaterialChannel channel;
    m_MaterialChannels.PushBack(channel);

    // Get pointer to newly added channel
    int channelIndex = m_MaterialChannels.Size() - 1;
    VxMaterialChannel *newChannel = &m_MaterialChannels[channelIndex];

    // IDA: v17.m_Material = a2; (the new channel must reference the material)
    newChannel->m_Material = material;

    // Allocate and initialize UV array (original allocates and zeros even when CopySrcUv == FALSE)
    int vertexCount = m_Vertices.Size();
    Vx2DVector *uv = vertexCount > 0 ? new Vx2DVector[vertexCount] : nullptr;
    for (int i = 0; i < vertexCount; ++i) {
        uv[i].x = 0.0f;
        uv[i].y = 0.0f;
    }
    newChannel->m_UVs = uv;

    // Copy UV from vertices if requested
    if (CopySrcUv && uv) {
        VxVertex *vertices = m_Vertices.Begin();
        for (int i = 0; i < vertexCount; ++i) {
            uv[i].x = vertices[i].m_UV.x;
            uv[i].y = vertices[i].m_UV.y;
        }
    }

    UVChanged();
    m_FaceChannelMask = 0xFFFF;

    // Update face channel masks
    CKWORD channelBit = static_cast<CKWORD>(1u << channelIndex);
    for (CKFace *face = m_Faces.Begin(); face != m_Faces.End(); ++face) {
        face->m_ChannelMask |= channelBit;
    }

    return channelIndex;
}

void RCKMesh::RemoveChannel(CKMaterial *material) {
    int index = GetChannelByMaterial(material);
    if (index >= 0) {
        RemoveChannel(index);
    }
}

void RCKMesh::RemoveChannel(int index) {
    // Match IDA at 0x1001d2a9
    if (index >= 0 && index < m_MaterialChannels.Size()) {
        VxMaterialChannel &channel = m_MaterialChannels[index];
        // Clear channel (VxMaterialChannel::Clear semantics)
        channel.Clear();
        m_MaterialChannels.RemoveAt(index);

        CKWORD lowerMask = index > 0 ? static_cast<CKWORD>((1u << index) - 1u) : 0;
        for (CKFace *face = m_Faces.Begin(); face != m_Faces.End(); ++face) {
            CKWORD lowerBits = static_cast<CKWORD>(face->m_ChannelMask & lowerMask);
            CKWORD higherBits = static_cast<CKWORD>((face->m_ChannelMask >> (index + 1)) << index);
            face->m_ChannelMask = lowerBits | higherBits;
        }

        m_FaceChannelMask = 0xFFFF;
        UVChanged();
    }
}

// Match IDA at 0x1001d696
int RCKMesh::GetChannelByMaterial(CKMaterial *material) {
    if (!material)
        return -1;
    for (int i = 0; i < m_MaterialChannels.Size(); i++) {
        if (m_MaterialChannels[i].m_Material == material) {
            return i;
        }
    }
    return -1;
}

void RCKMesh::DeleteRenderGroup() {
    // Match IDA at 0x1001e1d8
    for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        if (group) {
            DeleteVBuffer(group);
            delete group;
        }
    }
    m_MaterialGroups.Clear();
    m_Valid = FALSE;
}

// Match IDA at 0x1002AB90
int RCKMesh::GetMaterialGroupIndex(CKMaterial *mat, CKBOOL create) {
    for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
        if (m_MaterialGroups[i]->m_Material == mat)
            return i;
    }
    if (create)
        return CreateNewMaterialGroup(mat);
    else
        return -1;
}

// Match IDA at 0x1002ac70
int RCKMesh::CreateNewMaterialGroup(CKMaterial *mat) {
    CKMaterialGroup *group = new CKMaterialGroup(mat);
    m_MaterialGroups.PushBack(group);
    return m_MaterialGroups.Size() - 1;
}

void RCKMesh::DestroyPM() {
    // Match IDA at 0x10025637
    if (!m_ProgressiveMesh)
        return;

    // Delete the progressive mesh data
    delete m_ProgressiveMesh;
    m_ProgressiveMesh = nullptr;

    // Remove the pre-render callback
    RemovePreRenderCallBack((CK_MESHRENDERCALLBACK) ProgressiveMeshPreRenderCallback, this);

    // Rebuild render groups
    CreateRenderGroups();
}

/**
 * @brief Look up parent vertex for progressive mesh at given LOD level.
 *
 * This is a helper function matching IDA sub_10023DD7.
 * Given a vertex index and current LOD vertex count, finds the
 * parent vertex index by traversing the collapse chain.
 *
 * @param pm Progressive mesh data
 * @param vertexIndex Original vertex index
 * @return Parent vertex index at current LOD level
 */
static int PMGetParentVertex(CKProgressiveMesh *pm, int vertexIndex) {
    if (!pm || pm->m_VertexCount <= 0 || vertexIndex < 0)
        return 0;

    int dataSize = pm->m_Data.Size();
    int steps = 0;
    while (vertexIndex >= pm->m_VertexCount) {
        if (vertexIndex < 0 || vertexIndex >= dataSize || steps++ > dataSize)
            return 0;
        vertexIndex = (int) pm->m_Data[vertexIndex];
    }
    return vertexIndex;
}

bool CKRETestPMRemappedTriangleIsDegenerate(int vertexCount, const CKDWORD *parents, int parentCount, CKWORD a, CKWORD b, CKWORD c) {
    CKProgressiveMesh pm;
    pm.m_VertexCount = vertexCount;
    pm.m_Data.Resize(parentCount);
    for (int i = 0; i < parentCount; ++i)
        pm.m_Data[i] = parents[i];

    const CKWORD v0 = (CKWORD) PMGetParentVertex(&pm, a);
    const CKWORD v1 = (CKWORD) PMGetParentVertex(&pm, b);
    const CKWORD v2 = (CKWORD) PMGetParentVertex(&pm, c);
    return v0 == v1 || v1 == v2 || v2 == v0;
}

/**
 * @brief Look up parent vertex with LOD limit for geo-morphing.
 *
 * This is a helper function matching IDA sub_10023E13.
 * Similar to PMGetParentVertex but with an explicit vertex count limit.
 *
 * @param pm Progressive mesh data
 * @param vertexIndex Original vertex index
 * @param vertexCount Maximum vertex count (LOD level)
 * @return Parent vertex index at given LOD level
 */
static int PMGetParentVertexEx(CKProgressiveMesh *pm, int vertexIndex, int vertexCount) {
    if (!pm || vertexCount <= 0 || vertexIndex < 0)
        return 0;

    int dataSize = pm->m_Data.Size();
    int steps = 0;
    while (vertexIndex >= vertexCount) {
        if (vertexIndex < 0 || vertexIndex >= dataSize || steps++ > dataSize)
            return 0;
        vertexIndex = (int) pm->m_Data[vertexIndex];
    }
    return vertexIndex;
}

/**
 * @brief Linear interpolation between two VxVectors.
 *
 * Matches IDA sub_10029720.
 *
 * @param result Output vector
 * @param t Interpolation factor (0-1)
 * @param from Source vector
 * @param to Target vector
 */
static void VxVectorLerp(VxVector *result, float t, const VxVector *from, const VxVector *to) {
    result->x = from->x + (to->x - from->x) * t;
    result->y = from->y + (to->y - from->y) * t;
    result->z = from->z + (to->z - from->z) * t;
}

static void PMInterpolateGeoMorphVertex(VxVertex *result, float t, const VxVertex *current, const VxVertex *target) {
    VxVectorLerp(&result->m_Position, t, &current->m_Position, &target->m_Position);
    VxVectorLerp(&result->m_Normal, t, &current->m_Normal, &target->m_Normal);
    result->m_UV.x = current->m_UV.x + (target->m_UV.x - current->m_UV.x) * t;
    result->m_UV.y = current->m_UV.y + (target->m_UV.y - current->m_UV.y) * t;
}

void CKRETestInterpolatePMGeoMorphVertex(VxVertex *result, float t, const VxVertex *current, const VxVertex *target) {
    PMInterpolateGeoMorphVertex(result, t, current, target);
}

void RCKMesh::BuildRenderMesh() {
    // Match IDA at 0x100257b1
    // Check if object is up-to-date; if so, nothing to do
    if (m_ObjectFlags & CK_OBJECT_UPTODATE)
        return;

    // Must have progressive mesh data
    if (!m_ProgressiveMesh)
        return;

    SetVerticesRendered(m_ProgressiveMesh->m_VertexCount);

    // Prepare material groups with proper primitive sizes
    const int faceCount = m_FaceVertexIndices.Size() / 3;
    for (int i = 0; i < m_MaterialGroups.Size(); i++) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        ResetMaterialGroup(group, faceCount);
        group->m_VertexCount = m_Vertices.Size();
    }

    // Allocate temporary face index buffer
    int pmVertexCount = 0;
    XArray<CKWORD> renderIndices;
    XArray<CKFace> renderFaces;
    XArray<int> renderFaceOrdinals;
    renderIndices.Reserve(m_FaceVertexIndices.Size());

    if (m_ProgressiveMesh->m_MorphEnabled) {
        // Geo-morphing enabled - need to interpolate vertices
        m_Valid = FALSE;

        // Determine current and target LOD levels
        int targetVertexCount = m_Vertices.Size();
        int currentCount = targetVertexCount;

        if (targetVertexCount == 0) {
            currentCount = 0;
        } else if (m_ProgressiveMesh->m_MorphStep > 0) {
            // With morph step, use additive stepping
            while (currentCount > m_ProgressiveMesh->m_VertexCount) {
                const int step = m_ProgressiveMesh->m_MorphStep;
                currentCount = currentCount > step ? currentCount - step : 0;
            }
            const int remaining = targetVertexCount - currentCount;
            targetVertexCount = m_ProgressiveMesh->m_MorphStep >= remaining
                ? targetVertexCount
                : currentCount + m_ProgressiveMesh->m_MorphStep;
        } else if (m_ProgressiveMesh->m_VertexCount) {
            // Without morph step, use power-of-2 stepping
            while (currentCount >= m_ProgressiveMesh->m_VertexCount) {
                currentCount >>= 1;
            }
            targetVertexCount = currentCount * 2;
        } else {
            currentCount = 0;
            targetVertexCount = 1;
        }

        // Calculate interpolation factor
        float lerpFactor = 0.0f;
        if (targetVertexCount != currentCount) {
            lerpFactor = (float) (m_ProgressiveMesh->m_VertexCount - currentCount) /
                         (float) (targetVertexCount - currentCount);
        }

        // Store target vertex count in reserved field for later use
        m_ProgressiveMesh->m_Reserved = targetVertexCount;

        // Resize interpolated vertex storage
        m_ProgressiveMesh->m_EdgeCollapseData.Resize(m_Vertices.Size() * sizeof(VxVertex) / sizeof(CKDWORD));

        // Track which vertices have been processed
        XArray<int> processed;
        processed.Resize(m_Vertices.Size());
        memset(processed.Begin(), 0, processed.Size() * sizeof(int));

        // Get pointers to face data
        CKWORD *faceIndices = m_FaceVertexIndices.Begin();
        CKFace *faces = m_Faces.Begin();
        VxVertex *interpVertices = (VxVertex *) m_ProgressiveMesh->m_EdgeCollapseData.Begin();
        // Every declared vertex must have valid payload, including vertices
        // not referenced by surviving triangles. Rebuild from source each time.
        memcpy(interpVertices, m_Vertices.Begin(), m_Vertices.Size() * sizeof(VxVertex));

        // Process each face
        for (int faceIdx = 0; faceIdx < m_Faces.Size(); faceIdx++) {
            // Get remapped vertex indices at target LOD
            CKWORD v0 = (CKWORD) PMGetParentVertexEx(m_ProgressiveMesh, faceIndices[0], targetVertexCount);
            CKWORD v1 = (CKWORD) PMGetParentVertexEx(m_ProgressiveMesh, faceIndices[1], targetVertexCount);
            CKWORD v2 = (CKWORD) PMGetParentVertexEx(m_ProgressiveMesh, faceIndices[2], targetVertexCount);

            // Skip degenerate faces (where two or more vertices collapsed together)
            if (v0 == v1 || v1 == v2 || v2 == v0) {
                faceIndices += 3;
                continue;
            }

            // Add face index to appropriate material group
            CKWORD faceIdxWord = (CKWORD) faceIdx;
            m_MaterialGroups[faces[faceIdx].m_MatIndex]->m_FaceIndices.PushBack(faceIdxWord);

            // Get vertex indices at current LOD for interpolation
            CKWORD c0 = (CKWORD) PMGetParentVertexEx(m_ProgressiveMesh, faceIndices[0], currentCount);
            CKWORD c1 = (CKWORD) PMGetParentVertexEx(m_ProgressiveMesh, faceIndices[1], currentCount);
            CKWORD c2 = (CKWORD) PMGetParentVertexEx(m_ProgressiveMesh, faceIndices[2], currentCount);

            // Process each vertex of the face
            CKWORD targetVerts[3] = {v0, v1, v2};
            CKWORD currentVerts[3] = {c0, c1, c2};

            for (int vi = 0; vi < 3; vi++) {
                int tv = targetVerts[vi];
                int cv = currentVerts[vi];

                if (!processed[tv]) {
                    processed[tv] = 1;

                    // Interpolate position
                    VxVertex *targetVert = &m_Vertices[tv];
                    VxVertex *currentVert = &m_Vertices[cv];
                    PMInterpolateGeoMorphVertex(&interpVertices[tv], lerpFactor, currentVert, targetVert);
                }
            }

            // Add indices to material group primitives
            CKMaterialGroup *group = m_MaterialGroups[faces[faceIdx].m_MatIndex];
            group->m_Primitives[0].m_Indices.PushBack(v0);
            group->m_Primitives[0].m_Indices.PushBack(v1);
            group->m_Primitives[0].m_Indices.PushBack(v2);

            renderFaces.PushBack(faces[faceIdx]);
            renderFaceOrdinals.PushBack(faceIdx);

            // Track indices for normal rebuilding
            renderIndices.PushBack(v0);
            renderIndices.PushBack(v1);
            renderIndices.PushBack(v2);

            faceIndices += 3;
        }

        pmVertexCount = renderIndices.Size();
    } else {
        // Geo-morphing disabled - simple vertex remapping
        m_ProgressiveMesh->m_Reserved = m_ProgressiveMesh->m_VertexCount;

        CKWORD *faceIndices = m_FaceVertexIndices.Begin();
        CKFace *faces = m_Faces.Begin();

        for (int faceIdx = 0; faceIdx < m_Faces.Size(); faceIdx++) {
            // Get remapped vertex indices at current LOD
            CKWORD v0 = (CKWORD) PMGetParentVertex(m_ProgressiveMesh, faceIndices[0]);
            CKWORD v1 = (CKWORD) PMGetParentVertex(m_ProgressiveMesh, faceIndices[1]);
            CKWORD v2 = (CKWORD) PMGetParentVertex(m_ProgressiveMesh, faceIndices[2]);

            // Skip degenerate faces
            if (v0 == v1 || v1 == v2 || v2 == v0) {
                faceIndices += 3;
                continue;
            }

            // Add face index to material group
            CKWORD faceIdxWord = (CKWORD) faceIdx;
            m_MaterialGroups[faces[faceIdx].m_MatIndex]->m_FaceIndices.PushBack(faceIdxWord);

            // Add indices to material group primitives
            CKMaterialGroup *group = m_MaterialGroups[faces[faceIdx].m_MatIndex];
            group->m_Primitives[0].m_Indices.PushBack(v0);
            group->m_Primitives[0].m_Indices.PushBack(v1);
            group->m_Primitives[0].m_Indices.PushBack(v2);

            renderFaces.PushBack(faces[faceIdx]);
            renderFaceOrdinals.PushBack(faceIdx);

            // Track for normal rebuilding
            renderIndices.PushBack(v0);
            renderIndices.PushBack(v1);
            renderIndices.PushBack(v2);
            pmVertexCount += 3;

            faceIndices += 3;
        }
    }

    // Rebuild normals if needed (IDA: flag 0x1000000)
    if (pmVertexCount && (m_Flags & VXMESH_PM_BUILDNORM)) {
        g_BuildNormalsFunc(renderFaces.Begin(),
                          renderIndices.Begin(),
                          pmVertexCount / 3,
                          m_ProgressiveMesh->m_MorphEnabled
                              ? reinterpret_cast<VxVertex *>(m_ProgressiveMesh->m_EdgeCollapseData.Begin())
                              : m_Vertices.Begin(),
                          m_ProgressiveMesh->m_Reserved);
        // Face normals are indexed by authored face identity, not compact
        // render order. Omitted faces retain their own stored normals.
        for (int f = 0; f < renderFaces.Size(); ++f)
            m_Faces[renderFaceOrdinals[f]].m_Normal = renderFaces[f].m_Normal;
        m_Flags &= ~VXMESH_PM_BUILDNORM;
    }

    // Channel membership uses authored face masks, while indices use the
    // same current LOD and degenerate rejection as the base triangles.
    m_FaceChannelMask = 0xFFFF;
    UpdateChannelIndices();

    for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        group->m_VertexCount = m_ProgressiveMesh->m_Reserved;
        group->m_MinVertexIndex = 0;
        group->m_MaxVertexIndex = group->m_VertexCount;
        UpdateHasValidPrimitives(group);
    }

    // Clean up empty material groups (IDA: sub_1002A380)
    // Keep group 0, remove others that have no faces
    int groupIdx = 1;
    while (groupIdx < m_MaterialGroups.Size()) {
        CKMaterialGroup *group = m_MaterialGroups[groupIdx];
        if (!group->m_Material && group->m_FaceIndices.Size() == 0) {
            delete group;
            m_MaterialGroups.RemoveAt(groupIdx);

            // Update face material indices
            for (int fi = 0; fi < m_Faces.Size(); fi++) {
                if (m_Faces[fi].m_MatIndex > groupIdx)
                    m_Faces[fi].m_MatIndex--;
            }
        } else {
            groupIdx++;
        }
    }

    // The current LOD groups are complete; ordinary group rebuilding would
    // replace their global PM indices with authored topology and remap data.
    m_FaceChannelMask = 0;
    m_Flags |= VXMESH_POS_CHANGED | VXMESH_OPTIMIZED;
    CKObject::ModifyObjectFlags(CK_OBJECT_UPTODATE, 0);
    VertexMove();
}

// =============================================
// Missing virtual method implementations
// =============================================

CKBYTE *RCKMesh::GetModifierVertices(CKDWORD *Stride) {
    // Match IDA at 0x1002a7a0
    return (CKBYTE *) GetPositionsPtr(Stride);
}

int RCKMesh::GetModifierVertexCount() {
    // Match IDA at 0x1002a7c0
    if (m_ProgressiveMesh) {
        return m_ProgressiveMesh->m_VertexCount;
    }
    return m_Vertices.Size();
}

void RCKMesh::ModifierVertexMove(CKBOOL RebuildNormals, CKBOOL RebuildFaceNormals) {
    // Match IDA at 0x1001e0a5
    if (GetLitMode()) {
        if (RebuildNormals) {
            BuildNormals();
        } else if (RebuildFaceNormals) {
            BuildFaceNormals();
        }
    } else if (RebuildFaceNormals || RebuildNormals) {
        BuildFaceNormals();
    }
    VertexMove();
}

CKBYTE *RCKMesh::GetModifierUVs(CKDWORD *Stride, int channel) {
    // Match IDA at 0x1002a800
    return (CKBYTE *) GetTextureCoordinatesPtr(Stride, channel);
}

int RCKMesh::GetModifierUVCount(int channel) {
    // Match IDA at 0x1002a830
    return GetModifierVertexCount();
}

void RCKMesh::ModifierUVMove() {
    UVChanged();
}

// Match IDA at 0x1001c16a
void RCKMesh::SetVertexSpecularColor(int Index, CKDWORD Color) {
    if (Index >= 0 && Index < m_VertexColors.Size()) {
        m_VertexColors[Index].Specular = Color;
        ColorChanged();
    }
}

// Match IDA at 0x1001c1b8
CKDWORD RCKMesh::GetVertexSpecularColor(int Index) {
    if (Index >= 0 && Index < m_VertexColors.Size()) {
        return m_VertexColors[Index].Specular;
    }
    return 0;
}

// Match IDA at 0x1001e865
void RCKMesh::TranslateVertices(VxVector *Vector) {
    CKDWORD stride;
    int vertexCount = GetModifierVertexCount();
    if (vertexCount <= 0)
        return;

    VxVector *positions = (VxVector *) GetModifierVertices(&stride);
    if (!positions)
        return;

    for (int i = 0; i < vertexCount; ++i) {
        *positions += *Vector;
        positions = (VxVector *) ((CKBYTE *) positions + stride);
    }
    ModifierVertexMove(TRUE, FALSE);
}

// Match IDA at 0x1001e4ac
void RCKMesh::ScaleVertices(VxVector *Vector, VxVector *Pivot) {
    CKDWORD stride;
    int vertexCount = GetModifierVertexCount();
    if (vertexCount <= 0)
        return;

    float *positions = (float *) GetModifierVertices(&stride);
    if (!positions)
        return;

    CKDWORD normalStride;
    VxVector *normals = (VxVector *) GetNormalsPtr(&normalStride);

    // Cofactors transform normals with triangle winding under nonuniform scaling.
    // CKPatchMesh (ClassID 53) doesn't scale normals
    if (GetClassID() != CKCID_PATCHMESH && normals) {
        if (Pivot) {
            for (int i = 0; i < vertexCount; ++i) {
                positions[0] = (positions[0] - Pivot->x) * Vector->x + Pivot->x;
                positions[1] = (positions[1] - Pivot->y) * Vector->y + Pivot->y;
                positions[2] = (positions[2] - Pivot->z) * Vector->z + Pivot->z;
                normals->x *= Vector->y * Vector->z;
                normals->y *= Vector->x * Vector->z;
                normals->z *= Vector->x * Vector->y;
                normals->Normalize();
                positions = (float *) ((CKBYTE *) positions + stride);
                normals = (VxVector *) ((CKBYTE *) normals + normalStride);
            }
        } else {
            for (int i = 0; i < vertexCount; ++i) {
                positions[0] *= Vector->x;
                positions[1] *= Vector->y;
                positions[2] *= Vector->z;
                normals->x *= Vector->y * Vector->z;
                normals->y *= Vector->x * Vector->z;
                normals->z *= Vector->x * Vector->y;
                normals->Normalize();
                positions = (float *) ((CKBYTE *) positions + stride);
                normals = (VxVector *) ((CKBYTE *) normals + normalStride);
            }
        }
        ModifierVertexMove(FALSE, TRUE);
    } else {
        if (Pivot) {
            for (int i = 0; i < vertexCount; ++i) {
                positions[0] = (positions[0] - Pivot->x) * Vector->x + Pivot->x;
                positions[1] = (positions[1] - Pivot->y) * Vector->y + Pivot->y;
                positions[2] = (positions[2] - Pivot->z) * Vector->z + Pivot->z;
                positions = (float *) ((CKBYTE *) positions + stride);
            }
        } else {
            for (int i = 0; i < vertexCount; ++i) {
                positions[0] *= Vector->x;
                positions[1] *= Vector->y;
                positions[2] *= Vector->z;
                positions = (float *) ((CKBYTE *) positions + stride);
            }
        }
        ModifierVertexMove(TRUE, TRUE);
    }
}

// Match IDA at 0x1001e792
void RCKMesh::ScaleVertices3f(float X, float Y, float Z, VxVector *Pivot) {
    VxVector scale(X, Y, Z);
    ScaleVertices(&scale, Pivot);
}

// Match IDA at 0x1001e7c8
void RCKMesh::RotateVertices(VxVector *Vector, float Angle) {
    CKDWORD stride;
    int vertexCount = GetModifierVertexCount();
    if (vertexCount <= 0)
        return;

    VxVector *positions = (VxVector *) GetModifierVertices(&stride);
    VxMatrix rot;
    Vx3DMatrixFromRotation(rot, *Vector, Angle);

    for (int i = 0; i < vertexCount; ++i) {
        Vx3DRotateVector(positions, rot, positions);
        positions = (VxVector *) ((CKBYTE *) positions + stride);
    }
    ModifierVertexMove(TRUE, FALSE);
}

// Match IDA at 0x1001cd16 - unsigned comparison, returns axis0() on error
const VxVector &RCKMesh::GetFaceNormal(int Index) {
    if (Index >= 0 && Index < m_Faces.Size()) {
        return m_Faces[Index].m_Normal;
    }
    return VxVector::axis0();
}

// Match IDA at 0x1001ccf6 - no bounds check in original
CKWORD RCKMesh::GetFaceChannelMask(int FaceIndex) {
    if (FaceIndex < 0 || FaceIndex >= m_Faces.Size())
        return 0xFFFF;
    return m_Faces[FaceIndex].m_ChannelMask;
}

// Match IDA at 0x1001c7b7 - no bounds checking in original
VxVector &RCKMesh::GetFaceVertex(int FaceIndex, int VIndex) {
    static VxVector fallback(0.0f, 0.0f, 0.0f);
    fallback = VxVector(0.0f, 0.0f, 0.0f);
    if (FaceIndex < 0 || FaceIndex >= m_Faces.Size() || VIndex < 0 || VIndex >= 3)
        return fallback;
    int vertexIndex = m_FaceVertexIndices[FaceIndex * 3 + VIndex];
    if (vertexIndex < 0 || vertexIndex >= m_Vertices.Size())
        return fallback;
    return m_Vertices[vertexIndex].m_Position;
}

CKBYTE *RCKMesh::GetFaceNormalsPtr(CKDWORD *Stride) {
    if (Stride) *Stride = sizeof(CKFace);
    if (m_Faces.Size() > 0) {
        return (CKBYTE *) &m_Faces[0].m_Normal;
    }
    return nullptr;
}

// Match IDA at 0x1001c958
void RCKMesh::SetFaceMaterialEx(int *FaceIndices, int FaceCount, CKMaterial *Mat) {
    CKWORD matGroupIndex = (CKWORD) GetMaterialGroupIndex(Mat, TRUE);
    for (int i = 0; i < FaceCount; ++i) {
        int faceIndex = FaceIndices[i];
        if (faceIndex >= 0 && faceIndex < m_Faces.Size()) {
            m_Faces[faceIndex].m_MatIndex = matGroupIndex;
        }
    }
    UnOptimize();
}

// Match IDA at 0x1001cbee
void RCKMesh::SetFaceChannelMask(int FaceIndex, CKWORD ChannelMask) {
    if (FaceIndex < 0 || FaceIndex >= m_Faces.Size())
        return;
    CKWORD maskDelta = m_Faces[FaceIndex].m_ChannelMask ^ ChannelMask;
    m_Faces[FaceIndex].m_ChannelMask = ChannelMask;
    m_FaceChannelMask |= maskDelta;
}

// Match IDA at 0x1001c9bf
void RCKMesh::ReplaceMaterial(CKMaterial *oldMat, CKMaterial *newMat) {
    if (oldMat == newMat)
        return;

    const int oldGroupIndex = GetMaterialGroupIndex(oldMat, FALSE);
    if (oldGroupIndex < 0)
        return;

    if (oldGroupIndex == 0) {
        // oldMat is at index 0, just update faces with index 0 to newMat's index
        CKWORD newGroupIndex = (CKWORD) GetMaterialGroupIndex(newMat, TRUE);
        for (int j = 0; j < m_Faces.Size(); ++j) {
            if (m_Faces[j].m_MatIndex == 0)
                m_Faces[j].m_MatIndex = newGroupIndex;
        }
        UnOptimize();
    } else if (newMat) {
        // Just update the material pointer in the group
        m_MaterialGroups[oldGroupIndex]->m_Material = (RCKMaterial *) newMat;
        UnOptimize();
    } else {
        // newMat is null, reassign faces and remove the group
        for (int i = 0; i < m_Faces.Size(); ++i) {
            if (m_Faces[i].m_MatIndex == oldGroupIndex) {
                m_Faces[i].m_MatIndex = 0;
            } else if (m_Faces[i].m_MatIndex > oldGroupIndex) {
                --m_Faces[i].m_MatIndex;
            }
        }
        CKMaterialGroup *oldGroup = m_MaterialGroups[oldGroupIndex];
        if (oldGroup) {
            DeleteVBuffer(oldGroup);
            delete oldGroup;
        }
        m_MaterialGroups.RemoveAt(oldGroupIndex);
        UnOptimize();
    }
}

// Match IDA at 0x1001cc4e
void RCKMesh::ChangeFaceChannelMask(int FaceIndex, CKWORD AddChannelMask, CKWORD RemoveChannelMask) {
    if (FaceIndex < 0 || FaceIndex >= m_Faces.Size())
        return;
    CKWORD updatedMask = ~RemoveChannelMask & (AddChannelMask | m_Faces[FaceIndex].m_ChannelMask);
    CKWORD maskDelta = m_Faces[FaceIndex].m_ChannelMask ^ updatedMask;
    m_Faces[FaceIndex].m_ChannelMask = updatedMask;
    m_FaceChannelMask |= maskDelta;
}

// Match IDA at 0x1001cb8a
void RCKMesh::ApplyGlobalMaterial(CKMaterial *Mat) {
    CKWORD matGroupIndex = (CKWORD) GetMaterialGroupIndex(Mat, TRUE);
    for (CKFace *i = m_Faces.Begin(); i < m_Faces.End(); ++i)
        i->m_MatIndex = matGroupIndex;
    UnOptimize();
}

// Match IDA at 0x1001e8e4
// Duplicate skin payload by source vertex identity; no two new vertices
// share owned bone/weight arrays. This also handles line-only appended copies.
static void MeshDuplicateSkinVertices(CKContext *context, CKMesh *mesh,
                                      const XArray<int> &sources, int oldCount) {
    const XObjectPointerArray &entities = context->GetObjectListByType(CKCID_3DENTITY, TRUE);
    for (CKObject **it = entities.Begin(); it != entities.End(); ++it) {
        CK3dEntity *entity = static_cast<CK3dEntity *>(*it);
        if (!entity || entity->GetCurrentMesh() != mesh)
            continue;
        CKSkin *skin = entity->GetSkin();
        if (!skin || skin->GetVertexCount() != oldCount)
            continue;
        XArray<VxVector> positions, normals;
        XArray<int> offsets, bones;
        XArray<float> weights;
        positions.Resize(oldCount);
        offsets.Resize(oldCount + 1);
        offsets[0] = 0;
        for (int i = 0; i < oldCount; ++i) {
            CKSkinVertexData *data = skin->GetVertexData(i);
            positions[i] = data->GetInitialPos();
            offsets[i + 1] = offsets[i] + data->GetBoneCount();
            for (int bone = 0; bone < data->GetBoneCount(); ++bone) {
                bones.PushBack(data->GetBone(bone));
                weights.PushBack(data->GetWeight(bone));
            }
        }
        const int normalCount = skin->GetNormalCount();
        normals.Resize(normalCount);
        for (int i = 0; i < normalCount; ++i)
            normals[i] = skin->GetNormal(i);
        skin->SetVertexCount(0);
        skin->SetVertexCount(sources.Size());
        skin->SetNormalCount(normalCount ? sources.Size() : 0);
        for (int i = 0; i < sources.Size(); ++i) {
            const int source = sources[i];
            CKSkinVertexData *data = skin->GetVertexData(i);
            data->SetInitialPos(positions[source]);
            data->SetBoneCount(offsets[source + 1] - offsets[source]);
            for (int bone = offsets[source]; bone < offsets[source + 1]; ++bone) {
                data->SetBone(bone - offsets[source], bones[bone]);
                data->SetWeight(bone - offsets[source], weights[bone]);
            }
            if (normalCount) {
                const VxVector normal = source < normalCount ? normals[source] : VxVector(0.0f, 0.0f, 0.0f);
                skin->SetNormal(i, normal);
            }
        }
    }
}

void RCKMesh::DissociateAllFaces() {
    const int indexCount = m_FaceVertexIndices.Size();
    // A pure line mesh has no shared triangle corners to dissociate.
    if (!indexCount)
        return;
    if (indexCount > 0x10000)
        return;

    XArray<int> firstCopy, sources;
    firstCopy.Resize(m_Vertices.Size());
    for (int i = 0; i < firstCopy.Size(); ++i)
        firstCopy[i] = -1;
    sources.Reserve(indexCount);
    for (int corner = 0; corner < indexCount; ++corner) {
        const int source = m_FaceVertexIndices[corner];
        sources.PushBack(source);
        if (firstCopy[source] < 0)
            firstCopy[source] = corner;
    }
    // Lines keep their endpoints, including vertices unused by any triangle.
    for (int i = 0; i < m_LineIndices.Size(); ++i) {
        const int source = m_LineIndices[i];
        if (firstCopy[source] >= 0)
            continue;
        if (sources.Size() == 0x10000)
            return;
        firstCopy[source] = sources.Size();
        sources.PushBack(source);
    }

    const XArray<VxVertex> oldVertices = m_Vertices;
    const XArray<VxColors> oldColors = m_VertexColors;
    XArray<float> oldWeights;
    if (m_VertexWeights)
        oldWeights = *m_VertexWeights;
    m_Vertices.Resize(sources.Size());
    m_VertexColors.Resize(sources.Size());
    if (m_VertexWeights)
        m_VertexWeights->Resize(sources.Size());
    for (int channel = 0; channel < m_MaterialChannels.Size(); ++channel) {
        Vx2DVector *oldUVs = m_MaterialChannels[channel].m_UVs;
        if (!oldUVs)
            continue;
        Vx2DVector *newUVs = new Vx2DVector[sources.Size()];
        for (int i = 0; i < sources.Size(); ++i)
            newUVs[i] = oldUVs[sources[i]];
        delete[] oldUVs;
        m_MaterialChannels[channel].m_UVs = newUVs;
    }
    for (int i = 0; i < sources.Size(); ++i) {
        const int source = sources[i];
        m_Vertices[i] = oldVertices[source];
        m_VertexColors[i] = oldColors[source];
        if (m_VertexWeights)
            (*m_VertexWeights)[i] = source < oldWeights.Size() ? oldWeights[source] : 0.0f;
    }
    for (int corner = 0; corner < indexCount; ++corner)
        m_FaceVertexIndices[corner] = static_cast<CKWORD>(corner);
    for (int i = 0; i < m_LineIndices.Size(); ++i)
        m_LineIndices[i] = static_cast<CKWORD>(firstCopy[m_LineIndices[i]]);
    MeshDuplicateSkinVertices(m_Context, this, sources, oldVertices.Size());
    MeshRemapMorphVertices(m_Context, this, sources, oldVertices.Size());
    VertexMove();
    UVChanged();
    NormalChanged();
    ColorChanged();
    UnOptimize();
    DestroyPM();
}

void RCKMesh::CreateLineStrip(int StartingLine, int Count, int StartingVertexIndex) {
    if (Count <= 0) return;
    for (int i = 0; i < Count; i++) {
        SetLine(StartingLine + i, StartingVertexIndex + i, StartingVertexIndex + i + 1);
    }
}

int RCKMesh::GetChannelCount() {
    return m_MaterialChannels.Size();
}

void RCKMesh::RemoveChannelByMaterial(CKMaterial *Mat) {
    if (!Mat)
        return;
    for (int channel = 0; channel < m_MaterialChannels.Size();) {
        if (m_MaterialChannels[channel].m_Material == Mat)
            RemoveChannel(channel);
        else
            ++channel;
    }
}

// Match IDA at 0x1001d31e
void RCKMesh::ActivateChannel(int Index, CKBOOL Active) {
    if (Index >= 0 && Index < m_MaterialChannels.Size()) {
        if (Active) {
            m_MaterialChannels[Index].m_Flags |= VXCHANNEL_ACTIVE;
        } else {
            m_MaterialChannels[Index].m_Flags &= ~VXCHANNEL_ACTIVE;
        }
    }
}

// Match IDA at 0x1001d418
CKBOOL RCKMesh::IsChannelActive(int Index) {
    if (Index < 0 || Index >= m_MaterialChannels.Size())
        return FALSE;
    return (m_MaterialChannels[Index].m_Flags & VXCHANNEL_ACTIVE) != 0;
}

// Match IDA at 0x1001d391
void RCKMesh::ActivateAllChannels(CKBOOL Active) {
    for (int i = 0; i < m_MaterialChannels.Size(); ++i) {
        if (Active) {
            m_MaterialChannels[i].m_Flags |= VXCHANNEL_ACTIVE;
        } else {
            m_MaterialChannels[i].m_Flags &= ~VXCHANNEL_ACTIVE;
        }
    }
}

// Match IDA at 0x1001d454
void RCKMesh::LitChannel(int Index, CKBOOL Lit) {
    if (Index >= 0 && Index < m_MaterialChannels.Size()) {
        if (Lit) {
            // Lit = TRUE means unlit mode off (clear bit)
            m_MaterialChannels[Index].m_Flags &= ~VXCHANNEL_NOTLIT;
        } else {
            // Lit = FALSE means unlit mode on (set bit)
            m_MaterialChannels[Index].m_Flags |= VXCHANNEL_NOTLIT;
        }
    }
}

// Match IDA at 0x1001d4cd
CKBOOL RCKMesh::IsChannelLit(int Index) {
    return Index >= 0 && Index < m_MaterialChannels.Size() && !(m_MaterialChannels[Index].m_Flags & VXCHANNEL_NOTLIT);
}

// Match IDA at 0x1001d510
CKDWORD RCKMesh::GetChannelFlags(int Index) {
    if (Index < 0 || Index >= m_MaterialChannels.Size())
        return 0;
    return m_MaterialChannels[Index].m_Flags;
}

// Match IDA at 0x1001d549
void RCKMesh::SetChannelFlags(int Index, CKDWORD Flags) {
    if (Index >= 0 && Index < m_MaterialChannels.Size()) {
        if (Flags & VXCHANNEL_SAMEUV) {
            // Delete UV array if using same UV
            delete[] m_MaterialChannels[Index].m_UVs;
            m_MaterialChannels[Index].m_UVs = nullptr;
        } else if (!m_MaterialChannels[Index].m_UVs && m_Vertices.Size()) {
            // Allocate UV array if not already allocated and has vertices
            int vertexCount = m_Vertices.Size();
            Vx2DVector *uvArray = new Vx2DVector[vertexCount];
            if (uvArray) {
                for (int i = 0; i < vertexCount; ++i) {
                    uvArray[i].x = 0.0f;
                    uvArray[i].y = 0.0f;
                }
            }
            m_MaterialChannels[Index].m_UVs = uvArray;
        }
        m_MaterialChannels[Index].m_Flags = Flags;
    }
}

CKMaterial *RCKMesh::GetChannelMaterial(int Index) {
    // Match IDA at 0x1001d731 - uses unsigned comparison
    if (Index < 0 || Index >= m_MaterialChannels.Size())
        return nullptr;
    return m_MaterialChannels[Index].m_Material;
}

// Match IDA at 0x1001d7a2
VXBLEND_MODE RCKMesh::GetChannelSourceBlend(int Index) {
    if (Index < 0 || Index >= m_MaterialChannels.Size())
        return VXBLEND_ZERO;
    return m_MaterialChannels[Index].m_SourceBlend;
}

// Match IDA at 0x1001d816
VXBLEND_MODE RCKMesh::GetChannelDestBlend(int Index) {
    if (Index < 0 || Index >= m_MaterialChannels.Size())
        return VXBLEND_ZERO;
    return m_MaterialChannels[Index].m_DestBlend;
}

// Match IDA at 0x1001d6f9
void RCKMesh::SetChannelMaterial(int Index, CKMaterial *Mat) {
    if (Index >= 0 && Index < m_MaterialChannels.Size()) {
        m_MaterialChannels[Index].m_Material = Mat;
    }
}

// Match IDA at 0x1001d76a
void RCKMesh::SetChannelSourceBlend(int Index, VXBLEND_MODE BlendMode) {
    if (Index >= 0 && Index < m_MaterialChannels.Size()) {
        m_MaterialChannels[Index].m_SourceBlend = BlendMode;
    }
}

// Match IDA at 0x1001d7de
void RCKMesh::SetChannelDestBlend(int Index, VXBLEND_MODE BlendMode) {
    if (Index >= 0 && Index < m_MaterialChannels.Size()) {
        m_MaterialChannels[Index].m_DestBlend = BlendMode;
    }
}

CKERROR RCKMesh::Render(CKRenderContext *Dev, CK3dEntity *Mov) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    // Match IDA at 0x1001d852
    CK_RENDER_PERF_DECLARE_ENABLED(renderStats);
    CK_RENDER_PERF_DECLARE_TIMER(perfStart, renderStats);
    CK_FRAME_COST_ADD_MESH_RENDER();
    CK_RENDER_PERF_INC(renderStats, MeshRenderCalls);
    RCKRenderContext *rc = (RCKRenderContext *) Dev;
    RCK3dEntity *ent = (RCK3dEntity *) Mov;

    // Check rasterizer context
    if (!rc->m_RasterizerContext)
        return CKERR_INVALIDRENDERCONTEXT;
    CKRasterizerObservation observation(rc);

    // Compute box visibility if entity is different from current
    if (ent != rc->m_Current3dEntity) {
        // Original rasterizer ComputeBoxVisibility uses its current world matrix.
        // Visibility is informational here: callbacks and drawing still execute.
        VxRect extents;
        rc->GetCurrentExtents(extents);
        rc->ComputeBoxVisibility(GetLocalBox(), rc->GetWorldTransformationMatrix(), &extents);
        rc->AddExtents2D(extents, nullptr);
    }

    // Handle render callbacks
    if (m_RenderCallbacks) {
        // Pre-render callbacks - m_PreCallBacks is at offset 0 of CKCallbacksContainer
        // sub_1002C220 returns (End - Begin) / 12, i.e. element count
        int preCount = m_RenderCallbacks->m_PreCallBacks.Size();
        if (preCount > 0) {
            rc->m_ObjectsCallbacksTimeProfiler.Reset();

            // Iterate with 12-byte stride (sizeof VxCallBack)
            for (VxCallBack *it = m_RenderCallbacks->m_PreCallBacks.Begin();
                 it != m_RenderCallbacks->m_PreCallBacks.End(); it++) {
                CK_MESHRENDERCALLBACK callback = (CK_MESHRENDERCALLBACK) it->callback;
                void *argument = it->argument;
                CKRasterizerCallbackScope callbackScope(rc);
                callback(Dev, Mov, this, argument);
            }

            rc->m_Stats.ObjectsCallbacksTime = rc->m_ObjectsCallbacksTimeProfiler.Current()
                + rc->m_Stats.ObjectsCallbacksTime;
        }

        // Main callback or default render
        if (m_RenderCallbacks->m_Callback) {
            CKRasterizerCallbackScope callbackScope(rc);
            ((CK_MESHRENDERCALLBACK) m_RenderCallbacks->m_Callback->callback)(
                Dev, Mov, this, m_RenderCallbacks->m_Callback->argument);
        } else {
            DefaultRender(rc, ent);
        }

        // Post-render callbacks
        int postCount = m_RenderCallbacks->m_PostCallBacks.Size();
        if (postCount > 0) {
            rc->m_ObjectsCallbacksTimeProfiler.Reset();

            for (VxCallBack *it = m_RenderCallbacks->m_PostCallBacks.Begin();
                 it != m_RenderCallbacks->m_PostCallBacks.End(); it++) {
                CK_MESHRENDERCALLBACK callback = (CK_MESHRENDERCALLBACK) it->callback;
                void *argument = it->argument;
                CKRasterizerCallbackScope callbackScope(rc);
                callback(Dev, Mov, this, argument);
            }

            rc->m_Stats.ObjectsCallbacksTime = rc->m_ObjectsCallbacksTimeProfiler.Current() + rc->m_Stats.ObjectsCallbacksTime;
        }
    } else {
        DefaultRender(rc, ent);
    }

    CK_RENDER_PERF_ADD(renderStats, MeshRenderUs, CKRenderPerfElapsedUs(perfStart));
    return 0;
}

float *RCKMesh::GetVertexWeightsPtr() {
    return m_VertexWeights ? m_VertexWeights->Begin() : nullptr;
}

void RCKMesh::LoadVertices(CKStateChunk *chunk) {
    CKDWORD loadFlags = 0;
    const int result = ILoadVertices(chunk, &loadFlags);
    if (result)
        Load(chunk, nullptr);
}

/**
 * CreatePM - Create Progressive Mesh data
 *
 * Based on IDA decompilation at 0x10024777 (3748 bytes)
 *
 * This function implements a progressive mesh algorithm that reorders vertices
 * by importance for LOD (Level of Detail) rendering. The algorithm:
 * 1. Builds vertex/face connectivity using PMVertexEx and PMFace structures
 * 2. Computes edge collapse costs based on geometric error (distance * normal preservation)
 * 3. Uses a min-heap to extract vertices in order of increasing collapse cost
 * 4. Records the collapse order for progressive reconstruction
 * 5. Reorders mesh vertices so less important vertices come last
 * 6. Updates face indices, material channel UVs, skins, and morph controllers
 */

// Helper: Calculate edge collapse cost between two vertices
// Based on IDA at sub_100238F3
static float CalculateEdgeCollapseCost(PMVertexEx *v1, PMVertexEx *v2) {
    // Distance between vertices
    const float dx = v2->position.x - v1->position.x;
    const float dy = v2->position.y - v1->position.y;
    const float dz = v2->position.z - v1->position.z;
    const float distance = sqrtf(dx * dx + dy * dy + dz * dz);

    // Build list of faces that contain both v1 and v2
    XArray<PMFace *> sharedFaces;
    sharedFaces.Reserve(v1->faces.Size());
    for (PMFace **fit = v1->faces.Begin(); fit != v1->faces.End(); ++fit) {
        PMFace *f = *fit;
        if (f && f->ContainsVertex(v2)) {
            sharedFaces.PushBack(f);
        }
    }

    // Curvature factor
    float curvature = 0.001f;
    for (PMFace **fit = v1->faces.Begin(); fit != v1->faces.End(); ++fit) {
        PMFace *f = *fit;
        if (!f)
            continue;

        float minCurv = 1.0f;
        for (PMFace **sfit = sharedFaces.Begin(); sfit != sharedFaces.End(); ++sfit) {
            PMFace *sf = *sfit;
            if (!sf)
                continue;

            const float dot = f->normal.x * sf->normal.x + f->normal.y * sf->normal.y + f->normal.z * sf->normal.z;
            const float value = (1.002f - dot) * 0.5f;
            if (value < minCurv)
                minCurv = value;
        }

        if (minCurv > curvature)
            curvature = minCurv;
    }

    // Boundary detection: if any neighbor shares only one face with v1, force curvature=1.0
    for (PMVertexEx **nit = v1->neighbors.Begin(); nit != v1->neighbors.End(); ++nit) {
        PMVertexEx *n = *nit;
        if (!n)
            continue;
        int shared = 0;
        for (PMFace **fit = v1->faces.Begin(); fit != v1->faces.End(); ++fit) {
            PMFace *f = *fit;
            if (f && f->ContainsVertex(n))
                ++shared;
        }
        if (shared == 1) {
            curvature = 1.0f;
            break;
        }
    }

    return distance * curvature;
}

// Helper: Calculate minimum collapse cost for a vertex
// Based on IDA at sub_10023AB6
static void CalculateMinCollapseCost(PMVertexEx *v) {
    if (v->neighbors.Size() == 0) {
        v->collapseTarget = nullptr;
        v->collapseCost = -0.01f;
        return;
    }

    v->collapseCost = 1000000.0f;
    v->collapseTarget = nullptr;

    for (PMVertexEx **nit = v->neighbors.Begin(); nit != v->neighbors.End(); ++nit) {
        PMVertexEx *neighbor = *nit;
        if (!neighbor)
            continue;

        const float cost = CalculateEdgeCollapseCost(v, neighbor);
        if (!v->collapseTarget || cost < v->collapseCost) {
            v->collapseTarget = neighbor;
            v->collapseCost = cost;
        }
    }
}

static void RemoveFaceFromVertex(PMVertexEx *v, PMFace *f) {
    if (!v || !f)
        return;
    for (int i = 0; i < v->faces.Size(); ++i) {
        if (v->faces[i] == f) {
            v->faces.RemoveAt(i);
            return;
        }
    }
}

// IDA: sub_100237B5 (replace old vertex by new vertex in a face, update adjacency, recompute normal)
static void ProgressiveMeshReplaceVertexInFace(PMFace *face, PMVertexEx *oldV, PMVertexEx *newV) {
    if (!face || !oldV || !newV)
        return;

    face->ReplaceVertex(oldV, newV);
}

// IDA: sub_10023BE7 (collapse vertex oldV to targetV; if targetV==nullptr just delete oldV)
static void ProgressiveMeshCollapseVertex(PMEdgeCollapseData *pmData, PMVertexEx *oldV, PMVertexEx *targetV) {
    if (!pmData || !oldV)
        return;

    if (!targetV) {
        pmData->RemoveVertex(oldV);
        return;
    }

    XArray<PMVertexEx *> affected;
    affected.Reserve(oldV->neighbors.Size());
    for (PMVertexEx **it = oldV->neighbors.Begin(); it != oldV->neighbors.End(); ++it) {
        affected.PushBack(*it);
    }

    // Remove degenerate faces (those containing targetV)
    for (int i = oldV->faces.Size() - 1; i >= 0; --i) {
        PMFace *f = oldV->faces[i];
        if (f && f->ContainsVertex(targetV)) {
            pmData->DeleteFace(f);
        }
    }

    // Replace oldV by targetV in remaining faces
    for (int i = oldV->faces.Size() - 1; i >= 0; --i) {
        PMFace *f = oldV->faces[i];
        if (f)
            ProgressiveMeshReplaceVertexInFace(f, oldV, targetV);
    }

    pmData->RemoveVertex(oldV);

    // Recompute costs & update heap for affected vertices
    for (PMVertexEx **it = affected.Begin(); it != affected.End(); ++it) {
        PMVertexEx *v = *it;
        if (!v)
            continue;
        CalculateMinCollapseCost(v);
        if (v->heapIndex >= 0) {
            pmData->HeapifyUp(v->heapIndex);
            pmData->HeapifyDown(v->heapIndex);
        }
    }
}

// IDA: sub_10023E13 + CompareFunction for face ordering
static int ProgressiveMeshRemapIndexWhileGE(const CKProgressiveMesh *pm, int idx, int threshold) {
    if (!pm)
        return 0;
    if (threshold <= 0)
        return 0;
    while (idx >= threshold) {
        idx = (int) pm->m_Data[idx];
    }
    return idx;
}

static int ProgressiveMeshFaceDegeneracySteps(const CKProgressiveMesh *pm, CKWORD i0, CKWORD i1, CKWORD i2) {
    if (!pm)
        return 0;
    int count = 0;
    int v = pm->m_VertexCount;
    int a = (int) i0;
    int b = (int) i1;
    int c = (int) i2;
    while (a != b && a != c && b != c) {
        if (a >= --v)
            a = ProgressiveMeshRemapIndexWhileGE(pm, a, v);
        if (b >= v)
            b = ProgressiveMeshRemapIndexWhileGE(pm, b, v);
        if (c >= v)
            c = ProgressiveMeshRemapIndexWhileGE(pm, c, v);
        ++count;
    }
    return count;
}

static int ProgressiveMeshCompareFaces(const CKProgressiveMesh *pm, const CKWORD *aIdx, const CKWORD *bIdx) {
    const int aSteps = ProgressiveMeshFaceDegeneracySteps(pm, aIdx[0], aIdx[1], aIdx[2]);
    const int bSteps = ProgressiveMeshFaceDegeneracySteps(pm, bIdx[0], bIdx[1], bIdx[2]);
    return bSteps - aSteps;
}

// IDA: global dword_10090CBC + CompareFunction (0x10023E4B) used by sub_1002404E.
static const CKProgressiveMesh *g_ProgressiveMeshCompareContext = nullptr;

struct ProgressiveMeshFaceSortEntry {
    CKWORD idx[3];
    CKFace face;
};

static int ProgressiveMeshCompareFunctionWrapper(const void *lhs, const void *rhs) {
    const auto *a = static_cast<const ProgressiveMeshFaceSortEntry *>(lhs);
    const auto *b = static_cast<const ProgressiveMeshFaceSortEntry *>(rhs);
    return ProgressiveMeshCompareFaces(g_ProgressiveMeshCompareContext, a->idx, b->idx);
}

CKERROR RCKMesh::CreatePM() {
    // Match IDA at 0x100247a6: Check for PATCHMESH
    if (CKIsChildClassOf(this, CKCID_PATCHMESH))
        return CKERR_INVALIDPARAMETER;

    // Match IDA at 0x100247c0: Check if already has PM
    if (m_ProgressiveMesh)
        return CKERR_INVALIDPARAMETER;

    // Match IDA at 0x100247df: Consolidate geometry first
    // Freshly authored geometry may not have cached face normals yet.
    BuildFaceNormals();
    Consolidate();

    int vertexCount = GetVertexCount();
    int faceCount = GetFaceCount();
    XArray<float> originalWeights;
    if (m_VertexWeights) {
        originalWeights.Resize(vertexCount);
        for (int i = 0; i < vertexCount; ++i)
            originalWeights[i] = GetVertexWeight(i);
    }

    // Match IDA at 0x100247ef: Create CKProgressiveMesh (44 bytes)
    // Constructor sets m_VertexCount = -1, m_MorphEnabled = 0, m_MorphStep = 0
    m_ProgressiveMesh = new CKProgressiveMesh();

    // Match IDA at 0x10024863: Add pre-render callback
    AddPreRenderCallBack((CK_MESHRENDERCALLBACK) ProgressiveMeshPreRenderCallback, this, FALSE);

    // Match IDA at 0x10024873: Create PMEdgeCollapseData (36 bytes)
    PMEdgeCollapseData *pmData = new PMEdgeCollapseData();
    m_ProgressiveMesh->m_EdgeCollapseStruct = pmData;

    // Match IDA at 0x100248fb-0x10024911: Reserve vertex array
    pmData->vertices.Reserve(vertexCount);

    // Match IDA at 0x10024916-0x100249d1: Create PMVertexEx for each mesh vertex
    for (int i = 0; i < vertexCount; i++) {
        VxVector pos;
        GetVertexPosition(i, &pos);

        PMVertexEx *v = new PMVertexEx(pos, i);
        v->arrayIndex = pmData->vertices.Size();
        pmData->vertices.PushBack(v);
    }

    // Match IDA at 0x100249e9-0x10024a02: Reserve face array
    pmData->faces.Reserve(faceCount);

    // Match IDA at 0x10024a07-0x10024b90: Create PMFace for each mesh face
    for (int i = 0; i < faceCount; i++) {
        int v0, v1, v2;
        GetFaceVertexIndex(i, v0, v1, v2);

        // Get face normal (returns const VxVector&)
        const VxVector &normal = GetFaceNormal(i);

        // Get face material (optional)
        CKMaterial *mat = GetFaceMaterial(i);

        // Create face with vertices from vertex array
        PMFace *f = new PMFace(
            pmData->vertices[v0],
            pmData->vertices[v1],
            pmData->vertices[v2],
            normal,
            mat
        );
        f->arrayIndex = pmData->faces.Size();
        pmData->faces.PushBack(f);


    }

    // Match IDA at 0x10024ba6: Calculate initial collapse costs for all vertices
    // and add them to the min-heap (sub_10023B7F)
    for (int i = 0; i < vertexCount; i++) {
        PMVertexEx *v = pmData->vertices[i];
        CalculateMinCollapseCost(v);
        pmData->AddToHeap(v);
    }

    // Match IDA at 0x10024bb0-0x10024bd1: Create collapse order tracking array
    XArray<int> collapseOrder; // Maps original vertex index -> new reordered position
    collapseOrder.Resize(vertexCount);

    // Match IDA at 0x10024bfa: Resize parent vertex array
    m_ProgressiveMesh->m_Data.Resize(vertexCount);

    // Match IDA at 0x10024c15-0x10024cc8: Main edge collapse loop
    while (pmData->vertices.Size() > 0) {
        PMVertexEx *v = pmData->PopMinFromHeap();
        if (!v)
            break;

        const int newPosition = pmData->vertices.Size() - 1;
        collapseOrder[v->originalIndex] = newPosition;

        int parentOrigIndex = -1;
        if (v->collapseTarget)
            parentOrigIndex = v->collapseTarget->originalIndex;

        m_ProgressiveMesh->m_Data[pmData->vertices.Size() - 1] = (CKDWORD) parentOrigIndex;
        ProgressiveMeshCollapseVertex(pmData, v, v->collapseTarget);
    }

    // Match IDA at 0x10024cd2-0x10024d6f: Remap parent indices through collapse order
    for (int i = 0; i < vertexCount; i++) {
        int parentOrigIndex = (int) m_ProgressiveMesh->m_Data[i];
        if (parentOrigIndex == -1) {
            m_ProgressiveMesh->m_Data[i] = 0;
        } else {
            m_ProgressiveMesh->m_Data[i] = (CKDWORD) collapseOrder[parentOrigIndex];
        }
    }

    // Match IDA at 0x10024d8a-0x10024ebc: Save original vertex data
    XArray<VxVertex> originalVertices;
    originalVertices.Resize(vertexCount);
    XArray<CKDWORD> originalColors;
    originalColors.Resize(vertexCount * 2); // Color + Specular

    for (int i = 0; i < vertexCount; i++) {
        GetVertexPosition(i, (VxVector *) &originalVertices[i]);
        GetVertexNormal(i, &originalVertices[i].m_Normal);
        GetVertexTextureCoordinates(i, &originalVertices[i].m_UV.x, &originalVertices[i].m_UV.y, -1);
        originalColors[i * 2] = GetVertexColor(i);
        originalColors[i * 2 + 1] = GetVertexSpecularColor(i);
    }

    // Match IDA at 0x10024ebc-0x10024fbb: Reorder vertices according to collapse order
    for (int i = 0; i < vertexCount; i++) {
        int newPos = collapseOrder[i];
        SetVertexPosition(newPos, (VxVector *) &originalVertices[i]);
        SetVertexNormal(newPos, &originalVertices[i].m_Normal);
        SetVertexTextureCoordinates(newPos, originalVertices[i].m_UV.x, originalVertices[i].m_UV.y, -1);
        SetVertexColor(newPos, originalColors[i * 2]);
        SetVertexSpecularColor(newPos, originalColors[i * 2 + 1]);
    }

    // Explicit weights and authored lines belong to the same permutation as
    // positions, colors and UVs. Native omitted these two streams.
    if (m_VertexWeights) {
        m_VertexWeights->Resize(vertexCount);
        for (int i = 0; i < vertexCount; ++i)
            (*m_VertexWeights)[collapseOrder[i]] = originalWeights[i];
    }
    for (int i = 0; i < m_LineIndices.Size(); ++i)
        m_LineIndices[i] = static_cast<CKWORD>(collapseOrder[m_LineIndices[i]]);

    // Match IDA at 0x10024fda-0x1002505a: Update face vertex indices
    int finalFaceCount = GetFaceCount();
    for (int f = 0; f < finalFaceCount; f++) {
        int v0, v1, v2;
        GetFaceVertexIndex(f, v0, v1, v2);
        SetFaceVertexIndex(f, collapseOrder[v0], collapseOrder[v1], collapseOrder[v2]);
    }

    // Match IDA at 0x10025074: Set initial vertices rendered
    SetVerticesRendered(vertexCount);

    // Match IDA at 0x1002508d: Store vertex count in PM structure
    m_ProgressiveMesh->m_VertexCount = vertexCount;

    // Match IDA at 0x1002508d: sub_1002404E(this->m_ProgressiveMesh, this)
    // Sort faces using CompareFunction (0x10023E4B) with a global PM context (dword_10090CBC).
    {
        XArray<ProgressiveMeshFaceSortEntry> tmp;
        tmp.Resize(finalFaceCount);

        for (int i = 0; i < finalFaceCount; ++i) {
            int a = 0, b = 0, c = 0;
            GetFaceVertexIndex(i, a, b, c);
            tmp[i].idx[0] = (CKWORD) a;
            tmp[i].idx[1] = (CKWORD) b;
            tmp[i].idx[2] = (CKWORD) c;
            tmp[i].face = m_Faces[i];
        }

        g_ProgressiveMeshCompareContext = m_ProgressiveMesh;
        ::qsort(tmp.Begin(), tmp.Size(), sizeof(ProgressiveMeshFaceSortEntry), ProgressiveMeshCompareFunctionWrapper);
        g_ProgressiveMeshCompareContext = nullptr;

        for (int i = 0; i < finalFaceCount; ++i) {
            SetFaceVertexIndex(i, tmp[i].idx[0], tmp[i].idx[1], tmp[i].idx[2]);
            m_Faces[i] = tmp[i].face;
        }

        CreateRenderGroups();
    }

    // Match IDA at 0x10025092-0x10025200: Remap material channel UVs (allocate new array, copy, delete old)
    for (int c = 0; c < m_MaterialChannels.Size(); ++c) {
        VxMaterialChannel &ch = m_MaterialChannels[c];
        if (!ch.m_UVs)
            continue;

        Vx2DVector *newUV = new Vx2DVector[vertexCount];
        for (int j = 0; j < vertexCount; ++j) {
            const int mapped = collapseOrder[j];
            newUV[mapped] = ch.m_UVs[j];
        }

        delete[] ch.m_UVs;
        ch.m_UVs = newUV;
    }

    // Match IDA at 0x10025219-0x100252aa: Update skins for CK3dEntity that currently uses this mesh
    {
        const XObjectPointerArray &ents = m_Context->GetObjectListByType(CKCID_3DENTITY, TRUE);
        for (CKObject *const *it = ents.Begin(); it != ents.End(); ++it) {
            CK3dEntity *ent = (CK3dEntity *) *it;
            if (!ent)
                continue;
            if (ent->GetCurrentMesh() != this)
                continue;
            CKSkin *skin = ent->GetSkin();
            if (skin)
                skin->RemapVertices(collapseOrder);
        }
    }

    XArray<int> sources;
    sources.Resize(vertexCount);
    for (int i = 0; i < vertexCount; ++i)
        sources[collapseOrder[i]] = i;
    MeshRemapMorphVertices(m_Context, this, sources, vertexCount);

    return CK_OK;
}

CKBOOL RCKMesh::IsPM() {
    return m_ProgressiveMesh != nullptr;
}

//--------------------------------------------
// DefaultRender - Main mesh rendering function
//--------------------------------------------
int RCKMesh::DefaultRender(RCKRenderContext *rc, RCK3dEntity *ent) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    CKMeshContextScope contextScope(rc);
    CKMeshRenderScope renderScope(this, m_ActiveTextureChannels, m_MaterialChannels, m_DrawFlags);
    int renderResult = 1;
    XArray<CKMaterialGroup *> completedGroups;
    CKBOOL groupFailed = FALSE;
    CK_RENDER_PERF_DECLARE_ENABLED(renderStats);
    CK_RENDER_PERF_DECLARE_TIMER(perfStart, renderStats);
    CK_FRAME_COST_ADD_MESH_DEFAULT();
    CK_RENDER_PERF_INC(renderStats, MeshDefaultCalls);
    CKRasterizerContext *rstContext = rc->m_RasterizerContext;

    const int vertexCount = m_Vertices.Size();
    if (vertexCount <= 0)
        return 0;

    const int faceCount = m_Faces.Size();
    const int lineCount = GetLineCount();
    if (!faceCount && !lineCount)
        return 0;

    CKDWORD zbufOnly = 0;
    CKDWORD stencilOnly = 0;
    CKBOOL renderChannels = (m_MaterialChannels.Size() > 0) && ((m_Flags & VXMESH_RENDERCHANNELS) != 0);
    if (renderChannels) {
        CK_RENDER_PERF_INC(renderStats, RenderChannelMeshes);
    }

    RestoreSceneSpecularState(rc);

    m_DrawFlags = CKRST_DP_DOCLIP;

    if (ent) {
        zbufOnly = ent->m_MoveableFlags & VX_MOVEABLE_ZBUFONLY;
        stencilOnly = ent->m_MoveableFlags & VX_MOVEABLE_STENCILONLY;
        renderChannels = ((ent->m_MoveableFlags & VX_MOVEABLE_RENDERCHANNELS) != 0) && renderChannels;
    }

    const int renderVertexCount = m_ProgressiveMesh ? m_ProgressiveMesh->m_Reserved : vertexCount;
    VxVertex *renderVertices = m_Vertices.Begin();
    if (m_ProgressiveMesh && m_ProgressiveMesh->m_MorphEnabled) {
        if (!renderScope.IsNested())
            m_Valid = 0;
        renderVertices = reinterpret_cast<VxVertex *>(m_ProgressiveMesh->m_EdgeCollapseData.Begin());
    }

    // Setup VxDrawPrimitiveData (matches IDA setup; strides are based on SDK structs)
    VxDrawPrimitiveData dpData;
    memset(&dpData, 0, sizeof(dpData));

    dpData.VertexCount = renderVertexCount;
    dpData.PositionStride = sizeof(VxVertex);
    dpData.NormalStride = sizeof(VxVertex);
    dpData.TexCoordStride = sizeof(VxVertex);
    dpData.ColorStride = sizeof(VxColors);
    dpData.SpecularColorStride = sizeof(VxColors);

    if (m_Vertices.Size() > 0) {
        dpData.PositionPtr = &renderVertices[0].m_Position;
        dpData.NormalPtr = &renderVertices[0].m_Normal;
        dpData.TexCoordPtr = &renderVertices[0].m_UV;
    }

    dpData.ColorPtr = (m_VertexColors.Size() > 0) ? (void *) &m_VertexColors[0].Color : nullptr;
    dpData.SpecularColorPtr = (m_VertexColors.Size() > 0) ? (void *) &m_VertexColors[0].Specular : nullptr;

    m_ActiveTextureChannels.Clear();

    rc->m_Stats.NbObjectDrawn++;
    rc->m_Stats.NbVerticesProcessed += dpData.VertexCount;

    XArray<CKWORD> pmFaceIndices;
    CKWORD *drawFaceIndices = m_FaceVertexIndices.Begin();
    int drawFaceIndexCount = m_FaceVertexIndices.Size();
    if (m_ProgressiveMesh) {
        for (int f = 0; f < faceCount; ++f) {
            CKWORD vertices[3];
            for (int v = 0; v < 3; ++v)
                vertices[v] = static_cast<CKWORD>(PMGetParentVertexEx(
                    m_ProgressiveMesh, m_FaceVertexIndices[3 * f + v], renderVertexCount));
            if (vertices[0] == vertices[1] || vertices[1] == vertices[2] || vertices[2] == vertices[0])
                continue;
            for (int v = 0; v < 3; ++v)
                pmFaceIndices.PushBack(vertices[v]);
        }
        drawFaceIndices = pmFaceIndices.Begin();
        drawFaceIndexCount = pmFaceIndices.Size();
    }

    CKBOOL hasEffectMaterial = FALSE;
    CKBOOL groupLocalChannels = FALSE;
    int commonEffectStagePrefix = -1;
    RCKMaterial *firstMat = nullptr;

    if (faceCount) {
        // Wrap mode (matches IDA)
        const CKDWORD wrapMode = TextureWrapModeFromMeshFlags(m_Flags);
        rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_WRAP0, wrapMode);

        // Ensure optimized render groups exist (VXMESH_OPTIMIZED)
        if (!(m_Flags & VXMESH_OPTIMIZED))
            CreateRenderGroups();

        // Per-face channel mask remap
        m_FaceChannelMask = (CKWORD) m_FaceChannelMask;
        if (m_FaceChannelMask)
            UpdateChannelIndices();

        // Native checks effect flags here: an effect may own additional stages.
        for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (group && group->m_HasValidPrimitives && group->m_Material) {
                firstMat = group->m_Material;
                if (group->m_Material->GetEffect() != VXEFFECT_NONE) {
                    hasEffectMaterial = TRUE;
                    break;
                }
            }
        }

        // A provider can be selected globally only when all rendered groups
        // reserve the same stage prefix. Mixed footprints need per-group planning.
        commonEffectStagePrefix = CKMeshEffectStagePrefix(firstMat);
        for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (group && group->m_HasValidPrimitives &&
                CKMeshEffectStagePrefix(group->m_Material) != commonEffectStagePrefix) {
                commonEffectStagePrefix = -1;
                break;
            }
        }

        int providerCount = 0;
        for (int c = 0; c < m_MaterialChannels.Size(); ++c) {
            if (m_MaterialChannels[c].m_Material &&
                (m_MaterialChannels[c].m_Flags & VXCHANNEL_ACTIVE))
                ++providerCount;
        }
        groupLocalChannels = commonEffectStagePrefix < 0 ||
            providerCount < commonEffectStagePrefix;

        // Z-buffer only rendering mode
        if (zbufOnly) {
            dpData.Flags = m_DrawFlags | CKRST_DP_TRANSFORM;
            CKRasterizerContext *rst = rc->m_RasterizerContext;
            CKRenderContextStateGuard ffpState(rst);

            rst->SetRenderState(VXRENDERSTATE_LIGHTING, FALSE);
            rst->SetRenderState(VXRENDERSTATE_ALPHABLENDENABLE, FALSE);
            rst->SetRenderState(VXRENDERSTATE_ALPHATESTENABLE, FALSE);
            rst->SetRenderState(VXRENDERSTATE_ZENABLE, TRUE);
            rst->SetRenderState(VXRENDERSTATE_ZWRITEENABLE, TRUE);
            rst->SetRenderState(VXRENDERSTATE_ZFUNC, VXCMP_LESSEQUAL);
            rst->SetRenderState(VXRENDERSTATE_STENCILENABLE, FALSE);
            rst->SetRenderState(VXRENDERSTATE_COLORWRITEENABLE, 0);

            rc->m_RasterizerContext->SetViewport(&rc->m_ViewportData);
            CKMeshSetDrawAnnotation(rc, (CKSTRING)"ZBUF",
                                    ent, this, firstMat, -1, 0,
                                    VX_TRIANGLELIST,
                                    (CKDWORD)drawFaceIndexCount,
                                    (CKDWORD)dpData.VertexCount);
            if (rc->m_DrawAnnotationState) {
                rc->ApplyDrawAnnotation(VX_TRIANGLELIST,
                    (CKDWORD)drawFaceIndexCount,
                    (CKDWORD)dpData.VertexCount);
            }
            rc->m_RasterizerContext->DrawPrimitive(VX_TRIANGLELIST,
                drawFaceIndices, drawFaceIndexCount, &dpData);
        } else if (stencilOnly) {
            // Stencil only rendering mode
            dpData.Flags = m_DrawFlags | CKRST_DP_TRANSFORM;
            CKRasterizerContext *rst = rc->m_RasterizerContext;
            CKRenderContextStateGuard ffpState(rst);

            rst->SetRenderState(VXRENDERSTATE_LIGHTING, FALSE);
            rst->SetRenderState(VXRENDERSTATE_ALPHABLENDENABLE, FALSE);
            rst->SetRenderState(VXRENDERSTATE_ALPHATESTENABLE, FALSE);
            rst->SetRenderState(VXRENDERSTATE_ZENABLE, TRUE);
            rst->SetRenderState(VXRENDERSTATE_ZWRITEENABLE, FALSE);
            rst->SetRenderState(VXRENDERSTATE_ZFUNC, VXCMP_LESSEQUAL);
            rst->SetRenderState(VXRENDERSTATE_STENCILENABLE, TRUE);
            rst->SetRenderState(VXRENDERSTATE_STENCILFUNC, VXCMP_ALWAYS);
            rst->SetRenderState(VXRENDERSTATE_STENCILFAIL, VXSTENCILOP_KEEP);
            rst->SetRenderState(VXRENDERSTATE_STENCILZFAIL, VXSTENCILOP_KEEP);
            rst->SetRenderState(VXRENDERSTATE_STENCILPASS, VXSTENCILOP_REPLACE);
            rst->SetRenderState(VXRENDERSTATE_STENCILREF, 1);
            rst->SetRenderState(VXRENDERSTATE_STENCILMASK, 0xFF);
            rst->SetRenderState(VXRENDERSTATE_STENCILWRITEMASK, 0xFF);
            rst->SetRenderState(VXRENDERSTATE_COLORWRITEENABLE, 0);

            rc->m_RasterizerContext->SetViewport(&rc->m_ViewportData);
            CKMeshSetDrawAnnotation(rc, (CKSTRING)"STENCIL",
                                    ent, this, firstMat, -1, 0,
                                    VX_TRIANGLELIST,
                                    (CKDWORD)drawFaceIndexCount,
                                    (CKDWORD)dpData.VertexCount);
            if (rc->m_DrawAnnotationState) {
                rc->ApplyDrawAnnotation(VX_TRIANGLELIST,
                    (CKDWORD)drawFaceIndexCount,
                    (CKDWORD)dpData.VertexCount);
            }
            rc->m_RasterizerContext->DrawPrimitive(VX_TRIANGLELIST,
                drawFaceIndices, drawFaceIndexCount, &dpData);

            // Match original: stencil-only disables channel passes.
            renderChannels = FALSE;
        } else {
            // Attempt mono-pass multitexturing selection (IDA behavior): mark channels rendered in mono-pass with VXCHANNEL_MONO,
            // and mark the last channel to be rendered in multi-pass with VXCHANNEL_LAST.
            for (int c = 0; c < m_MaterialChannels.Size(); ++c) {
                m_MaterialChannels[c].m_Flags &= ~(VXCHANNEL_MONO | VXCHANNEL_LAST);
            }

            VxMaterialChannel *lastMultiPass = nullptr;
            CKBOOL needsMultiPass = FALSE;

            if (renderChannels && rstContext && !groupLocalChannels) {
                VxDriverDescEx *driverDesc =
                    rc->m_RenderManager->GetDriverDescription(rc->m_DriverIndex);
                int textureStages = driverDesc
                    ? (int)driverDesc->Caps3D.MaxNumberTextureStage
                    : 1;
                if (driverDesc && driverDesc->Caps3D.MaxNumberBlendStage > 0 &&
                    driverDesc->Caps3D.MaxNumberBlendStage < (CKDWORD)textureStages)
                    textureStages = (int)driverDesc->Caps3D.MaxNumberBlendStage;
                int maxAdditionalStages = textureStages - 1;
                if (maxAdditionalStages > CKRST_MAX_TEXTURE_STAGES - 1)
                    maxAdditionalStages = CKRST_MAX_TEXTURE_STAGES - 1;
                if (maxAdditionalStages < 0)
                    maxAdditionalStages = 0;

                int usedStages = 0;

                if (firstMat)
                    firstMat->SetAsCurrent((CKRenderContext *) rc, (m_Flags & VXMESH_PRELITMODE) == 0, 0);

                for (int c = 0; c < m_MaterialChannels.Size(); ++c) {
                    VxMaterialChannel &channel = m_MaterialChannels[c];
                    if (!channel.m_Material)
                        continue;
                    if ((channel.m_Flags & VXCHANNEL_ACTIVE) == 0)
                        continue;

                    const int effectStagePrefix = commonEffectStagePrefix;
                    if (effectStagePrefix > usedStages) {
                        // Existing extra-effect textures consume these physical
                        // stages. Preserve their corresponding channel UV streams.
                        channel.m_Flags |= VXCHANNEL_MONO;
                        ++usedStages;
                        const int slot = m_ActiveTextureChannels.Size();
                        dpData.TexCoordPtrs[slot] = (channel.m_Flags & VXCHANNEL_SAMEUV)
                            ? dpData.TexCoordPtr : channel.m_UVs;
                        dpData.TexCoordStrides[slot] = (channel.m_Flags & VXCHANNEL_SAMEUV)
                            ? dpData.TexCoordStride : sizeof(Vx2DVector);
                        m_ActiveTextureChannels.PushBack(c);
                        continue;
                    }
                    if (usedStages >= maxAdditionalStages) {
                        lastMultiPass = &channel;
                        needsMultiPass = TRUE;
                        continue;
                    }
                    if (!CKMeshChannelEffectCanFold(channel.m_Material)) {
                        needsMultiPass = TRUE;
                        lastMultiPass = &channel;
                        usedStages = maxAdditionalStages;
                        continue;
                    }
                    if (channel.m_FaceIndices || !channel.m_Material->GetTexture(0)) {
                        needsMultiPass = TRUE;
                        lastMultiPass = &channel;
                        usedStages = maxAdditionalStages;
                        continue;
                    }

                    const bool allowedBlend =
                        (channel.m_SourceBlend == VXBLEND_ZERO && channel.m_DestBlend == VXBLEND_SRCCOLOR) ||
                        (channel.m_SourceBlend == VXBLEND_DESTCOLOR && channel.m_DestBlend == VXBLEND_ZERO);

                    if ((m_Flags & VXMESH_PRELITMODE) != 0 || (channel.m_Flags & VXCHANNEL_NOTLIT) != 0 || !allowedBlend) {
                        needsMultiPass = TRUE;
                        lastMultiPass = &channel;
                        usedStages = maxAdditionalStages;
                        continue;
                    }

                    const CKDWORD stageBlend = STAGEBLEND(channel.m_SourceBlend, channel.m_DestBlend);
                    if (!CKMeshMonoPassStageBlend(stageBlend)) {
                        needsMultiPass = TRUE;
                        lastMultiPass = &channel;
                        usedStages = maxAdditionalStages;
                        continue;
                    }

                    // A blend being representable in theory is insufficient:
                    // the current rasterizer must acknowledge the stage operation.
                    if (!rstContext->SetTextureStageState(usedStages + 1,
                            CKRST_TSS_STAGEBLEND, stageBlend)) {
                        needsMultiPass = TRUE;
                        lastMultiPass = &channel;
                        usedStages = maxAdditionalStages;
                        continue;
                    }

                    channel.m_Flags |= VXCHANNEL_MONO;
                    ++usedStages;

                    const int texCoordIndex = (int) m_ActiveTextureChannels.Size() + 1;

                    const int slot = (int) m_ActiveTextureChannels.Size();
                    if (slot < 7) {
                        dpData.TexCoordPtrs[slot] = (channel.m_Flags & VXCHANNEL_SAMEUV)
                            ? dpData.TexCoordPtr : channel.m_UVs;
                        dpData.TexCoordStrides[slot] = (channel.m_Flags & VXCHANNEL_SAMEUV)
                            ? dpData.TexCoordStride : sizeof(Vx2DVector);
                    }

                    m_ActiveTextureChannels.PushBack(c);
                }

                if (lastMultiPass)
                    lastMultiPass->m_Flags |= VXCHANNEL_LAST;

                renderChannels = needsMultiPass;
            }
            if (groupLocalChannels)
                renderChannels = FALSE;

            if (!groupLocalChannels && !hasEffectMaterial && m_ActiveTextureChannels.Size() == 0) {
                rc->DisableTextureStagesFrom(1);
                rc->m_RasterizerContext->SetTextureStageState(1, CKRST_TSS_OP, CKRST_TOP_DISABLE);
                rc->m_RasterizerContext->SetTextureStageState(1, CKRST_TSS_AOP, CKRST_TOP_DISABLE);
            }

            // Setup draw flags
            dpData.Flags = (CKRST_DP_STAGE(m_ActiveTextureChannels.Size()) | (m_DrawFlags | CKRST_DP_TRANSFORM));

            // Vertex color (prelit) vs lighting
            if ((m_Flags & VXMESH_PRELITMODE) != 0) {
                dpData.Flags |= CKRST_DP_DIFFUSE | CKRST_DP_SPECULAR;
                rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, FALSE);
            } else {
                dpData.Flags |= CKRST_DP_LIGHT;
                rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, TRUE);
            }

            // Check HW vertex buffer
            VxDrawPrimitiveData *dp = &dpData;
            const CKDWORD meshGeometryChangedFlags =
                VXMESH_UV_CHANGED |
                VXMESH_NORMAL_CHANGED |
                VXMESH_COLOR_CHANGED |
                VXMESH_POS_CHANGED;
            if (!renderScope.IsNested() && (m_Flags & meshGeometryChangedFlags) != 0)
                rc->m_RenderManager->MeshVerticesChanged(this);
            if (!renderScope.IsNested())
                m_Valid++;
            const CKBOOL canUseVertexBuffers = rstContext != nullptr && !groupLocalChannels &&
                !renderScope.IsNested();
            if (groupLocalChannels && !renderScope.IsNested())
                InvalidateHardwareBuffers();
            if (m_Valid > 3 && canUseVertexBuffers) {
                CK_RENDER_PERF_INC(renderStats, VertexBufferChecks);
                const CKBOOL hardwareReady =
                    CheckHWVertexBuffer(rc, rstContext, dp);
                rc->m_RenderManager->StoreMeshBuffers(this);
                if (hardwareReady) {
                    dp = nullptr; // Use HW vertex buffer instead
                    m_VertexBufferReady = 1;
                    CK_RENDER_PERF_INC(renderStats, VertexBufferReady);
                }
            } else if (!renderScope.IsNested()) {
                m_VertexBufferReady = 0;
            }

            // Render non-transparent material groups first
            for (int i = 0; i < m_MaterialGroups.Size(); i++) {
                CKMaterialGroup *group = m_MaterialGroups[i];
                if (!group || !group->m_HasValidPrimitives)
                    continue;

                if (group && group->m_RemapData && dp) {
                    CKVBuffer *vb = GetVBuffer(group);
                    if (vb)
                        vb->Update(this, 0);
                }

                if (group && (!group->m_Material || !group->m_Material->IsAlphaTransparent())) {
                    int groupResult;
                    if (dp) {
                        VxDrawPrimitiveData groupDp = *dp;
                        groupResult = RenderGroupWithChannels(rc, group, ent, &groupDp, groupLocalChannels);
                    } else {
                        groupResult = RenderGroupWithChannels(rc, group, ent, nullptr, FALSE);
                    }
                    if (groupResult)
                        completedGroups.PushBack(group);
                    else {
                        renderResult = 0;
                        groupFailed = TRUE;
                    }
                }
            }

            // Render transparent material groups (starting from second element)
            for (int i = 1; i < m_MaterialGroups.Size(); i++) {
                CKMaterialGroup *group = m_MaterialGroups[i];
                if (!group || !group->m_HasValidPrimitives)
                    continue;
                if (group && group->m_Material && group->m_Material->IsAlphaTransparent()) {
                    int groupResult;
                    if (dp) {
                        VxDrawPrimitiveData groupDp = *dp;
                        groupResult = RenderGroupWithChannels(rc, group, ent, &groupDp, groupLocalChannels);
                    } else {
                        groupResult = RenderGroupWithChannels(rc, group, ent, nullptr, FALSE);
                    }
                    if (groupResult)
                        completedGroups.PushBack(group);
                    else {
                        renderResult = 0;
                        groupFailed = TRUE;
                    }
                }
            }

            // Clear mesh geometry changed flags
            if (!renderScope.IsNested())
                m_Flags &= ~meshGeometryChangedFlags;

            // Wireframe overlay
            if (rc->m_DisplayWireframe) {
                CKRenderContextStateGuard ffpState(rc->m_RasterizerContext);
                VxMatrix projMat;
                memcpy(&projMat, rc->GetProjectionTransformationMatrix(), sizeof(VxMatrix));
                float origZ = projMat[3][2];
                projMat[3][2] = origZ * 1.003f;
                rc->SetProjectionTransformationMatrix(projMat);

                rc->DisableTextureStagesFrom(0);
                rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, FALSE);
                rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_FILLMODE, VXFILL_WIREFRAME);

                VxDrawPrimitiveData wfDp = dpData;
                wfDp.Flags = m_DrawFlags | CKRST_DP_TRANSFORM;
                rc->DrawPrimitive(VX_TRIANGLELIST, drawFaceIndices, drawFaceIndexCount, &wfDp);

                projMat[3][2] = origZ;
                rc->SetProjectionTransformationMatrix(projMat);
            }
        }

        rc->m_Stats.NbTrianglesDrawn += faceCount;

        // Render material channels if needed
        if (renderChannels) {
            CKDWORD fogEnable = rc->GetRasterizerRenderState(VXRENDERSTATE_FOGENABLE);
            if (groupFailed) {
                // Only groups with a successful base may receive the remaining
                // independent suffix. The folded prefix has already contributed.
                for (int g = 0; g < completedGroups.Size(); ++g) {
                    if (!RenderChannelsForGroup(rc, ent, &dpData, fogEnable,
                                                completedGroups[g], m_ActiveTextureChannels.Size()))
                        renderResult = 0;
                }
            } else if (!RenderChannels(rc, ent, &dpData, fogEnable))
                renderResult = 0;
            rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_FOGENABLE, fogEnable);
        }
    }

    // Render lines
    if (lineCount) {
        CKRenderContextStateGuard ffpState(rc->m_RasterizerContext);
        VxDrawPrimitiveData lineDp;
        memset(&lineDp, 0, sizeof(lineDp));

        // Progressive collapse data describes triangles. Lines retain their
        // authored indices and positions, so their stream is the full source.
        lineDp.VertexCount = vertexCount;
        lineDp.PositionStride = sizeof(VxVertex);
        lineDp.ColorStride = sizeof(VxColors);
        lineDp.SpecularColorStride = sizeof(VxColors);
        lineDp.PositionPtr = (m_Vertices.Size() > 0) ? (void *) &m_Vertices[0].m_Position : nullptr;
        lineDp.ColorPtr = (m_VertexColors.Size() > 0) ? (void *) &m_VertexColors[0].Color : nullptr;
        lineDp.SpecularColorPtr = (m_VertexColors.Size() > 0) ? (void *) &m_VertexColors[0].Specular : nullptr;

        rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, FALSE);
        rc->DisableTextureStagesFrom(0);
        lineDp.Flags = (m_DrawFlags | CKRST_DP_TRANSFORM | CKRST_DP_DIFFUSE);
        rc->DrawPrimitive(VX_LINELIST, m_LineIndices.Begin(), m_LineIndices.Size(), &lineDp);

        // DrawPrimitive already accounts for accepted line submissions.
    }

    rc->m_RasterizerContext->SetRenderState(VXRENDERSTATE_WRAP0, 0);

    if (m_ActiveTextureChannels.Size() > 0)
        rc->DisableTextureStagesFrom(1);

    CK_RENDER_PERF_ADD(renderStats, MeshDefaultUs, CKRenderPerfElapsedUs(perfStart));
    return renderResult;
}

//--------------------------------------------
// RenderGroup - Render a single material group
// IDA: 0x10022829 (1864 bytes)
//--------------------------------------------
int RCKMesh::RenderGroup(RCKRenderContext *dev, CKMaterialGroup *group, RCK3dEntity *ent, VxDrawPrimitiveData *data) {
    CKMeshContextScope contextScope(dev);
    CKMeshRenderScope renderScope(this, m_ActiveTextureChannels, m_MaterialChannels, m_DrawFlags);
    renderScope.KeepActiveChannels();
    return RenderGroupWithChannels(dev, group, ent, data, FALSE);
}

int RCKMesh::RenderGroupWithChannels(RCKRenderContext *dev, CKMaterialGroup *group,
                                     RCK3dEntity *ent, VxDrawPrimitiveData *data,
                                     CKBOOL localChannels) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    class ActiveChannelsScope {
    public:
        ActiveChannelsScope(XArray<int> &channels, CKBOOL active)
            : m_Channels(channels), m_Active(active) {
            if (m_Active)
                m_Channels.Swap(m_Saved);
        }
        ~ActiveChannelsScope() {
            if (m_Active)
                m_Channels.Swap(m_Saved);
        }
    private:
        XArray<int> &m_Channels;
        XArray<int> m_Saved;
        CKBOOL m_Active;
    } activeChannels(m_ActiveTextureChannels, localChannels);
    VxDrawPrimitiveData originalData;
    if (localChannels && data)
        UserDrawPrimitiveDataClass::CopySubmissionData(originalData, data);

    CK_RENDER_PERF_DECLARE_ENABLED(renderStats);
    CK_RENDER_PERF_DECLARE_TIMER(perfStart, renderStats);
    CK_FRAME_COST_ADD_MESH_GROUP();
    CK_RENDER_PERF_IF(renderStats,
        ++CKRenderPerfCurrent().MeshGroupCalls;
        if (group && group->m_Material && group->m_Material->IsAlphaTransparent())
            ++CKRenderPerfCurrent().AlphaGroups;
    );
    RCKMaterial *mat = group->m_Material;
    int renderResult = 1;
    const CKBOOL callbacksOwnMaterial = m_SubMeshCallbacks &&
        m_SubMeshCallbacks->m_PreCallBacks.Size() > 0;
    CKBOOL textureStagesReset = FALSE;
    CKBOOL allowMaterialStateOverrides = FALSE;
    int groupIndex = -1;
    for (int i = 0; i < m_MaterialGroups.Size(); ++i) {
        if (m_MaterialGroups[i] == group) {
            groupIndex = i;
            break;
        }
    }

    // Check for pre-render submesh callbacks - sub_1002C220 checks if Size() > 0
    if (m_SubMeshCallbacks && m_SubMeshCallbacks->m_PreCallBacks.Size() > 0) {
        // Execute callbacks if there are any
        if (m_SubMeshCallbacks->m_PreCallBacks.Size() > 0) {
            dev->m_ObjectsCallbacksTimeProfiler.Reset();
    
            // Iterate through callbacks (VxCallBack is 12 bytes: callback ptr, argument ptr, flags)
            for (VxCallBack *cb = m_SubMeshCallbacks->m_PreCallBacks.Begin();
                 cb < m_SubMeshCallbacks->m_PreCallBacks.End(); ++cb) {
                // Call: func(dev, ent, this, mat, argument)
                typedef void (*MeshRenderCallback)(RCKRenderContext *, RCK3dEntity *, RCKMesh *, RCKMaterial *, void *);
                MeshRenderCallback func = (MeshRenderCallback) cb->callback;
                CKRasterizerCallbackScope callbackScope(dev);
                func(dev, ent, this, mat, cb->argument);
            }

            dev->m_Stats.ObjectsCallbacksTime += dev->m_ObjectsCallbacksTimeProfiler.Current();
        }

        // If material is null after callbacks, use default
        if (!mat)
            mat = (RCKMaterial *) dev->m_RenderManager->GetDefaultMaterial();
    } else if (mat) {
        // Normal case - set material as current
        CKMaterialBindingScope materialBinding(mat, dev, 0);
        if (!mat->SetAsCurrent((CKRenderContext *) dev, !(m_Flags & VXMESH_PRELITMODE), 0))
            return 0;
        textureStagesReset = materialBinding.TextureStagesWereReset();
        allowMaterialStateOverrides = materialBinding.AllowsRenderStateOverrides();

        if (textureStagesReset && !mat->GetTexture(0) && m_ActiveTextureChannels.Size() > 0) {
            if (!dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_OP, CKRST_TOP_SELECTARG1) ||
                !dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_ARG1, CKRST_TA_CURRENT) ||
                !dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_AOP, CKRST_TOP_SELECTARG1) ||
                !dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_AARG1, CKRST_TA_CURRENT))
                return 0;
        }
    } else {
        // No material - use default
        mat = (RCKMaterial *) dev->m_RenderManager->GetDefaultMaterial();
        CKMaterialBindingScope materialBinding(mat, dev, 0);
        if (!mat->SetAsCurrent((CKRenderContext *) dev, !(m_Flags & VXMESH_PRELITMODE), 0))
            return 0;
        textureStagesReset = materialBinding.TextureStagesWereReset();
        allowMaterialStateOverrides = materialBinding.AllowsRenderStateOverrides();

        if (allowMaterialStateOverrides &&
            (m_Flags & (VXMESH_PRELITMODE | VXMESH_FORCETRANSPARENCY)) ==
            (VXMESH_PRELITMODE | VXMESH_FORCETRANSPARENCY)) {
            if (!dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_SRCBLEND, VXBLEND_SRCALPHA) ||
                !dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_DESTBLEND, VXBLEND_INVSRCALPHA) ||
                !dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_ALPHABLENDENABLE, TRUE))
                return 0;
        }

        if (textureStagesReset && m_ActiveTextureChannels.Size() > 0) {
            if (!dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_OP, CKRST_TOP_SELECTARG1) ||
                !dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_ARG1, CKRST_TA_CURRENT) ||
                !dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_AOP, CKRST_TOP_SELECTARG1) ||
                !dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_AARG1, CKRST_TA_CURRENT))
                return 0;
        }
    }

    CKWORD failedChannels = 0;
    if (!localChannels && !callbacksOwnMaterial && textureStagesReset) {
        const int effectStagePrefix = CKMeshEffectStagePrefix(mat);
        // A custom effect which reaches the ordinary stage reset has yielded
        // its texture chain. SKIPALLTEX owners never enter this branch.
        const CKDWORD channelResult = BindMonoPassTextureChannelsChecked(dev,
            effectStagePrefix >= 0 ? effectStagePrefix : 0);
        if (channelResult & 0x10000u)
            return 0;
        failedChannels = static_cast<CKWORD>(channelResult);
    }

    int localEffectPrefix = CKMeshEffectStagePrefix(mat);
    if (localEffectPrefix < 0)
        localEffectPrefix = 0;
    if (localEffectPrefix > CKRST_MAX_TEXTURE_STAGES - 1)
        localEffectPrefix = CKRST_MAX_TEXTURE_STAGES - 1;
    const CKBOOL localProviderStreams = localChannels && data &&
        !callbacksOwnMaterial && textureStagesReset;
    if (localChannels && !localProviderStreams)
        localEffectPrefix = 0;
    if (localProviderStreams) {
        for (int c = 0; c < m_MaterialChannels.Size() &&
             m_ActiveTextureChannels.Size() < localEffectPrefix; ++c) {
            const VxMaterialChannel &provider = m_MaterialChannels[c];
            if (provider.m_Material && (provider.m_Flags & VXCHANNEL_ACTIVE))
                m_ActiveTextureChannels.PushBack(c);
        }
        for (int uv = 0; uv < localEffectPrefix; ++uv) {
            data->TexCoordPtrs[uv] = data->TexCoordPtr;
            data->TexCoordStrides[uv] = data->TexCoordStride;
            if (uv < m_ActiveTextureChannels.Size()) {
                const VxMaterialChannel &provider =
                    m_MaterialChannels[m_ActiveTextureChannels[uv]];
                if (!(provider.m_Flags & VXCHANNEL_SAMEUV) && provider.m_UVs) {
                    data->TexCoordPtrs[uv] = provider.m_UVs;
                    data->TexCoordStrides[uv] = sizeof(Vx2DVector);
                }
            }
        }
        data->Flags = (data->Flags & ~CKRST_DP_STAGESMASK) |
            CKRST_DP_STAGE(localEffectPrefix);
    }

    if (!dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_WRAP0, TextureWrapModeFromMeshFlags(m_Flags)))
        return 0;

    if (ent) {
        if ((ent->m_MoveableFlags & VX_MOVEABLE_NOZBUFFERTEST) != 0 &&
            !dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_ZFUNC, VXCMP_ALWAYS))
            return 0;
        if ((ent->m_MoveableFlags & VX_MOVEABLE_NOZBUFFERWRITE) != 0 &&
            !dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_ZWRITEENABLE, FALSE))
            return 0;
    }

    // Solid transparent two-sided material draws back faces before front faces.
    // Preserve the original all-back-primitives / all-front-primitives ordering.
    const CKBOOL twoSidedTransparent = mat->GetFillMode() == VXFILL_SOLID &&
        mat->IsTwoSided() && mat->IsAlphaTransparent();
    const int passCount = twoSidedTransparent ? 2 : 1;
    for (int pass = 0; pass < passCount; ++pass) {
        // A channel callback may upload its own material during back-side
        // recovery. Restore ordinary lit base data without replaying callbacks.
        if (pass && (failedChannels || localChannels) && allowMaterialStateOverrides &&
            !(m_Flags & VXMESH_PRELITMODE)) {
            CKMaterialData baseMaterial;
            baseMaterial.Diffuse = mat->GetDiffuse();
            baseMaterial.Ambient = mat->GetAmbient();
            baseMaterial.Emissive = mat->GetEmissive();
            baseMaterial.SpecularPower = mat->GetPower();
            baseMaterial.Specular = baseMaterial.SpecularPower > 0.05f
                ? mat->GetSpecular() : VxColor(0.0f, 0.0f, 0.0f, 0.0f);
            if (!dev->m_RasterizerContext->SetMaterial(&baseMaterial))
                return 0;
            CKMeshContextScope::RecordMaterial(dev, baseMaterial);
        }
        if (twoSidedTransparent &&
            !dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_CULLMODE,
                pass == 0 ? VXCULL_CW : VXCULL_CCW))
            return 0;
        // Render primitives
        if (data) {
            // Software vertex path (data != null)

            // Update data pointers if group has remapped vertices
            if (group->m_RemapData) {
                CKVBuffer *vb = GetVBuffer(group);
                if (vb && group->m_VertexCount > 0 && vb->m_Vertices.Size() >= (int) group->m_VertexCount &&
                    vb->m_Colors.Size() >= (int) group->m_VertexCount) {
                    VxVertex *verts = vb->m_Vertices.Begin();
                    VxColors *colors = vb->m_Colors.Begin();

                    data->VertexCount = group->m_VertexCount;
                    data->PositionPtr = &verts[0].m_Position;
                    data->NormalPtr = &verts[0].m_Normal;
                    data->TexCoordPtr = &verts[0].m_UV;
                    data->ColorPtr = &colors[0].Color;
                    data->SpecularColorPtr = &colors[0].Specular;

                    if (localProviderStreams) {
                        for (int uv = 0; uv < localEffectPrefix; ++uv) {
                            data->TexCoordPtrs[uv] = data->TexCoordPtr;
                            data->TexCoordStrides[uv] = data->TexCoordStride;
                        }
                    }
                    for (int j = 0; j < m_ActiveTextureChannels.Size(); ++j) {
                        const int channelIdx = m_ActiveTextureChannels[j];
                        if (localProviderStreams &&
                            (m_MaterialChannels[channelIdx].m_Flags & VXCHANNEL_SAMEUV)) {
                            data->TexCoordPtrs[j] = data->TexCoordPtr;
                            data->TexCoordStrides[j] = data->TexCoordStride;
                            continue;
                        }
                        Vx2DVector *channelUVs = nullptr;
                        if (channelIdx >= 0 && channelIdx < vb->m_UVs.Size()) {
                            if (vb->m_UVs[channelIdx].Size() == (int) group->m_VertexCount)
                                channelUVs = vb->m_UVs[channelIdx].Begin();
                        }
                        if (channelUVs || !localProviderStreams) {
                            data->TexCoordPtrs[j] = channelUVs;
                            data->TexCoordStrides[j] = sizeof(Vx2DVector);
                        }
                    }
                }
            }

            // Submit draw via fixed-function pipeline (software vertex path)
            if (dev->m_RasterizerContext) {
                // Iterate through primitive entries and submit draws
                for (int p = 0; p < group->m_Primitives.Size(); p++) {
                    CKPrimitiveEntry *prim = &group->m_Primitives[p];
                    if (prim->m_Indices.Size() > 0) {
                        CK_RENDER_PERF_IF(renderStats,
                            ++CKRenderPerfCurrent().PrimitiveEntries;
                            ++CKRenderPerfCurrent().SoftwarePrimitiveEntries;
                            CKRenderPerfCurrent().TotalGroupIndices += (CKDWORD)prim->m_Indices.Size();
                        );
                        int &s_meshDrawLogCount = CKRenderContextLogLimits().MeshDraw;
#if CKRE_ENABLE_MESH_DIAGNOSTICS
                        const int meshLogLimit = CKRenderDiagnosticsSettings(m_Context).MeshLog.DrawLimit;
#else
                        const int meshLogLimit = 0;
#endif
                        if (s_meshDrawLogCount < meshLogLimit) {
                            const VxMatrix &world = ent ? ent->GetWorldMatrix() : VxMatrix::Identity();
                            const VxBbox &box = GetLocalBox();
                            VxColor diffuse(1.0f, 1.0f, 1.0f, 1.0f);
                            CKDWORD texBlend = 0;
                            CKDWORD alphaBlend = 0;
                            CKDWORD srcBlend = 0;
                            CKDWORD dstBlend = 0;
                            if (mat) {
                                diffuse = mat->GetDiffuse();
                                texBlend = (CKDWORD)mat->GetTextureBlendMode();
                                alphaBlend = mat->AlphaBlendEnabled();
                                srcBlend = (CKDWORD)mat->GetSourceBlend();
                                dstBlend = (CKDWORD)mat->GetDestBlend();
                            }
                            CK_LOG_FMT("Mesh",
                                       "Mesh draw #%d: path=SW prim=%d ent=%s mesh=%s mat=%s verts=%d groupVerts=%d indices=%d meshFlags=0x%X matDiffuse=(%.3f %.3f %.3f %.3f) texBlend=%u matAlpha=%u matBlend=%u/%u worldPos=(%.3f %.3f %.3f) localBoxMin=(%.3f %.3f %.3f) localBoxMax=(%.3f %.3f %.3f)",
                                       s_meshDrawLogCount,
                                       prim->m_Type,
                                       ent && ent->GetName() ? ent->GetName() : "",
                                       GetName() ? GetName() : "",
                                       mat && mat->GetName() ? mat->GetName() : "",
                                       data->VertexCount,
                                       group->m_VertexCount,
                                       prim->m_Indices.Size(),
                                       m_Flags,
                                       diffuse.r, diffuse.g, diffuse.b, diffuse.a,
                                       texBlend,
                                       alphaBlend,
                                       srcBlend,
                                       dstBlend,
                                       world[3][0], world[3][1], world[3][2],
                                       box.Min.x, box.Min.y, box.Min.z,
                                       box.Max.x, box.Max.y, box.Max.z);
                            ++s_meshDrawLogCount;
                        }
                        CKMeshSetDrawAnnotation(dev, (CKSTRING)"SW",
                                        ent, this, mat, groupIndex, p,
                                                prim->m_Type,
                                                (CKDWORD)prim->m_Indices.Size(),
                                                (CKDWORD)data->VertexCount);
                        if (dev->m_DrawAnnotationState) {
                            dev->ApplyDrawAnnotation(prim->m_Type,
                                                     (CKDWORD)prim->m_Indices.Size(),
                                                     (CKDWORD)data->VertexCount);
                        }
                        dev->m_RasterizerContext->DrawPrimitive(
                            prim->m_Type, prim->m_Indices.Begin(), prim->m_Indices.Size(), data);
                    }
                }
            }
        } else {
            // Submit draw via fixed-function pipeline (hardware VB path)
            if (dev->m_RasterizerContext) {
                for (int p = 0; p < group->m_Primitives.Size(); p++) {
                    CKPrimitiveEntry *prim = &group->m_Primitives[p];
                    CKDWORD indexCount = prim->m_Indices.Size();
                    if (indexCount > 0) {
                        CK_RENDER_PERF_IF(renderStats,
                            ++CKRenderPerfCurrent().PrimitiveEntries;
                            ++CKRenderPerfCurrent().HardwarePrimitiveEntries;
                            ++CKRenderPerfCurrent().DrawVertexBufferCalls;
                            CKRenderPerfCurrent().TotalGroupIndices += indexCount;
                        );
                        CKDWORD startIndex = (prim->m_IndexBufferOffset >= 0) ? (CKDWORD)prim->m_IndexBufferOffset : 0;
                        CKDWORD ib = (prim->m_IndexBufferOffset >= 0) ? m_IndexBuffer : 0;
                        int &s_meshDrawLogCount = CKRenderContextLogLimits().ChannelMeshDraw;
#if CKRE_ENABLE_MESH_DIAGNOSTICS
                        const int meshLogLimit = CKRenderDiagnosticsSettings(m_Context).MeshLog.DrawLimit;
#else
                        const int meshLogLimit = 0;
#endif
                        if (s_meshDrawLogCount < meshLogLimit) {
                            const VxMatrix &world = ent ? ent->GetWorldMatrix() : VxMatrix::Identity();
                            const VxBbox &box = GetLocalBox();
                            VxColor diffuse(1.0f, 1.0f, 1.0f, 1.0f);
                            CKDWORD texBlend = 0;
                            CKDWORD alphaBlend = 0;
                            CKDWORD srcBlend = 0;
                            CKDWORD dstBlend = 0;
                            if (mat) {
                                diffuse = mat->GetDiffuse();
                                texBlend = (CKDWORD)mat->GetTextureBlendMode();
                                alphaBlend = mat->AlphaBlendEnabled();
                                srcBlend = (CKDWORD)mat->GetSourceBlend();
                                dstBlend = (CKDWORD)mat->GetDestBlend();
                            }
                            CK_LOG_FMT("Mesh",
                                       "Mesh draw #%d: path=HW prim=%d ent=%s mesh=%s mat=%s baseVertex=%u verts=%u startIndex=%u indices=%u meshFlags=0x%X matDiffuse=(%.3f %.3f %.3f %.3f) texBlend=%u matAlpha=%u matBlend=%u/%u worldPos=(%.3f %.3f %.3f) localBoxMin=(%.3f %.3f %.3f) localBoxMax=(%.3f %.3f %.3f)",
                                       s_meshDrawLogCount,
                                       prim->m_Type,
                                       ent && ent->GetName() ? ent->GetName() : "",
                                       GetName() ? GetName() : "",
                                       mat && mat->GetName() ? mat->GetName() : "",
                                       group->m_BaseVertex,
                                       group->m_VertexCount,
                                       startIndex,
                                       indexCount,
                                       m_Flags,
                                       diffuse.r, diffuse.g, diffuse.b, diffuse.a,
                                       texBlend,
                                       alphaBlend,
                                       srcBlend,
                                       dstBlend,
                                       world[3][0], world[3][1], world[3][2],
                                       box.Min.x, box.Min.y, box.Min.z,
                                       box.Max.x, box.Max.y, box.Max.z);
                            ++s_meshDrawLogCount;
                        }
                        const CKDWORD hwBaseVertex = m_VertexBufferWrapAware ? 0 : group->m_BaseVertex;
                        const CKDWORD hwVertexCount = m_VertexBufferWrapAware ? m_VertexBufferVertexCount : group->m_VertexCount;
                        CKMeshSetDrawAnnotation(dev, (CKSTRING)"HW",
                                        ent, this, mat, groupIndex, p,
                                                prim->m_Type,
                                                indexCount,
                                                hwVertexCount);
                        if (dev->m_DrawAnnotationState) {
                            dev->ApplyDrawAnnotation(prim->m_Type,
                                                     indexCount, hwVertexCount);
                        }
                        // The hardware index buffer holds absolute vertex indices
                        // A primitive without an index buffer draws its own indices
                        // relative to the group base.
                        if (ib && (m_VertexBufferWrapAware || !(twoSidedTransparent && pass == 0))) {
                            dev->m_RasterizerContext->DrawPrimitiveVBIB(
                                prim->m_Type, m_VertexBuffer, ib,
                                hwBaseVertex, hwVertexCount,
                                startIndex, (int) indexCount);
                        } else {
                            dev->m_RasterizerContext->DrawPrimitiveVB(
                                prim->m_Type, m_VertexBuffer,
                                hwBaseVertex, hwVertexCount,
                                prim->m_Indices.Begin(), (int) indexCount);
                        }
                    }
                }
            }
        }
        // Complete missing channels for this visible side before the next
        // transparent side blends over it. Post callbacks still run once.
        if (failedChannels && !RenderMonoPassFallback(dev, group, ent, data, failedChannels))
            renderResult = 0;
        if (localChannels && data && (m_Flags & VXMESH_RENDERCHANNELS) &&
            (!ent || (ent->m_MoveableFlags & VX_MOVEABLE_RENDERCHANNELS))) {
            const CKDWORD fogEnable =
                dev->GetRasterizerRenderState(VXRENDERSTATE_FOGENABLE);
            if (!RenderChannelsForGroup(dev, ent, &originalData, fogEnable,
                                       group, localEffectPrefix))
                renderResult = 0;
        }
    }

    // Execute post-render submesh callbacks
    if (m_SubMeshCallbacks && m_SubMeshCallbacks->m_PostCallBacks.Size() > 0) {
        dev->m_ObjectsCallbacksTimeProfiler.Reset();

        for (VxCallBack *cb = m_SubMeshCallbacks->m_PostCallBacks.Begin();
             cb < m_SubMeshCallbacks->m_PostCallBacks.End(); ++cb) {
            typedef void (*MeshRenderCallback)(RCKRenderContext *, RCK3dEntity *, RCKMesh *, RCKMaterial *, void *);
            MeshRenderCallback func = (MeshRenderCallback) cb->callback;
            CKRasterizerCallbackScope callbackScope(dev);
            func(dev, ent, this, mat, cb->argument);
        }

        dev->m_Stats.ObjectsCallbacksTime += dev->m_ObjectsCallbacksTimeProfiler.Current();
    }

    CK_RENDER_PERF_ADD(renderStats, MeshGroupUs, CKRenderPerfElapsedUs(perfStart));
    return renderResult;
}

//--------------------------------------------
// RenderChannels - Render material channels (multi-texture passes)
// IDA: 0x10022f71 (1115 bytes)
//--------------------------------------------
int RCKMesh::RenderMonoPassFallback(RCKRenderContext *dev, CKMaterialGroup *group,
                                   RCK3dEntity *ent, VxDrawPrimitiveData *baseData,
                                   CKWORD failedChannels) {
    CKRasterizerContext *rst = dev->m_RasterizerContext;
    CKRenderContextStateGuard state(rst);
    const CKDWORD baseCull = dev->GetRasterizerRenderState(VXRENDERSTATE_CULLMODE);
    const CKDWORD baseFill = dev->GetRasterizerRenderState(VXRENDERSTATE_FILLMODE);
    VxDrawPrimitiveData data;
    if (baseData) {
        data = *baseData;
    } else {
        memset(&data, 0, sizeof(data));
        VxVertex *vertices = m_Vertices.Begin();
        if (m_ProgressiveMesh && m_ProgressiveMesh->m_MorphEnabled)
            vertices = reinterpret_cast<VxVertex *>(m_ProgressiveMesh->m_EdgeCollapseData.Begin());
        data.VertexCount = m_ProgressiveMesh ? m_ProgressiveMesh->m_Reserved : m_Vertices.Size();
        data.PositionPtr = &vertices[0].m_Position;
        data.NormalPtr = &vertices[0].m_Normal;
        data.TexCoordPtr = &vertices[0].m_UV;
        data.ColorPtr = &m_VertexColors[0].Color;
        data.SpecularColorPtr = &m_VertexColors[0].Specular;
        data.PositionStride = data.NormalStride = data.TexCoordStride = sizeof(VxVertex);
        data.ColorStride = data.SpecularColorStride = sizeof(VxColors);
    }
    CKVBuffer *buffer = GetVBuffer(group);
    if (buffer && !baseData) {
        buffer->Update(this, 0);
        data.VertexCount = group->m_VertexCount;
        data.PositionPtr = &buffer->m_Vertices[0].m_Position;
        data.NormalPtr = &buffer->m_Vertices[0].m_Normal;
        data.TexCoordPtr = &buffer->m_Vertices[0].m_UV;
        data.ColorPtr = &buffer->m_Colors[0].Color;
        data.SpecularColorPtr = &buffer->m_Colors[0].Specular;
    }
    void *mainUV = data.TexCoordPtr;
    const CKDWORD mainUVStride = data.TexCoordStride;
    void *colors = data.ColorPtr;
    void *specular = data.SpecularColorPtr;
    const CKDWORD fogEnable = dev->GetRasterizerRenderState(VXRENDERSTATE_FOGENABLE);
    CKMeshChannelProjectionScope projection(dev);
    int result = 1;
    for (int c = 0; c < m_MaterialChannels.Size(); ++c) {
        if (!(failedChannels & static_cast<CKWORD>(1u << c)))
            continue;
        VxMaterialChannel &channel = m_MaterialChannels[c];
        RCKMaterial *material = static_cast<RCKMaterial *>(channel.m_Material);
        CKMeshChannelMaterialScope materialPatch(material, channel.m_SourceBlend, channel.m_DestBlend);
        const CKBOOL unlit = (channel.m_Flags & VXCHANNEL_NOTLIT) ||
            CKMeshMonoPassStageBlend(STAGEBLEND(channel.m_SourceBlend, channel.m_DestBlend));
        CKBOOL lit = !(m_Flags & VXMESH_PRELITMODE) && !unlit;
        // The prefix has already contributed to the framebuffer. Clear it
        // before the material call, so an owning callback may supply its stages.
        dev->DisableTextureStagesFrom(1);
        CKMaterialBindingScope binding(material, dev, 0);
        if (!material->SetAsCurrent(dev, lit, 0)) {
            result = 0;
            continue;
        }
        if (binding.AllowsRenderStateOverrides()) {
            // A recovered mono channel covers the same geometry as its base
            // draw. The channel's ordinary material must not hide its backs
            // or fill interiors when the base used wireframe coverage.
            rst->SetRenderState(VXRENDERSTATE_CULLMODE, baseCull);
            rst->SetRenderState(VXRENDERSTATE_FILLMODE, baseFill);
            rst->SetRenderState(VXRENDERSTATE_FOGENABLE,
                channel.m_SourceBlend == VXBLEND_SRCALPHA && channel.m_DestBlend == VXBLEND_INVSRCALPHA
                    ? fogEnable : FALSE);
            rst->SetRenderState(VXRENDERSTATE_LIGHTING, lit);
        } else {
            lit = dev->GetRasterizerRenderState(VXRENDERSTATE_LIGHTING) != 0;
        }
        data.Flags = m_DrawFlags | CKRST_DP_TRANSFORM | CKRST_DP_STAGES0;
        data.ColorPtr = colors;
        data.SpecularColorPtr = specular;
        if (binding.AllowsRenderStateOverrides() && unlit) {
            data.ColorPtr = nullptr;
            data.SpecularColorPtr = nullptr;
            data.Flags &= ~(CKRST_DP_DIFFUSE | CKRST_DP_SPECULAR);
        }
        if (lit)
            data.Flags |= CKRST_DP_LIGHT;
        else if (!unlit && (m_Flags & VXMESH_PRELITMODE))
            data.Flags |= CKRST_DP_DIFFUSE | CKRST_DP_SPECULAR;
        if (channel.m_Flags & VXCHANNEL_SAMEUV) {
            data.TexCoordPtr = mainUV;
            data.TexCoordStride = mainUVStride;
        } else {
            data.TexCoordPtr = buffer ? buffer->m_UVs[c].Begin() : channel.m_UVs;
            data.TexCoordStride = sizeof(Vx2DVector);
        }
        for (int p = 0; p < group->m_Primitives.Size(); ++p) {
            CKPrimitiveEntry &primitive = group->m_Primitives[p];
            if (!primitive.m_Indices.Size())
                continue;
            CKMeshSetDrawAnnotation(dev, (CKSTRING)"CHANNEL-FALLBACK", ent, this,
                material, c, p, primitive.m_Type, primitive.m_Indices.Size(), data.VertexCount);
            CKMeshDrawScope meshDraw(dev, &data);
            // DrawPrimitive records backend refusal in the frame error. Like
            // native channel draws, it does not change the group return value.
            dev->DrawPrimitive(primitive.m_Type, primitive.m_Indices.Begin(),
                               primitive.m_Indices.Size(), &data);
        }
    }
    return result;
}

int RCKMesh::RenderChannels(RCKRenderContext *dev, RCK3dEntity *ent, VxDrawPrimitiveData *data, int fogEnable) {
    return RenderChannelsForGroup(dev, ent, data, fogEnable, nullptr, 0);
}

int RCKMesh::RenderChannelsForGroup(RCKRenderContext *dev, RCK3dEntity *ent,
                                   VxDrawPrimitiveData *data, int fogEnable,
                                   CKMaterialGroup *group, int providerPrefix) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    CK_RENDER_PERF_DECLARE_ENABLED(renderStats);
    CK_RENDER_PERF_DECLARE_TIMER(perfStart, renderStats);
    CKRasterizerContext *rstContext = dev->m_RasterizerContext;
    CKRenderContextStateGuard ffpState(dev->m_RasterizerContext);

    // Only the contiguous, successfully bound modulate stages belong to the
    // base draw. Effect UV providers and deferred fallback channels do not.
    int foldedStages = 0;
    if (!group) {
        for (int i = 0; i < m_ActiveTextureChannels.Size(); ++i) {
            const int index = m_ActiveTextureChannels[i];
            if (index < 0 || index >= m_MaterialChannels.Size())
                break;
            const VxMaterialChannel &folded = m_MaterialChannels[index];
            const CKDWORD blend = STAGEBLEND(folded.m_SourceBlend, folded.m_DestBlend);
            if (!CKMeshMonoPassStageBlend(blend) || !ffpState.HasBoundStageBlend(i + 1, blend))
                break;
            ++foldedStages;
        }
    }

    // Group passes use authored face indices, hence all streams retain source
    // indexing rather than the base group's compact vertex remap.
    VxDrawPrimitiveData sourceData;
    UserDrawPrimitiveDataClass::CopySubmissionData(sourceData, data);
    data = &sourceData;
    const CKDWORD sideCull = group ? dev->GetRasterizerRenderState(VXRENDERSTATE_CULLMODE) : 0;
    const CKDWORD sideFill = group ? dev->GetRasterizerRenderState(VXRENDERSTATE_FILLMODE) : 0;
    XArray<CKWORD> groupIndices;
    int activeOrdinal = 0;
    int result = 1;

    // Setup flags for channel rendering
    data->Flags = m_DrawFlags | CKRST_DP_TRANSFORM | CKRST_DP_STAGES0;

    // Save original color pointers
    void *origColorPtr = data->ColorPtr;
    void *origSpecularPtr = data->SpecularColorPtr;
    void *origTexCoordPtr = data->TexCoordPtr;
    CKDWORD origTexCoordStride = data->TexCoordStride;

    // Get and modify projection matrix for Z offset
    CKMeshChannelProjectionScope projection(dev);

    // Iterate through material channels
    for (int c = 0; c < m_MaterialChannels.Size(); ++c) {
        VxMaterialChannel &channel = m_MaterialChannels[c];
        RCKMaterial *mat = (RCKMaterial *) channel.m_Material;
        CKDWORD &channelFlags = channel.m_Flags;
        XArray<CKWORD> *faceIndices = channel.m_FaceIndices;

        // Skip inactive or already processed channels
        if (!mat)
            continue;
        if (!(channelFlags & VXCHANNEL_ACTIVE))
            continue;
        if (group) {
            if (activeOrdinal++ < providerPrefix)
                continue;
            groupIndices.Clear();
            const CKWORD channelBit = static_cast<CKWORD>(1u << c);
            for (int f = 0; f < group->m_FaceIndices.Size(); ++f) {
                const int faceIndex = group->m_FaceIndices[f];
                if (!(m_Faces[faceIndex].m_ChannelMask & channelBit))
                    continue;
                CKWORD vertices[3];
                for (int v = 0; v < 3; ++v) {
                    const int sourceVertex = m_FaceVertexIndices[3 * faceIndex + v];
                    vertices[v] = static_cast<CKWORD>(m_ProgressiveMesh
                        ? PMGetParentVertexEx(m_ProgressiveMesh, sourceVertex, data->VertexCount)
                        : sourceVertex);
                }
                if (vertices[0] == vertices[1] || vertices[1] == vertices[2] || vertices[2] == vertices[0])
                    continue;
                for (int v = 0; v < 3; ++v)
                    groupIndices.PushBack(vertices[v]);
            }
            if (!groupIndices.Size())
                continue;
        } else {
            if ((channelFlags & VXCHANNEL_MONO) != 0)
                continue;
            // Check if channel has face indices and they have data (sub_100047B0)
            if (faceIndices && faceIndices->Size() == 0)
                continue;
        }

        // Match original binary: patch blend/flags without side effects
        CKMeshChannelMaterialScope materialPatch(mat, channel.m_SourceBlend, channel.m_DestBlend);

        if (channel.m_SourceBlend == VXBLEND_SRCALPHA && channel.m_DestBlend == VXBLEND_INVSRCALPHA) {
            dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_FOGENABLE, fogEnable);
        } else {
            dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_FOGENABLE, FALSE);
        }

        dev->m_RasterizerContext->SetTextureStageState(0, CKRST_TSS_TEXCOORDINDEX, 0);

        // Check for additive blending (mark as unlit)
        if ((channel.m_SourceBlend == VXBLEND_ZERO && channel.m_DestBlend == VXBLEND_SRCCOLOR) ||
            (channel.m_SourceBlend == VXBLEND_DESTCOLOR && channel.m_DestBlend == VXBLEND_ZERO)) {
            channelFlags |= VXCHANNEL_NOTLIT;
        }

        // Determine if lighting should be used
        CKBOOL useLighting = (m_Flags & VXMESH_PRELITMODE) == 0 && (channelFlags & VXCHANNEL_NOTLIT) == 0;

        CKMaterialBindingScope binding(mat, dev, 0);
        const CKBOOL accepted = mat->SetAsCurrent((CKRenderContext *) dev, useLighting, 0);
        if (!accepted) {
            result = 0;
            continue;
        }
        // DX8 modulates the additive source by the folded lightmaps, with
        // only UV0 supplied. Restore the stages without replaying callbacks.
        if (foldedStages && binding.TextureStagesWereReset() && mat->GetEffect() == VXEFFECT_NONE &&
            channel.m_SourceBlend == VXBLEND_ONE && channel.m_DestBlend == VXBLEND_ONE &&
            !ffpState.RestoreTextureStages(1, foldedStages)) {
            result = 0;
            continue;
        }
        if (binding.AllowsRenderStateOverrides()) {
            dev->m_RasterizerContext->SetRenderState(VXRENDERSTATE_LIGHTING, useLighting);
            if (group) {
                rstContext->SetRenderState(VXRENDERSTATE_CULLMODE, sideCull);
                rstContext->SetRenderState(VXRENDERSTATE_FILLMODE, sideFill);
            }
        } else
            useLighting = dev->GetRasterizerRenderState(VXRENDERSTATE_LIGHTING) != 0;

        // Every pass starts with the caller's streams. An unlit predecessor
        // must not remove the diffuse/specular input of a later lit channel.
        data->ColorPtr = origColorPtr;
        data->SpecularColorPtr = origSpecularPtr;
        data->Flags = m_DrawFlags | CKRST_DP_TRANSFORM | CKRST_DP_STAGES0;

        // Handle unlit channel - clear color pointers
        if (binding.AllowsRenderStateOverrides() && (channelFlags & VXCHANNEL_NOTLIT) != 0) {
            data->ColorPtr = nullptr;
            data->SpecularColorPtr = nullptr;
            CKDWORD dpFlags = data->Flags;
            dpFlags &= ~(CKRST_DP_LIGHT | CKRST_DP_DIFFUSE | CKRST_DP_SPECULAR);
            data->Flags = dpFlags;
        } else if (binding.AllowsRenderStateOverrides() && (m_Flags & VXMESH_PRELITMODE) != 0) {
            // Vertex color mode
            data->Flags &= ~CKRST_DP_LIGHT;
            data->Flags |= CKRST_DP_DIFFUSE | CKRST_DP_SPECULAR;
            data->ColorPtr = origColorPtr;
            data->SpecularColorPtr = origSpecularPtr;
        } else {
            // Normal lighting mode
            CKDWORD dpFlags = data->Flags;
            dpFlags = useLighting ? dpFlags | CKRST_DP_LIGHT : dpFlags & ~CKRST_DP_LIGHT;
            data->Flags = dpFlags;
        }

        // Setup texture coordinates
        if ((channelFlags & VXCHANNEL_SAMEUV) != 0) {
            // SAMEUV shares the actual base draw stream, including geomorph.
            data->TexCoordPtr = origTexCoordPtr;
            data->TexCoordStride = origTexCoordStride;
        } else {
            // Use channel-specific UVs
            data->TexCoordPtr = channel.m_UVs;
            data->TexCoordStride = sizeof(Vx2DVector);
        }

        // Combine effects consume ordinal mesh UV sets in addition to the
        // current channel's primary UV. Declare those streams for submission.
        VxDrawPrimitiveData effectData;
        VxDrawPrimitiveData *channelData = data;
        const VX_EFFECT effect = mat->GetEffect();
        if (effect == VXEFFECT_2TEXTURES || effect == VXEFFECT_3TEXTURES) {
            UserDrawPrimitiveDataClass::CopySubmissionData(effectData, data);
            channelData = &effectData;
            const int extraUVCount = CKMeshEffectStagePrefix(mat);
            for (int uv = 0; uv < extraUVCount; ++uv) {
                effectData.TexCoordPtrs[uv] = data->TexCoordPtr;
                effectData.TexCoordStrides[uv] = data->TexCoordStride;
            }
            int uv = 0;
            for (int providerIndex = 0; providerIndex < m_MaterialChannels.Size() && uv < extraUVCount; ++providerIndex) {
                VxMaterialChannel &provider = m_MaterialChannels[providerIndex];
                if (!provider.m_Material || !(provider.m_Flags & VXCHANNEL_ACTIVE))
                    continue;
                effectData.TexCoordPtrs[uv] = (provider.m_Flags & VXCHANNEL_SAMEUV)
                    ? origTexCoordPtr : provider.m_UVs;
                effectData.TexCoordStrides[uv] = (provider.m_Flags & VXCHANNEL_SAMEUV)
                    ? origTexCoordStride : sizeof(Vx2DVector);
                ++uv;
            }
            effectData.Flags = (effectData.Flags & ~CKRST_DP_STAGESMASK) |
                CKRST_DP_STAGE(extraUVCount);
        }

        // Get indices to draw
        CKWORD *indices;
        int indexCount;
        if (group) {
            indices = groupIndices.Begin();
            indexCount = groupIndices.Size();
        } else if (faceIndices) {
            indices = faceIndices->Begin();
            indexCount = faceIndices->Size();
        } else {
            indices = m_FaceVertexIndices.Begin();
            indexCount = m_FaceVertexIndices.Size();
        }
        CK_RENDER_PERF_IF(renderStats,
            ++CKRenderPerfCurrent().MeshChannelPasses;
            ++CKRenderPerfCurrent().ChannelPrimitiveEntries;
            CKRenderPerfCurrent().TotalChannelIndices += (CKDWORD)indexCount;
        );

        CKMeshSetDrawAnnotation(dev, (CKSTRING)"CHANNEL",
                                    ent, this, mat, c, 0,
                                VX_TRIANGLELIST,
                                (CKDWORD)indexCount,
                                (CKDWORD)data->VertexCount);
        {
            CKMeshDrawScope meshDraw(dev, channelData);
            if (!dev->DrawPrimitive(VX_TRIANGLELIST, indices, indexCount, channelData) && group)
                result = 0;
        }

    }

    CK_RENDER_PERF_ADD(renderStats, MeshChannelsUs, CKRenderPerfElapsedUs(perfStart));
    return result;
}

//--------------------------------------------
// CreateRenderGroups - Build material groups for rendering
// IDA: 0x1001f898 (4171 bytes)
//--------------------------------------------
int RCKMesh::CreateRenderGroups() {
    // Set mono-material flag initially and invalidate
    m_Flags |= VXMESH_MONOMATERIAL;
    m_Valid = 0;

    // Reset all existing material groups (IDA: sub_1002A0F0(group, 0))
    for (int i = 0; i < m_MaterialGroups.Size(); i++) {
        ResetMaterialGroup(m_MaterialGroups[i], 0);
    }

    // Clear channel face indices
    for (int c = 0; c < m_MaterialChannels.Size(); c++) {
        if (m_MaterialChannels[c].m_FaceIndices) {
            delete m_MaterialChannels[c].m_FaceIndices;
            m_MaterialChannels[c].m_FaceIndices = nullptr;
        }
    }

    // Reset face channel mask (will trigger rebuild on next render)
    m_FaceChannelMask = 0xFFFF;

    // Check for valid geometry
    int vertexCount = m_Vertices.Size();
    int faceCount = m_Faces.Size();
    if (vertexCount <= 0 || faceCount <= 0) {
        m_Flags |= VXMESH_OPTIMIZED;
        return 0;
    }

    // Allocate temporary tracker array (IDA uses CKMemoryPool(context, vertexCount) and then treats it as CKDWORD[vertexCount])
    CKMemoryPool pool(m_Context, vertexCount);
    CKDWORD *vertexTracker = (CKDWORD *) pool.Mem();

    // Track min/max material indices
    int maxMatIndex = 0;
    // CKFace material ordinals span the full WORD range.
    int minMatIndex = 0x10000;

    // Pointer to face vertex indices
    CKWORD *faceIndices = m_FaceVertexIndices.Begin();

    int matGroupCount = m_MaterialGroups.Size();

    if (matGroupCount >= 31) {
        // For >= 31 material groups, use XBitArray per vertex to track materials
        // Each vertex has a bit array to track which materials it's used by
        XClassArray<XBitArray> vertexMaterialSets;
        vertexMaterialSets.Resize(vertexCount);

        CKFace *facePtr = (CKFace *) m_Faces.Begin();
        for (int faceIdx = 0; faceIdx < faceCount; faceIdx++) {
            int matIdx = facePtr->m_MatIndex;

            // Track min/max
            if (matIdx > maxMatIndex) maxMatIndex = matIdx;
            if (matIdx < minMatIndex) minMatIndex = matIdx;

            // Add face index to material group's face list
            CKWORD faceWord = (CKWORD) faceIdx;
            CKMaterialGroup *group = m_MaterialGroups[matIdx];
            group->m_FaceIndices.PushBack(faceWord);

            // For each of the 3 vertices in this face
            for (int v = 0; v < 3; v++) {
                CKWORD vidx = faceIndices[v];
                XBitArray &bits = vertexMaterialSets[vidx];
                // Check if this material was already added for this vertex
                if (!bits.IsSet(matIdx)) {
                    bits.Set(matIdx);
                    // Increment vertex count for this material group
                    group->m_VertexCount++;
                }
            }

            facePtr++;
            faceIndices += 3;
        }
    } else {
        // For < 31 material groups, use 32-bit mask per vertex
        memset(vertexTracker, 0, vertexCount * sizeof(CKDWORD));

        CKFace *facePtr = (CKFace *) m_Faces.Begin();
        for (int faceIdx = 0; faceIdx < faceCount; faceIdx++) {
            int matIdx = facePtr->m_MatIndex;

            // Track min/max
            if (matIdx > maxMatIndex) maxMatIndex = matIdx;
            if (matIdx < minMatIndex) minMatIndex = matIdx;

            // Add face index to material group's face list
            CKWORD faceWord = (CKWORD) faceIdx;
            CKMaterialGroup *group = m_MaterialGroups[matIdx];
            group->m_FaceIndices.PushBack(faceWord);

            // Bit mask for this material
            CKDWORD matBit = 1 << matIdx;

            // For each of the 3 vertices in this face
            for (int v = 0; v < 3; v++) {
                CKWORD vidx = faceIndices[v];
                // Check if this material was already added for this vertex
                if ((vertexTracker[vidx] & matBit) == 0) {
                    vertexTracker[vidx] |= matBit;
                    // Increment vertex count for this material group
                    group->m_VertexCount++;
                }
            }

            facePtr++;
            faceIndices += 3;
        }
    }

    // Accumulate vertex buffer offsets
    CKDWORD totalVertexOffset = 0;

    // Check if single material (mono-material)
    if (minMatIndex == maxMatIndex) {
        // Single material case - copy all face indices directly
        CKMaterialGroup *group = m_MaterialGroups[minMatIndex];

        // Resize index array to hold all indices
        CKPrimitiveEntry &entry = group->m_Primitives[0];
        entry.m_Indices.Resize(faceCount * 3);

        // Copy all indices directly
        memcpy(entry.m_Indices.Begin(), m_FaceVertexIndices.Begin(), faceCount * 3 * sizeof(CKWORD));
        entry.m_IndexBufferOffset = -1;

        // Set vertex range for full mesh
        group->m_MinVertexIndex = 0;
        group->m_MaxVertexIndex = vertexCount;
        group->m_VertexCount = vertexCount;
        group->m_BaseVertex = 0;
    } else {
        // Multiple materials - clear mono-material flag
        m_Flags &= ~VXMESH_MONOMATERIAL;

        // Process each material group (build local remap + indices + VBuffer)
        for (int matIdx = 0; matIdx < m_MaterialGroups.Size(); matIdx++) {
            CKMaterialGroup *group = m_MaterialGroups[matIdx];
            if (!group || group->m_VertexCount == 0 || group->m_FaceIndices.Size() == 0)
                continue;

            const int expectedLocalVertexCount = (int) group->m_VertexCount;

            // Per-group remap buffer
            CKVBuffer *vb = new CKVBuffer(expectedLocalVertexCount);
            group->m_RemapData = reinterpret_cast<CKUINTPTR>(vb);
            group->m_VertexCount = 0;

            memset(vertexTracker, 0, vertexCount * sizeof(CKDWORD));

            // Allocate indices for this group
            group->m_Primitives.Resize(1);
            group->m_Primitives[0].m_Type = VX_TRIANGLELIST;
            group->m_Primitives[0].m_IndexBufferOffset = -1;

            const int faceListCount = group->m_FaceIndices.Size();
            // IDA reserves then push-backs indices
            group->m_Primitives[0].m_Indices.Resize(faceListCount * 3);
            group->m_Primitives[0].m_Indices.Resize(0);

            for (int f = 0; f < faceListCount; f++) {
                const int faceIdx = group->m_FaceIndices[f];
                CKWORD *srcIndices = m_FaceVertexIndices.Begin() + faceIdx * 3;

                for (int v = 0; v < 3; v++) {
                    const CKWORD globalIdx = srcIndices[v];
                    if (vertexTracker[globalIdx] == 0) {
                        vertexTracker[globalIdx] = group->m_VertexCount + 1;
                        const int localIdx = (int) group->m_VertexCount;
                        group->m_VertexCount = localIdx + 1;
                        if (vb && localIdx < vb->m_VertexRemap.Size())
                            vb->m_VertexRemap[localIdx] = (int) globalIdx;
                    }

                    group->m_Primitives[0].m_Indices.PushBack((CKWORD) (vertexTracker[globalIdx] - 1));
                }
            }

            // Tighten VBuffer arrays if the earlier unique-count was off
            if (vb && (int) group->m_VertexCount != vb->m_VertexRemap.Size()) {
                vb->Resize((int) group->m_VertexCount);
            }

            group->m_MinVertexIndex = 0;
            group->m_MaxVertexIndex = group->m_VertexCount;
            group->m_BaseVertex = totalVertexOffset;
            totalVertexOffset += group->m_VertexCount;

            if (vb)
                vb->Update(this, 1);
        }
    }

    // Prune invalid groups (IDA keeps index 0)
    if (m_MaterialGroups.Size() > 0) {
        UpdateHasValidPrimitives(m_MaterialGroups[0]);
    }

    int currentIndex = 1;
    for (int idx = 1; idx < m_MaterialGroups.Size();) {
        CKMaterialGroup *group = m_MaterialGroups[idx];
        UpdateHasValidPrimitives(group);

        if (group && group->m_HasValidPrimitives) {
            ++idx;
            ++currentIndex;
            continue;
        }

        if (group) {
            DeleteVBuffer(group);
            delete group;
        }
        m_MaterialGroups.RemoveAt(idx);

        for (int f = 0; f < m_Faces.Size(); f++) {
            if (m_Faces[f].m_MatIndex > currentIndex)
                --m_Faces[f].m_MatIndex;
        }
    }

    // Triangle strip optimization (if enabled)
    if ((m_Flags & VXMESH_STRIPIFY) != 0) {
        for (CKMaterialGroup **it = m_MaterialGroups.Begin(); it < m_MaterialGroups.End(); ++it) {
            CKMaterialGroup *group = *it;
            if (!group)
                continue;

            for (CKPrimitiveEntry *prim = group->m_Primitives.Begin(); prim < group->m_Primitives.End(); ++prim) {
                prim->m_IndexBufferOffset = -1;
                if (prim->m_Type != VX_TRIANGLELIST)
                    continue;
                if (prim->m_Indices.Size() <= 0)
                    continue;

                // Faithful behavior (binary): use NvStripifier::Stripify() to generate strip objects,
                // then NvStripifier::CreateStrips(restartEnabled=1) to emit a connected strip stream.
                // The binary call site uses: Stripify(..., minStripLength=0, cacheSize=16, vertexCount, ...).
                // Note: IDA passes the mesh's global vertex count here (safe upper bound).
                NvStripifier stripifier;
                XArray<NvStripInfo *> strips;
                XArray<CKWORD> outStripIndices;
                CKDWORD outStripCount = 0;

                stripifier.Stripify(
                    prim->m_Indices,
                    /*minStripLength=*/0,
                    /*cacheSize=*/16,
                    /*vertexCount=*/(int)vertexCount,
                    strips);

                stripifier.CreateStrips(
                    strips,
                    outStripIndices,
                    /*restartEnabled=*/true,
                    outStripCount);

                // Binary compares element counts, not byte size.
                if (outStripIndices.Size() > 0 && outStripIndices.Size() < prim->m_Indices.Size()) {
                    prim->m_Type = VX_TRIANGLESTRIP;
                    prim->m_Indices.Swap(outStripIndices);

                    // Binary: calls into RCKRenderManager::m_VertexCacheOptimizer (sub_1002B150)
                    // after a successful strip conversion, passing the vertex cache option value
                    // and a constant 1. The returned float is not used.
                    RCKRenderManager *rm = (RCKRenderManager *) m_Context->GetRenderManager();
                    if (rm) {
                        (void)rm->m_VertexCacheOptimizer.ComputeCacheMetric(prim->m_Indices, rm->m_VertexCache.Value, 1);
                    }
                }

                stripifier.DestroyStrips(strips);
            }
        }
    } else {
        // Vertex cache optimization (if enabled)
        // Binary uses VertexCacheOptimizer stored in RCKRenderManager at offset 0xD0
        RCKRenderManager *rm = (RCKRenderManager *) m_Context->GetRenderManager();
        if (rm && rm->m_VertexCache.Value > 0 && vertexCount > 0) {
            const int cacheSize = rm->m_VertexCache.Value;
            VertexCacheOptimizer &optimizer = rm->m_VertexCacheOptimizer;

            for (CKMaterialGroup **it = m_MaterialGroups.Begin(); it < m_MaterialGroups.End(); ++it) {
                CKMaterialGroup *group = *it;
                if (!group)
                    continue;
                for (CKPrimitiveEntry *prim = group->m_Primitives.Begin(); prim < group->m_Primitives.End(); ++prim) {
                    prim->m_IndexBufferOffset = -1;
                    if (prim->m_Type != VX_TRIANGLELIST)
                        continue;
                    if (prim->m_Indices.Size() <= 0)
                        continue;

                    const int localVertexCount = (int)group->m_VertexCount;
                    const int faceCount = prim->m_Indices.Size() / 3;

                    // Binary: always attempts optimization when enabled.
                    optimizer.Initialize(localVertexCount, faceCount, cacheSize);
                    optimizer.BuildVertexFaceLists(prim->m_Indices);
                    optimizer.ProcessFaces(prim->m_Indices);
                    optimizer.SwapOutput(prim->m_Indices);
                }
            }
        }
    }

    // Mark render groups as built
    m_Flags |= VXMESH_OPTIMIZED;
    return 1;
}

//--------------------------------------------
// UpdateChannelIndices - Update channel face indices
// Builds per-channel index lists for faces that use each material channel
//--------------------------------------------
void RCKMesh::UpdateChannelIndices() {
    if (m_ProgressiveMesh) {
        const int lodCount = m_ProgressiveMesh->m_Reserved;
        for (int c = 0; c < m_MaterialChannels.Size(); ++c) {
            VxMaterialChannel &channel = m_MaterialChannels[c];
            if (!channel.m_FaceIndices)
                channel.m_FaceIndices = new XArray<CKWORD>();
            channel.m_FaceIndices->Clear();
            const CKWORD channelBit = static_cast<CKWORD>(1u << c);
            for (int f = 0; f < m_Faces.Size(); ++f) {
                if (!(m_Faces[f].m_ChannelMask & channelBit))
                    continue;
                CKWORD vertices[3];
                for (int v = 0; v < 3; ++v)
                    vertices[v] = static_cast<CKWORD>(PMGetParentVertexEx(
                        m_ProgressiveMesh, m_FaceVertexIndices[3 * f + v], lodCount));
                if (vertices[0] == vertices[1] || vertices[1] == vertices[2] || vertices[2] == vertices[0])
                    continue;
                for (int v = 0; v < 3; ++v)
                    channel.m_FaceIndices->PushBack(vertices[v]);
            }
        }
        m_FaceChannelMask = 0;
        return;
    }

    // Compute the intersection of all face channel masks
    // (which channel bits are set in ALL faces)
    CKWORD allFacesMask = 0xFFFF;
    for (int i = 0; i < m_Faces.Size(); i++) {
        allFacesMask &= m_Faces[i].m_ChannelMask;
    }

    // Channel bit for iteration
    CKWORD channelBit = 1;

    // Process each material channel
    for (int c = 0; c < m_MaterialChannels.Size(); c++) {
        VxMaterialChannel &channel = m_MaterialChannels[c];

        if ((channelBit & allFacesMask) != 0) {
            // This channel is used by ALL faces - no need for per-channel indices
            // Free the index array if it exists
            if (channel.m_FaceIndices) {
                delete channel.m_FaceIndices;
                channel.m_FaceIndices = nullptr;
            }
        } else if (!channel.m_FaceIndices || (channelBit & m_FaceChannelMask) != 0) {
            // Need to build index list for faces that use this channel

            // Create index array if needed
            if (channel.m_FaceIndices) {
                channel.m_FaceIndices->Clear();
            } else {
                channel.m_FaceIndices = new XArray<CKWORD>();
            }

            // Iterate through faces and collect vertex indices for faces using this channel
            CKWORD *faceIndices = m_FaceVertexIndices.Begin();
            for (int f = 0; f < m_Faces.Size(); f++) {
                if ((channelBit & m_Faces[f].m_ChannelMask) != 0) {
                    // This face uses this channel - add its 3 vertex indices
                    channel.m_FaceIndices->PushBack(faceIndices[0]);
                    channel.m_FaceIndices->PushBack(faceIndices[1]);
                    channel.m_FaceIndices->PushBack(faceIndices[2]);
                }
                faceIndices += 3;
            }
        }

        // Move to next channel bit
        channelBit <<= 1;
    }

    // Clear the face channel mask to indicate indices are up to date
    m_FaceChannelMask = 0;
}

//--------------------------------------------
// CheckHWVertexBuffer - Check and setup hardware vertex buffer
// Returns TRUE if hardware VB was created/updated successfully
//--------------------------------------------
CKDWORD RCKMesh::TextureWrapModeFromMeshFlags(CKDWORD meshFlags) {
    return ((meshFlags & VXMESH_WRAPU) ? VXWRAP_U : 0) |
           ((meshFlags & VXMESH_WRAPV) ? VXWRAP_V : 0);
}

CKBOOL RCKMesh::RequiresWrapAwareHardwareVertexBuffer(CKDWORD meshFlags) {
    return TextureWrapModeFromMeshFlags(meshFlags) != 0;
}

void RCKMesh::ResetHardwareVertexBufferState() {
    m_VertexBufferReady = 0;
    m_VertexBufferWrapAware = FALSE;
    m_VertexBufferDpFlags = 0;
    m_VertexBufferVertexFormat = 0;
    m_VertexBufferStride = 0;
    m_VertexBufferVertexCount = 0;
}

// Creates the interleaved hardware vertex buffer for `vertexCount` vertices of
// `vertexFormat`. Index buffers are 16-bit and absolute, so a
// mesh whose per-group vertex copies exceed 65536 stays on the software path.
CKBOOL RCKMesh::CreateHardwareVertexBuffer(CKRasterizerContext *rst, CKDWORD vertexFormat,
                                           CKDWORD stride, CKDWORD vertexCount) {
    if (vertexCount > 0x10000u) {
        ResetHardwareVertexBufferState();
        return FALSE;
    }

    if (m_VertexBuffer) {
        CKVertexBufferDesc actual;
        if (!rst->GetVertexBufferDesc(m_VertexBuffer, &actual)) {
            m_VertexBuffer = 0;
            ResetHardwareVertexBufferState();
        } else if (actual.m_VertexFormat == vertexFormat &&
                   actual.m_VertexSize == stride &&
                   actual.m_MaxVertexCount >= vertexCount) {
            return TRUE;
        }
    }

    if (m_VertexBuffer &&
        !rst->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER)) {
        m_VertexBufferReady = 0;
        return FALSE;
    }
    m_VertexBuffer = 0;

    CKVertexBufferDesc desc;
    desc.m_Flags = CKRST_VB_VALID | CKRST_VB_WRITEONLY;
    desc.m_VertexFormat = vertexFormat;
    desc.m_MaxVertexCount = vertexCount;
    desc.m_VertexSize = stride;
    desc.m_CurrentVCount = vertexCount;
    if (!rst->CreateVertexBuffer(&desc, nullptr, &m_VertexBuffer)) {
        ResetHardwareVertexBufferState();
        return FALSE;
    }
    return TRUE;
}

CKBOOL RCKMesh::CheckHWVertexBuffer(RCKRenderContext *renderContext,
                                    CKRasterizerContext *rst,
                                    VxDrawPrimitiveData *data) {
    if (!renderContext || renderContext->m_RasterizerContext != rst ||
        !rst || !data || data->VertexCount <= 0)
        return FALSE;

    // Native DefaultRender resets the reuse age on every morph draw and
    // consumes interpolation scratch through software vertices.
    if (m_ProgressiveMesh && m_ProgressiveMesh->m_MorphEnabled)
        return FALSE;

    RCKRenderManager *renderManager = renderContext->m_RenderManager;
    if (!renderManager)
        return FALSE;

    const CKDWORD geometryChangedFlags =
        VXMESH_UV_CHANGED |
        VXMESH_NORMAL_CHANGED |
        VXMESH_COLOR_CHANGED |
        VXMESH_POS_CHANGED;
    CKBOOL indicesChanged = FALSE;
    for (int i = 0; i < m_MaterialGroups.Size() && !indicesChanged; ++i) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        if (!IsRenderableMaterialGroup(group))
            continue;
        for (int p = 0; p < group->m_Primitives.Size(); ++p) {
            if (group->m_Primitives[p].m_IndexBufferOffset < 0) {
                indicesChanged = TRUE;
                break;
            }
        }
    }
    if (indicesChanged)
        renderManager->MeshIndicesChanged(this);

    renderManager->SelectMeshBuffers(this, rst);

    if (m_VertexBuffer) {
        CKVertexBufferDesc actual;
        if (!rst->GetVertexBufferDesc(m_VertexBuffer, &actual)) {
            m_VertexBuffer = 0;
            ResetHardwareVertexBufferState();
        } else if (actual.m_VertexFormat != m_VertexBufferVertexFormat ||
                   actual.m_VertexSize != m_VertexBufferStride ||
                   actual.m_MaxVertexCount < m_VertexBufferVertexCount) {
            m_VertexBufferReady = 0;
        }
    }
    if (m_IndexBuffer) {
        CKIndexBufferDesc actual;
        if (!rst->GetIndexBufferDesc(m_IndexBuffer, &actual)) {
            m_IndexBuffer = 0;
            m_IndexBufferIndexCount = 0;
            m_IndexBufferReady = FALSE;
        } else {
            if (actual.m_MaxIndexCount < m_IndexBufferIndexCount)
                m_IndexBufferReady = FALSE;
            m_IndexBufferIndexCount = actual.m_MaxIndexCount;
        }
    }

    // Public vertex format and the canonical interleaved layout Lock memory uses.
    const CKDWORD vertexFormat = CKRSTVertexFormatFromDrawData(data);
    CKRSTVertexLayout layout;
    const CKDWORD stride = CKRSTGetVertexLayout(vertexFormat, nullptr, &layout);
    if (stride == 0)
        return FALSE;
    const CKDWORD wrapMode = TextureWrapModeFromMeshFlags(m_Flags);
    const CKBOOL wrapAware = RequiresWrapAwareHardwareVertexBuffer(m_Flags) &&
                             layout.TexcoordCount > 0 &&
                             data->TexCoordPtr != nullptr;

    if (wrapAware) {
        CKDWORD totalVertexCount = 0;
        for (int i = 0; i < m_MaterialGroups.Size(); i++) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (!IsRenderableMaterialGroup(group))
                continue;
            const CKDWORD sourceVertexCount = group->m_RemapData && group->m_VertexCount > 0
                ? group->m_VertexCount : (CKDWORD)data->VertexCount;
            if (!CKMeshGroupIndicesFit(group, sourceVertexCount)) {
                m_VertexBufferReady = 0;
                m_IndexBufferReady = FALSE;
                m_VertexBufferWrapAware = FALSE;
                return FALSE;
            }
            for (int p = 0; p < group->m_Primitives.Size(); p++) {
                CKPrimitiveEntry *prim = &group->m_Primitives[p];
                if (prim->m_Type != VX_TRIANGLELIST) {
                    m_VertexBufferReady = 0;
                    m_VertexBufferWrapAware = FALSE;
                    return FALSE;
                }
                if (!CKMeshAccumulateCount((CKDWORD)(prim->m_Indices.Size() / 3) * 3, 0x10000u, totalVertexCount)) {
                    m_VertexBufferReady = 0;
                    m_IndexBufferReady = FALSE;
                    m_VertexBufferWrapAware = FALSE;
                    return FALSE;
                }
            }
        }

        if (totalVertexCount == 0)
            return FALSE;

        const CKBOOL geometryChanged = (m_Flags & geometryChangedFlags) != 0;

        if (!m_VertexBufferWrapAware)
            m_IndexBufferReady = FALSE;

        if (m_VertexBufferReady != 0 &&
            m_VertexBufferWrapAware &&
            m_IndexBufferReady && m_IndexBuffer &&
            m_IndexBufferIndexCount >= totalVertexCount &&
            !geometryChanged &&
            m_VertexBufferDpFlags == data->Flags &&
            m_VertexBufferVertexFormat == vertexFormat &&
            m_VertexBufferStride == stride &&
            m_VertexBufferVertexCount == totalVertexCount) {
            return TRUE;
        }

        CKWORD *ibData = (CKWORD *)VxMalloc(totalVertexCount * sizeof(CKWORD));
        if (!ibData) {
            m_VertexBufferReady = 0;
            m_VertexBufferWrapAware = FALSE;
            return FALSE;
        }
        if (!CreateHardwareVertexBuffer(rst, vertexFormat, stride, totalVertexCount)) {
            VxFree(ibData);
            return FALSE;
        }
        CKBYTE *vbData = (CKBYTE *)rst->LockVertexBuffer(m_VertexBuffer, 0, totalVertexCount, CKRST_LOCK_DISCARD);
        if (!vbData) {
            VxFree(ibData);
            if (rst->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER))
                m_VertexBuffer = 0;
            ResetHardwareVertexBufferState();
            return FALSE;
        }

        CKDWORD outVertex = 0;
        CKDWORD outIndex = 0;
        for (int i = 0; i < m_MaterialGroups.Size(); i++) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (!IsRenderableMaterialGroup(group))
                continue;

            VxDrawPrimitiveData groupData = *data;
            if (group->m_RemapData && group->m_VertexCount > 0) {
                CKVBuffer *vb = GetVBuffer(group);
                if (!vb) {
                    rst->UnlockVertexBuffer(m_VertexBuffer);
                    VxFree(ibData);
                    if (rst->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER))
                        m_VertexBuffer = 0;
                    ResetHardwareVertexBufferState();
                    return FALSE;
                }
                vb->Update(this, 0);
                if (vb->m_Vertices.Size() < (int)group->m_VertexCount ||
                    vb->m_Colors.Size() < (int)group->m_VertexCount) {
                    rst->UnlockVertexBuffer(m_VertexBuffer);
                    VxFree(ibData);
                    if (rst->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER))
                        m_VertexBuffer = 0;
                    ResetHardwareVertexBufferState();
                    return FALSE;
                }

                VxVertex *remappedVerts = vb->m_Vertices.Begin();
                VxColors *remappedColors = vb->m_Colors.Begin();
                groupData.VertexCount = group->m_VertexCount;
                groupData.PositionPtr = &remappedVerts[0].m_Position;
                groupData.NormalPtr = &remappedVerts[0].m_Normal;
                groupData.TexCoordPtr = &remappedVerts[0].m_UV;
                groupData.ColorPtr = data->ColorPtr ? &remappedColors[0].Color : nullptr;
                groupData.SpecularColorPtr = data->SpecularColorPtr ? &remappedColors[0].Specular : nullptr;
                groupData.PositionStride = sizeof(VxVertex);
                groupData.NormalStride = sizeof(VxVertex);
                groupData.TexCoordStride = sizeof(VxVertex);
                groupData.ColorStride = sizeof(VxColors);
                groupData.SpecularColorStride = sizeof(VxColors);
                for (int j = 0; j < m_ActiveTextureChannels.Size() && j < CKRST_MAX_STAGES - 1; ++j) {
                    const int channelIndex = m_ActiveTextureChannels[j];
                    Vx2DVector *uvs = nullptr;
                    if (channelIndex >= 0 && channelIndex < vb->m_UVs.Size() &&
                        vb->m_UVs[channelIndex].Size() == (int)group->m_VertexCount)
                        uvs = vb->m_UVs[channelIndex].Begin();
                    groupData.TexCoordPtrs[j] = uvs;
                    groupData.TexCoordStrides[j] = sizeof(Vx2DVector);
                }
            }

            group->m_BaseVertex = 0;
            for (int p = 0; p < group->m_Primitives.Size(); p++) {
                CKPrimitiveEntry *prim = &group->m_Primitives[p];
                prim->m_IndexBufferOffset = outIndex;
                const CKDWORD triIndexCount = (prim->m_Indices.Size() / 3) * 3;
                for (CKDWORD idx = 0; idx < triIndexCount; idx += 3) {
                    CKWORD srcIndex[3] = {
                        prim->m_Indices[idx],
                        prim->m_Indices[idx + 1],
                        prim->m_Indices[idx + 2],
                    };
                    float uv[3][2];
                    for (int j = 0; j < 3; ++j) {
                        uv[j][0] = 0.0f;
                        uv[j][1] = 0.0f;
                        memcpy(uv[j], (CKBYTE *)groupData.TexCoordPtr + srcIndex[j] * groupData.TexCoordStride, 8);
                    }
                    CKRSTAdjustTriangleWrapTexcoords(uv, wrapMode);

                    for (int j = 0; j < 3; ++j) {
                        CKRSTPackVertex(layout, vbData, outVertex, &groupData, srcIndex[j], uv[j]);
                        ibData[outIndex++] = (CKWORD)outVertex;
                        ++outVertex;
                    }
                }
            }
        }
        if (!rst->UnlockVertexBuffer(m_VertexBuffer)) {
            VxFree(ibData);
            if (rst->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER))
                m_VertexBuffer = 0;
            ResetHardwareVertexBufferState();
            return FALSE;
        }

        m_VertexBufferDpFlags = data->Flags;
        m_VertexBufferVertexFormat = vertexFormat;
        m_VertexBufferStride = stride;
        m_VertexBufferVertexCount = totalVertexCount;
        m_VertexBufferWrapAware = TRUE;
        m_VertexBufferReady = 0;

        if (!m_IndexBuffer || m_IndexBufferIndexCount < totalVertexCount) {
            if (m_IndexBuffer &&
                !rst->DeleteObject(m_IndexBuffer, CKRST_OBJ_INDEXBUFFER)) {
                m_IndexBufferReady = FALSE;
                VxFree(ibData);
                return FALSE;
            }
            m_IndexBuffer = 0;
            m_IndexBufferReady = FALSE;

            CKIndexBufferDesc ibDesc;
            ibDesc.m_Flags = CKRST_VB_VALID | CKRST_VB_WRITEONLY | CKRST_VB_SHARED;
            ibDesc.m_MaxIndexCount = totalVertexCount;
            ibDesc.m_CurrentICount = totalVertexCount;
            if (!rst->CreateIndexBuffer(&ibDesc, ibData, &m_IndexBuffer)) {
                m_IndexBufferIndexCount = 0;
                VxFree(ibData);
                return FALSE;
            }
            m_IndexBufferIndexCount = totalVertexCount;
        } else if (!m_IndexBufferReady) {
            CKWORD *dst = static_cast<CKWORD *>(rst->LockIndexBuffer(
                m_IndexBuffer, 0, totalVertexCount, CKRST_LOCK_DISCARD));
            if (!dst) {
                VxFree(ibData);
                return FALSE;
            }
            memcpy(dst, ibData, totalVertexCount * sizeof(CKWORD));
            if (!rst->UnlockIndexBuffer(m_IndexBuffer)) {
                VxFree(ibData);
                return FALSE;
            }
        }

        VxFree(ibData);
        m_IndexBufferReady = TRUE;
        m_VertexBufferReady = 1;
        return TRUE;
    }

    if (m_VertexBufferWrapAware) {
        m_VertexBufferReady = 0;
        m_IndexBufferReady = FALSE;
    }
    m_VertexBufferWrapAware = FALSE;

    // Count total vertices needed
    CKDWORD totalVertexCount = 0;
    CKBOOL hasRemappedVertices = FALSE;
    CKBOOL hasDirectVertices = FALSE;

    for (int i = 0; i < m_MaterialGroups.Size(); i++) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        if (!IsRenderableMaterialGroup(group))
            continue;
        if (group->m_RemapData && group->m_VertexCount > 0) {
            if (!CKMeshGroupIndicesFit(group, group->m_VertexCount) ||
                !CKMeshAccumulateCount(group->m_VertexCount, 0x10000u, totalVertexCount)) {
                m_VertexBufferReady = 0;
                m_IndexBufferReady = FALSE;
                return FALSE;
            }
            hasRemappedVertices = TRUE;
        } else {
            if (!CKMeshGroupIndicesFit(group, (CKDWORD)data->VertexCount)) {
                m_VertexBufferReady = 0;
                m_IndexBufferReady = FALSE;
                return FALSE;
            }
            hasDirectVertices = TRUE;
        }
    }
    if (hasDirectVertices && !CKMeshAccumulateCount((CKDWORD)data->VertexCount, 0x10000u, totalVertexCount)) {
        m_VertexBufferReady = 0;
        m_IndexBufferReady = FALSE;
        return FALSE;
    }

    if (totalVertexCount == 0)
        return FALSE;

    CKBOOL needsIndexBuffer = FALSE;
    for (int i = 0; i < m_MaterialGroups.Size() && !needsIndexBuffer; i++) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        if (!IsRenderableMaterialGroup(group))
            continue;
        for (int p = 0; p < group->m_Primitives.Size(); p++) {
            if (group->m_Primitives[p].m_Indices.Size() > 0) {
                needsIndexBuffer = TRUE;
                break;
            }
        }
    }

    const CKBOOL geometryChanged = (m_Flags & geometryChangedFlags) != 0;

    // If buffer is up to date for this exact format, just check index buffer and return.
    if (m_VertexBufferReady != 0 &&
        !geometryChanged &&
        m_VertexBufferDpFlags == data->Flags &&
        m_VertexBufferVertexFormat == vertexFormat &&
        m_VertexBufferStride == stride &&
        m_VertexBufferVertexCount == totalVertexCount) {
        RCKRenderManager *rm = (RCKRenderManager *)m_Context->GetRenderManager();
        if (needsIndexBuffer) {
            if (!CheckHWIndexBuffer(rst))
                return FALSE;
        } else if (rm->m_UseIndexBuffers.Value) {
            CheckHWIndexBuffer(rst);
        }
        return TRUE;
    }

    if (!CreateHardwareVertexBuffer(rst, vertexFormat, stride, totalVertexCount))
        return FALSE;
    CKBYTE *vbData = (CKBYTE *)rst->LockVertexBuffer(m_VertexBuffer, 0, totalVertexCount, CKRST_LOCK_DISCARD);
    if (!vbData) {
        if (rst->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER))
            m_VertexBuffer = 0;
        ResetHardwareVertexBufferState();
        return FALSE;
    }

    CKDWORD currentOffset = 0;

    // Copy direct vertices first (shared by non-remapped groups)
    if (hasDirectVertices) {
        CKDWORD count = data->VertexCount;
        CKRSTPackVertices(layout, vbData + (size_t)currentOffset * stride, count, data);
        currentOffset += count;
    }

    // Copy remapped vertices for each material group
    if (hasRemappedVertices) {
        for (int i = 0; i < m_MaterialGroups.Size(); i++) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (!IsRenderableMaterialGroup(group))
                continue;
            if (!group->m_RemapData) {
                if (group->m_BaseVertex != 0)
                    m_IndexBufferReady = FALSE;
                group->m_BaseVertex = 0;
                continue;
            }

            CKVBuffer *vb = GetVBuffer(group);
            if (!vb || group->m_VertexCount <= 0) {
                if (group->m_BaseVertex != 0)
                    m_IndexBufferReady = FALSE;
                group->m_BaseVertex = 0;
                continue;
            }

            vb->Update(this, 0);

            if (vb->m_Vertices.Size() < (int)group->m_VertexCount ||
                vb->m_Colors.Size() < (int)group->m_VertexCount) {
                if (group->m_BaseVertex != 0)
                    m_IndexBufferReady = FALSE;
                group->m_BaseVertex = 0;
                continue;
            }

            VxVertex *remappedVerts = vb->m_Vertices.Begin();
            VxColors *remappedColors = vb->m_Colors.Begin();

            if (group->m_BaseVertex != currentOffset)
                m_IndexBufferReady = FALSE;
            group->m_BaseVertex = currentOffset;

            VxDrawPrimitiveData remapData = *data;
            remapData.VertexCount = group->m_VertexCount;
            remapData.PositionPtr = &remappedVerts[0].m_Position;
            remapData.NormalPtr = &remappedVerts[0].m_Normal;
            remapData.TexCoordPtr = &remappedVerts[0].m_UV;
            remapData.ColorPtr = data->ColorPtr ? &remappedColors[0].Color : nullptr;
            remapData.SpecularColorPtr = data->SpecularColorPtr ? &remappedColors[0].Specular : nullptr;
            remapData.PositionStride = sizeof(VxVertex);
            remapData.NormalStride = sizeof(VxVertex);
            remapData.TexCoordStride = sizeof(VxVertex);
            remapData.ColorStride = sizeof(VxColors);
            remapData.SpecularColorStride = sizeof(VxColors);

            for (int j = 0; j < m_ActiveTextureChannels.Size(); ++j) {
                const int channelIdx = m_ActiveTextureChannels[j];
                Vx2DVector *channelUVs = nullptr;
                if (channelIdx >= 0 && channelIdx < vb->m_UVs.Size() &&
                    vb->m_UVs[channelIdx].Size() == (int)group->m_VertexCount) {
                    channelUVs = vb->m_UVs[channelIdx].Begin();
                }
                if (j < CKRST_MAX_STAGES - 1) {
                    remapData.TexCoordPtrs[j] = channelUVs;
                    remapData.TexCoordStrides[j] = sizeof(Vx2DVector);
                }
            }
            CKRSTPackVertices(layout, vbData + (size_t)currentOffset * stride, group->m_VertexCount, &remapData);
            currentOffset += group->m_VertexCount;
        }
    }
    if (!rst->UnlockVertexBuffer(m_VertexBuffer)) {
        if (rst->DeleteObject(m_VertexBuffer, CKRST_OBJ_VERTEXBUFFER))
            m_VertexBuffer = 0;
        ResetHardwareVertexBufferState();
        return FALSE;
    }

    m_VertexBufferDpFlags = data->Flags;
    m_VertexBufferVertexFormat = vertexFormat;
    m_VertexBufferStride = stride;
    m_VertexBufferVertexCount = totalVertexCount;
    m_VertexBufferReady = 1;

    // Check if we should create index buffer
    RCKRenderManager *rm = (RCKRenderManager *)m_Context->GetRenderManager();
    if (needsIndexBuffer) {
        if (!CheckHWIndexBuffer(rst))
            return FALSE;
    } else if (rm->m_UseIndexBuffers.Value) {
        CheckHWIndexBuffer(rst);
    }

    return TRUE;
}

//--------------------------------------------
// CheckHWIndexBuffer - Check and setup hardware index buffer
// Returns TRUE if hardware IB was created/updated successfully
//--------------------------------------------
CKBOOL RCKMesh::CheckHWIndexBuffer(CKRasterizerContext *rst) {
    CK_CONTEXT_DIAGNOSTIC_SCOPE(m_Context);
    if (!rst)
        return FALSE;

    if (m_IndexBuffer) {
        CKIndexBufferDesc actual;
        if (!rst->GetIndexBufferDesc(m_IndexBuffer, &actual)) {
            m_IndexBuffer = 0;
            m_IndexBufferIndexCount = 0;
            m_IndexBufferReady = FALSE;
        } else {
            if (actual.m_MaxIndexCount < m_IndexBufferIndexCount)
                m_IndexBufferReady = FALSE;
            m_IndexBufferIndexCount = actual.m_MaxIndexCount;
        }
    }

    CKBOOL needUpdate = !m_IndexBufferReady;
    CKDWORD totalIndexCount = 0;

    // Count total indices needed and check if any group needs update
    for (int i = 0; i < m_MaterialGroups.Size(); i++) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        if (!IsRenderableMaterialGroup(group))
            continue;

        // Iterate through primitive entries
        for (int p = 0; p < group->m_Primitives.Size(); p++) {
            CKPrimitiveEntry *prim = &group->m_Primitives[p];
            const CKDWORD indexCount = (CKDWORD)prim->m_Indices.Size();
            if (!CKMeshAccumulateCount(indexCount, 0x3fffffffu, totalIndexCount)) {
                m_IndexBufferReady = FALSE;
                return FALSE;
            }
            for (CKDWORD index = 0; index < indexCount; ++index) {
                const CKDWORD value = prim->m_Indices[index];
                if (group->m_BaseVertex > 0xffffu - value ||
                    group->m_BaseVertex + value >= m_VertexBufferVertexCount) {
                    m_IndexBufferReady = FALSE;
                    return FALSE;
                }
            }
            if (prim->m_IndexBufferOffset < 0) {
                needUpdate = TRUE;
            }
        }
    }

    if (totalIndexCount == 0) {
        m_IndexBufferReady = TRUE;
        return TRUE;
    }

    CKBOOL needResize = !m_IndexBuffer ||
                        (m_IndexBufferIndexCount < totalIndexCount);

    if (needResize) {
        if (m_IndexBuffer &&
            !rst->DeleteObject(m_IndexBuffer, CKRST_OBJ_INDEXBUFFER)) {
            m_IndexBufferReady = FALSE;
            return FALSE;
        }
        m_IndexBuffer = 0;
        m_IndexBufferReady = FALSE;

        CKIndexBufferDesc newDesc;
        newDesc.m_Flags = CKRST_VB_VALID | CKRST_VB_WRITEONLY | CKRST_VB_SHARED;
        newDesc.m_MaxIndexCount = totalIndexCount;
        newDesc.m_CurrentICount = totalIndexCount;

        if (!rst->CreateIndexBuffer(&newDesc, nullptr, &m_IndexBuffer)) {
            // Failed to create index buffer - mark all primitives as software
            for (int i = 0; i < m_MaterialGroups.Size(); i++) {
                CKMaterialGroup *group = m_MaterialGroups[i];
                if (!IsRenderableMaterialGroup(group))
                    continue;
                for (int p = 0; p < group->m_Primitives.Size(); p++) {
                    group->m_Primitives[p].m_IndexBufferOffset = -1;
                }
            }
            m_IndexBufferIndexCount = 0;
            m_IndexBufferReady = FALSE;
            return FALSE;
        }
        m_IndexBufferIndexCount = totalIndexCount;
        m_IndexBufferReady = FALSE;
        needUpdate = TRUE;
    }

    if (!needUpdate)
        return TRUE;

    // Fill the index buffer through Lock / Unlock
    CKWORD *ibData = (CKWORD *)rst->LockIndexBuffer(m_IndexBuffer, 0, totalIndexCount, CKRST_LOCK_DISCARD);
    if (!ibData) {
        for (int i = 0; i < m_MaterialGroups.Size(); i++) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (!IsRenderableMaterialGroup(group))
                continue;
            for (int p = 0; p < group->m_Primitives.Size(); p++) {
                group->m_Primitives[p].m_IndexBufferOffset = -1;
            }
        }
        m_IndexBufferIndexCount = 0;
        m_IndexBufferReady = FALSE;
        return FALSE;
    }

    CKDWORD currentOffset = 0;
    int &s_indexRangeLogCount = CKRenderContextLogLimits().IndexRange;

    // Copy indices for each material group
    for (int i = 0; i < m_MaterialGroups.Size(); i++) {
        CKMaterialGroup *group = m_MaterialGroups[i];
        if (!IsRenderableMaterialGroup(group))
            continue;
        for (int p = 0; p < group->m_Primitives.Size(); p++) {
            CKPrimitiveEntry *prim = &group->m_Primitives[p];

            // Set the index buffer offset for this primitive
            prim->m_IndexBufferOffset = currentOffset;

            // Copy indices
            CKDWORD indexCount = prim->m_Indices.Size();
            if (indexCount > 0) {
                CKWORD maxIndex = 0;
                for (CKDWORD idx = 0; idx < indexCount; ++idx) {
                    CKWORD value = prim->m_Indices[idx];
                    if (value > maxIndex)
                        maxIndex = value;
                }
#if CKRE_ENABLE_MESH_DIAGNOSTICS
                const bool logHwIndexRanges = CKRenderDiagnosticsSettings(m_Context).MeshLog.HardwareIndexRanges;
#else
                const bool logHwIndexRanges = false;
#endif
                if (logHwIndexRanges &&
                    s_indexRangeLogCount < 16) {
                    CK_LOG_FMT("Mesh",
                               "HW IB range #%d: group=%d base=%u verts=%u start=%u count=%u maxIndex=%u remap=%u",
                               s_indexRangeLogCount, i, group->m_BaseVertex, group->m_VertexCount,
                               prim->m_IndexBufferOffset, indexCount, maxIndex,
                               group->m_RemapData ? 1u : 0u);
                    ++s_indexRangeLogCount;
                }
                // Absolute indices: the group's vertices start at m_BaseVertex.
                const CKDWORD baseVertex = group->m_BaseVertex;
                for (CKDWORD idx = 0; idx < indexCount; ++idx)
                    ibData[idx] = (CKWORD) (prim->m_Indices[idx] + baseVertex);
                ibData += indexCount;
                currentOffset += indexCount;
            }
        }
    }

    if (!rst->UnlockIndexBuffer(m_IndexBuffer)) {
        for (int i = 0; i < m_MaterialGroups.Size(); i++) {
            CKMaterialGroup *group = m_MaterialGroups[i];
            if (!IsRenderableMaterialGroup(group))
                continue;
            for (int p = 0; p < group->m_Primitives.Size(); p++) {
                group->m_Primitives[p].m_IndexBufferOffset = -1;
            }
        }
        m_IndexBufferReady = FALSE;
        return FALSE;
    }

    m_IndexBufferReady = TRUE;
    return TRUE;
}

// IDA: 0x100268d9
// Pick2D tests if a 2D screen point intersects any lines in the mesh
CKBOOL RCKMesh::Pick2D(const Vx2DVector &pt, VxIntersectionDesc *desc, RCKRenderContext *rc, RCK3dEntity *ent) {
    int vertexCount = m_Vertices.Size();
    if (vertexCount == 0)
        return FALSE;

    int lineCount = GetLineCount();
    if (lineCount == 0)
        return FALSE;

    // Transform all vertices to screen space
    XClassArray<VxVector4> screenVertices;
    screenVertices.Resize(vertexCount);

    VxTransformData transformData;
    transformData.ClipFlags = 0;
    transformData.InStride = sizeof(VxVertex);
    transformData.InVertices = m_Vertices.Begin();
    transformData.OutStride = 0;
    transformData.OutVertices = nullptr;
    transformData.ScreenStride = sizeof(VxVector4);
    transformData.ScreenVertices = screenVertices.Begin();

    rc->TransformVertices(vertexCount, &transformData, (CK3dEntity *) ent);

    // Initialize search threshold
    float threshold = 100.0f;

    // Initialize result if provided
    // Match IDA at 0x100269dd
    if (desc) {
        desc->IntersectionPoint = VxVector(0, 0, 0);
        desc->IntersectionNormal = VxVector(0, 0, 0);
        desc->TexU = 0.0f;
        desc->TexV = 0.0f;
        desc->Distance = -1.0f;
        desc->FaceIndex = 0;
    }

    // Get line indices pointer
    CKWORD *lineIndices = m_LineIndices.Begin();

    // Test each line
    for (int i = 0; i < lineCount; ++i) {
        CKWORD idx0 = lineIndices[0];
        CKWORD idx1 = lineIndices[1];

        // Get screen positions of line endpoints
        float x0 = screenVertices[idx0].x;
        float y0 = screenVertices[idx0].y;
        float x1 = screenVertices[idx1].x;
        float y1 = screenVertices[idx1].y;

        // Line direction vector
        float dx = x1 - x0;
        float dy = y1 - y0;

        // Vector from first endpoint to pick point
        float px = pt.x - x0;
        float py = pt.y - y0;

        // Project pick point onto line
        float dot1 = dx * px + dy * py;
        float dot2 = (pt.x - x1) * dx + (pt.y - y1) * dy;

        // Check if projection falls between endpoints
        if (dot1 >= 0.0f && dot2 < 0.0f) {
            // Calculate squared perpendicular distance
            float cross = dx * py - dy * px;
            float lengthSq = dx * dx + dy * dy;
            float distSq = (cross * cross) / lengthSq;

            // Check if within threshold
            if (distSq <= threshold) {
                // Calculate interpolation parameter with perspective correction
                float t = dot1 / lengthSq;

                float w0 = screenVertices[idx0].w;
                float w1 = screenVertices[idx1].w;
                float invW0 = 1.0f / w0;
                float invW1 = 1.0f / w1;

                // Perspective-correct interpolation
                t = (t * invW0) / ((invW0 - invW1) * t + invW1);

                // Get world positions of line endpoints
                VxVertex *v0 = &m_Vertices[idx0];
                VxVertex *v1 = &m_Vertices[idx1];

                // Interpolate intersection point in object space
                VxVector interpPt;
                interpPt.x = v0->m_Position.x + t * (v1->m_Position.x - v0->m_Position.x);
                interpPt.y = v0->m_Position.y + t * (v1->m_Position.y - v0->m_Position.y);
                interpPt.z = v0->m_Position.z + t * (v1->m_Position.z - v0->m_Position.z);

                // Store result - IDA only writes IntersectionPoint (via Sprite field offset)
                // Object is left unchanged (not initialized by this function)
                if (desc) {
                    desc->IntersectionPoint = interpPt;
                }

                return TRUE;
            }
        }

        lineIndices += 2;
    }

    return FALSE;
}
