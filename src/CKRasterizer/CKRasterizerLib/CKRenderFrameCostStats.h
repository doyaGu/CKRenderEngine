#ifndef CK_RENDER_FRAME_COST_STATS_H
#define CK_RENDER_FRAME_COST_STATS_H

#include "CKRenderConfig.h"
#include "CKTypes.h"

#include "CKRenderDiagnostics.h"

#if CKRE_ENABLE_FRAME_COST_STATS

double CKRenderFrameCostNow();
double CKRenderFrameCostElapsedUs(double start);

CKBOOL CKRenderFrameCostStatsEnabled();
CKBOOL CKRenderFrameCostStatsIsCollecting();
CKBOOL CKRenderFrameCostStatsWantsPlayerTiming();
void CKRenderFrameCostStatsBeginRenderFrame(CKDWORD entities3D, CKDWORD entities2D, CKDWORD cameras,
                                            CKDWORD lights);
void CKRenderFrameCostStatsEndRenderFrame();
void CKRenderFrameCostStatsAddPlayerTiming(double updateUs, double inputUs, double processUs,
                                           double renderUs, CKBOOL processRan, CKBOOL renderRan);
void CKRenderFrameCostStatsAddSection(CKRenderFrameCostSection section, double us);
void CKRenderFrameCostStatsAddDrawPrimitive();
void CKRenderFrameCostStatsAddViewportSet();
void CKRenderFrameCostStatsAddMaterialSet(CKBOOL noOpCandidate, CKBOOL skipped, CKBOOL dirtyMiss);
void CKRenderFrameCostStatsAddMeshRender();
void CKRenderFrameCostStatsAddMeshDefault();
void CKRenderFrameCostStatsAddMeshGroup();
void CKRenderFrameCostStatsAdd2DEntityRender();
void CKRenderFrameCostStatsAdd2DEntityUpdateExtents();
void CKRenderFrameCostStatsAdd2DEntityDraw();
void CKRenderFrameCostStatsAddSpriteDraw();
void CKRenderFrameCostStatsAddDrawPrimitiveSanitize();
void CKRenderFrameCostStatsAddTransientPrepare(CKDWORD vertexBytes, CKDWORD indexBytes,
                                               CKBOOL fanToListConversion);
void CKRenderFrameCostStatsAddPrimitiveSubmit();
void CKRenderFrameCostStatsAddMeshSubmit();
void CKRenderFrameCostStatsAddSubmittedDraw();
void CKRenderFrameCostStatsCopySnapshot(CKRenderFrameCostStatsSnapshot *snapshot);
void CKRenderFrameCostStatsResetForTests();
void CKRenderFrameCostStatsSetOutputEnabledForTests(CKBOOL enabled);

#define CK_FRAME_COST_NOW() CKRenderFrameCostNow()
#define CK_FRAME_COST_ELAPSED_US(Start) CKRenderFrameCostElapsedUs(Start)
#define CK_FRAME_COST_IS_COLLECTING() CKRenderFrameCostStatsIsCollecting()
#define CK_FRAME_COST_BEGIN_RENDER_FRAME(Entities3D, Entities2D, Cameras, Lights)                          \
    CKRenderFrameCostStatsBeginRenderFrame((Entities3D), (Entities2D), (Cameras), (Lights))
#define CK_FRAME_COST_END_RENDER_FRAME() CKRenderFrameCostStatsEndRenderFrame()
#define CK_FRAME_COST_ADD_SECTION(Section, Us) CKRenderFrameCostStatsAddSection((Section), (Us))
#define CK_FRAME_COST_ADD_DRAW_PRIMITIVE() CKRenderFrameCostStatsAddDrawPrimitive()
#define CK_FRAME_COST_ADD_VIEWPORT_SET() CKRenderFrameCostStatsAddViewportSet()
#define CK_FRAME_COST_ADD_MATERIAL_SET(NoOpCandidate, Skipped, DirtyMiss)                                  \
    CKRenderFrameCostStatsAddMaterialSet((NoOpCandidate), (Skipped), (DirtyMiss))
#define CK_FRAME_COST_ADD_MESH_RENDER() CKRenderFrameCostStatsAddMeshRender()
#define CK_FRAME_COST_ADD_MESH_DEFAULT() CKRenderFrameCostStatsAddMeshDefault()
#define CK_FRAME_COST_ADD_MESH_GROUP() CKRenderFrameCostStatsAddMeshGroup()
#define CK_FRAME_COST_ADD_2D_ENTITY_RENDER() CKRenderFrameCostStatsAdd2DEntityRender()
#define CK_FRAME_COST_ADD_2D_ENTITY_UPDATE_EXTENTS() CKRenderFrameCostStatsAdd2DEntityUpdateExtents()
#define CK_FRAME_COST_ADD_2D_ENTITY_DRAW() CKRenderFrameCostStatsAdd2DEntityDraw()
#define CK_FRAME_COST_ADD_SPRITE_DRAW() CKRenderFrameCostStatsAddSpriteDraw()
#define CK_FRAME_COST_ADD_DRAW_PRIMITIVE_SANITIZE() CKRenderFrameCostStatsAddDrawPrimitiveSanitize()
#define CK_FRAME_COST_ADD_TRANSIENT_PREPARE(VertexBytes, IndexBytes, FanToListConversion)                  \
    CKRenderFrameCostStatsAddTransientPrepare((VertexBytes), (IndexBytes), (FanToListConversion))
#define CK_FRAME_COST_ADD_PRIMITIVE_SUBMIT() CKRenderFrameCostStatsAddPrimitiveSubmit()
#define CK_FRAME_COST_ADD_MESH_SUBMIT() CKRenderFrameCostStatsAddMeshSubmit()
#define CK_FRAME_COST_ADD_SUBMITTED_DRAW() CKRenderFrameCostStatsAddSubmittedDraw()
#define CK_FRAME_COST_DECLARE_COLLECTING(Name) const CKBOOL Name = CK_FRAME_COST_IS_COLLECTING()
#define CK_FRAME_COST_DECLARE_SECTION_START(Name, Collecting)                                              \
    double Name = (Collecting) ? CK_FRAME_COST_NOW() : 0.0
#define CK_FRAME_COST_RESTART_SECTION(Name, Collecting)                                                    \
    do {                                                                                                   \
        (Name) = (Collecting) ? CK_FRAME_COST_NOW() : 0.0;                                                 \
    } while (0)
#define CK_FRAME_COST_ADD_SECTION_FROM_START(Section, Start)                                               \
    do {                                                                                                   \
        if ((Start) > 0.0)                                                                                 \
            CK_FRAME_COST_ADD_SECTION((Section), CK_FRAME_COST_ELAPSED_US(Start));                         \
    } while (0)

#else

inline double CKRenderFrameCostNow()
{
    return 0.0;
}

inline double CKRenderFrameCostElapsedUs(double)
{
    return 0.0;
}

inline CKBOOL CKRenderFrameCostStatsEnabled()
{
    return FALSE;
}

inline CKBOOL CKRenderFrameCostStatsIsCollecting()
{
    return FALSE;
}

inline CKBOOL CKRenderFrameCostStatsWantsPlayerTiming()
{
    return FALSE;
}

inline void CKRenderFrameCostStatsBeginRenderFrame(CKDWORD, CKDWORD, CKDWORD, CKDWORD)
{}

inline void CKRenderFrameCostStatsEndRenderFrame()
{}

inline void CKRenderFrameCostStatsAddPlayerTiming(double, double, double, double, CKBOOL, CKBOOL)
{}

inline void CKRenderFrameCostStatsAddSection(CKRenderFrameCostSection, double)
{}

inline void CKRenderFrameCostStatsAddDrawPrimitive()
{}

inline void CKRenderFrameCostStatsAddViewportSet()
{}

inline void CKRenderFrameCostStatsAddMaterialSet(CKBOOL, CKBOOL, CKBOOL)
{}

inline void CKRenderFrameCostStatsAddMeshRender()
{}

inline void CKRenderFrameCostStatsAddMeshDefault()
{}

inline void CKRenderFrameCostStatsAddMeshGroup()
{}

inline void CKRenderFrameCostStatsAdd2DEntityRender()
{}

inline void CKRenderFrameCostStatsAdd2DEntityUpdateExtents()
{}

inline void CKRenderFrameCostStatsAdd2DEntityDraw()
{}

inline void CKRenderFrameCostStatsAddSpriteDraw()
{}

inline void CKRenderFrameCostStatsAddDrawPrimitiveSanitize()
{}

inline void CKRenderFrameCostStatsAddTransientPrepare(CKDWORD, CKDWORD, CKBOOL)
{}

inline void CKRenderFrameCostStatsAddPrimitiveSubmit()
{}

inline void CKRenderFrameCostStatsAddMeshSubmit()
{}

inline void CKRenderFrameCostStatsAddSubmittedDraw()
{}

inline void CKRenderFrameCostStatsCopySnapshot(CKRenderFrameCostStatsSnapshot *snapshot)
{
    if (snapshot) {
        CKRenderFrameCostStatsSnapshot empty = {};
        *snapshot = empty;
    }
}

inline void CKRenderFrameCostStatsResetForTests()
{}

inline void CKRenderFrameCostStatsSetOutputEnabledForTests(CKBOOL)
{}

#define CK_FRAME_COST_NOW() 0.0
#define CK_FRAME_COST_ELAPSED_US(Start) 0.0
#define CK_FRAME_COST_IS_COLLECTING() FALSE
#define CK_FRAME_COST_BEGIN_RENDER_FRAME(Entities3D, Entities2D, Cameras, Lights)                          \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_END_RENDER_FRAME()                                                                   \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_SECTION(Section, Us)                                                             \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_DRAW_PRIMITIVE()                                                                 \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_VIEWPORT_SET()                                                                   \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_MATERIAL_SET(NoOpCandidate, Skipped, DirtyMiss)                                  \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_MESH_RENDER()                                                                    \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_MESH_DEFAULT()                                                                   \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_MESH_GROUP()                                                                     \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_2D_ENTITY_RENDER()                                                               \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_2D_ENTITY_UPDATE_EXTENTS()                                                       \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_2D_ENTITY_DRAW()                                                                 \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_SPRITE_DRAW()                                                                    \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_DRAW_PRIMITIVE_SANITIZE()                                                        \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_TRANSIENT_PREPARE(VertexBytes, IndexBytes, FanToListConversion)                  \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_PRIMITIVE_SUBMIT()                                                               \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_MESH_SUBMIT()                                                                    \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_SUBMITTED_DRAW()                                                                 \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_DECLARE_COLLECTING(Name)                                                             \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_DECLARE_SECTION_START(Name, Collecting)                                              \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_RESTART_SECTION(Name, Collecting)                                                    \
    do {                                                                                                   \
    } while (0)
#define CK_FRAME_COST_ADD_SECTION_FROM_START(Section, Start)                                               \
    do {                                                                                                   \
    } while (0)

#endif

#endif
