#include "CKSceneGraph.h"

#include "VxVector.h"
#include "CKRenderedScene.h"
#include "RCKRenderContext.h"
#include "RCKRenderManager.h"
#include "RCK3dEntity.h"
#include "RCKPlace.h"
#include "RCKSprite3D.h"

static CKDWORD GetSceneGraphPriorityKey(const CKSceneGraphNode *n) {
    const CKWORD p = (CKWORD) n->m_Priority;
    const CKWORD mp = (CKWORD) n->m_MaxPriority;
    return (CKDWORD) p | ((CKDWORD) mp << 16);
}

// Helper function to swap two transparent objects
static void SwapTransparentObjects(CKTransparentObject *a, CKTransparentObject *b) {
    CKTransparentObject temp = *a;
    *a = *b;
    *b = temp;
}

static bool ShouldApplyPlaceClip(const VxRect &clip) {
    // CK2_3D.dll @ 0x100787f0 treats zero width or zero height as an empty clip.
    if (clip.IsEmpty())
        return false;

    VxRect unit(0.0f, 0.0f, 1.0f, 1.0f);
    return clip.left != unit.left ||
           clip.top != unit.top ||
           clip.right != unit.right ||
           clip.bottom != unit.bottom;
}

static bool ShouldSwapTransparentTieFallback(const CKTransparentObject &current,
                                             const CKTransparentObject &previous) {
    // CK2_3D.dll @ 0x10078617 compares [previous+4] + EPSILON with [current+4].
    return previous.m_ZhMin + EPSILON < current.m_ZhMin;
}

static float PlaneCameraDot(const VxPlane &plane, const VxVector &cameraPos) {
    // CK2_3D.dll sub_1000CB00 adds plane.D to the normal/camera dot product.
    return plane.Classify(cameraPos);
}

// IDA sub_10009BB9: tie-breaker used by SortTransparentObjects when projected Z extents overlap.
// Returns: -1, 0, 1 (ordering hint).
static int ClassifyTransparentOrder(const RCK3dEntity *a, const RCK3dEntity *b, const VxVector &cameraPos) {
    const VxBbox &localBox = a->m_LocalBoundingBox;

    // Note: VxBbox layout in SDK is { Max, Min } under MSVC.
    const float dz = localBox.Max.z - localBox.Min.z;
    if (dz < EPSILON) {
        const VxPlane plane(a->m_WorldMatrix[2], a->m_WorldMatrix[3]);
        const float prod = PlaneCameraDot(plane, cameraPos) * plane.Classify(b->m_WorldBoundingBox);
        if (prod != 0.0f)
            return (prod >= 0.0f) ? 1 : -1;
        return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cameraPos);
    }

    const float dy = localBox.Max.y - localBox.Min.y;
    if (dy >= EPSILON) {
        const float dx = localBox.Max.x - localBox.Min.x;
        if (dx >= EPSILON)
            return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cameraPos);

        const VxPlane plane(a->m_WorldMatrix[0], a->m_WorldMatrix[3]);
        const float prod = PlaneCameraDot(plane, cameraPos) * plane.Classify(b->m_WorldBoundingBox);
        if (prod == 0.0f)
            return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cameraPos);
        return (prod >= 0.0f) ? 1 : -1;
    }

    const VxPlane plane(a->m_WorldMatrix[1], a->m_WorldMatrix[3]);
    const float prod = PlaneCameraDot(plane, cameraPos) * plane.Classify(b->m_WorldBoundingBox);
    if (prod == 0.0f)
        return a->m_WorldBoundingBox.Classify(b->m_WorldBoundingBox, cameraPos);
    return (prod >= 0.0f) ? 1 : -1;
}

static void UpdateCameraFacingEntity(RCKRenderContext *rc, RCK3dEntity *entity) {
    if (!rc || !entity || !CKIsChildClassOf(entity, CKCID_SPRITE3D))
        return;

    ((RCKSprite3D *)entity)->UpdateCameraFacingOrientation((CKRenderContext *)rc);
}

static void RenderTransparentObjectsRecursive(CKSceneGraphNode *node, CKSceneGraphRootNode *root, RCKRenderContext *rc, CKDWORD flags) {
    if (!node || !root)
        return;

    rc->m_SceneTraversalCalls++;
    node->SetAsPotentiallyVisible();

    CKBOOL clipRectSet = FALSE;
    CKBOOL hierarchyVisible = FALSE;

    if (node->m_ChildToBeParsedCount != 0) {
        if (node->NeedsSort())
            node->SortNodes();

        if (node->m_Entity) {
            node->m_Entity->ModifyMoveableFlags(0, VX_MOVEABLE_EXTENTSUPTODATE);

            if (!node->m_Entity->IsInViewFrustrumHierarchic((CKRenderContext *) rc)) {
                if (node->m_Entity->GetClassID() == CKCID_CHARACTER) {
                    VxBbox expanded = node->m_Bbox;
                    expanded.Max *= 2.0f;
                    expanded.Min *= 2.0f;

                    if (rc->ComputeBoxVisibility(expanded, VxMatrix::Identity(), nullptr) != 0)
                        node->m_Entity->m_MoveableFlags |= VX_MOVEABLE_CHARACTERRENDERED;
                }

                node->ClearTransparentFlags();
                return;
            }

            if (node->m_Entity->GetClassID() == CKCID_PLACE) {
                RCKPlace *place = (RCKPlace *) node->m_Entity;
                VxRect &clip = place->ViewportClip();
                if (!clip.IsNull()) {
                    if (ShouldApplyPlaceClip(clip)) {
                        clipRectSet = TRUE;

                        VxRect rect = clip;
                        float right = (float) rc->m_ViewportData.ViewX + (float) rc->m_ViewportData.ViewWidth;
                        float bottom = (float) rc->m_ViewportData.ViewY + (float) rc->m_ViewportData.ViewHeight;
                        VxRect viewport((float) rc->m_ViewportData.ViewX, (float) rc->m_ViewportData.ViewY, right, bottom);
                        rect.TransformFromHomogeneous(viewport);
                        rc->SetClipRect(&rect);
                    }
                }
            }

            if (node->m_Entity->GetClassID() == CKCID_CHARACTER)
                node->m_Entity->m_MoveableFlags |= VX_MOVEABLE_CHARACTERRENDERED;

            hierarchyVisible = node->CheckHierarchyFrustum();

            if ((rc->m_MaskFree & node->m_RenderContextMask) != 0 && node->m_Entity->IsToBeRendered()) {
                if (node->m_Entity->IsToBeRenderedLast()) {
                    if (hierarchyVisible || node->m_Entity->IsInViewFrustrum((CKRenderContext *) rc, flags)) {
                        node->m_TimeFpsCalc = rc->m_TimeFpsCalc;
                        root->AddTransparentObject(node);
                    }
                } else {
                    rc->m_Stats.SceneTraversalTime += rc->m_SceneTraversalTimeProfiler.Current();
                    node->m_Entity->Render((CKRenderContext *) rc, flags);
                    rc->m_SceneTraversalTimeProfiler.Reset();
                }
            }
        }

        if (hierarchyVisible) {
            CKSceneGraphNode **it = node->m_Children.Begin();
            for (int parsed = 0; parsed < node->m_ChildToBeParsedCount; ++parsed, ++it) {
                if ((rc->m_MaskFree & (*it)->m_EntityMask) != 0)
                    (*it)->NoTestsTraversal(rc, flags);
            }
        } else {
            CKSceneGraphNode **it = node->m_Children.Begin();
            for (int parsed = 0; parsed < node->m_ChildToBeParsedCount; ++parsed, ++it) {
                if ((rc->m_MaskFree & (*it)->m_EntityMask) != 0)
                    RenderTransparentObjectsRecursive(*it, root, rc, flags);
            }
        }

        if (clipRectSet) {
            rc->m_RasterizerContext->SetViewport(&rc->m_ViewportData);
            rc->SetProjectionTransformationMatrix(rc->m_ProjectionMatrix);
        }

        return;
    }

    if (!node->m_Entity)
        return;

    if (!node->m_Entity->IsToBeRendered())
        return;

    if ((node->m_RenderContextMask & rc->m_MaskFree) == 0)
        return;

    if (!node->m_Entity->IsInViewFrustrum((CKRenderContext *) rc, flags))
        return;

    if (node->m_Entity->IsToBeRenderedLast()) {
        node->m_TimeFpsCalc = rc->m_TimeFpsCalc;
        root->AddTransparentObject(node);
    } else {
        rc->m_Stats.SceneTraversalTime += rc->m_SceneTraversalTimeProfiler.Current();
        // Keep portable world transforms synchronized; native 0x10077e17 adds an internal 0x100 cache flag.
        node->m_Entity->Render((CKRenderContext *) rc, flags);
        rc->m_SceneTraversalTimeProfiler.Reset();
    }
}

// =====================================================
// CKSceneGraphNode Constructor/Destructor
// =====================================================

CKSceneGraphNode::CKSceneGraphNode(RCK3dEntity *entity) {
    // IDA @ 0x1000d6d0
    m_Entity = entity;
    m_TimeFpsCalc = 0;
    m_Flags = 0;
    m_Index = 0;
    // IDA: *(_DWORD *)&this->m_Priority = 0x27102710 means both Priority and MaxPriority = 10000
    m_Priority = 10000;
    m_MaxPriority = 10000;
    m_RenderContextMask = 0;
    m_EntityMask = 0;
    m_Parent = nullptr;
    m_ChildToBeParsedCount = 0;
}

CKSceneGraphNode::~CKSceneGraphNode() {
    for (CKSceneGraphNode **it = m_Children.Begin(); it != m_Children.End(); ++it) {
        CKSceneGraphNode *child = *it;
        if (!child)
            continue;

        child->m_Parent = nullptr;
        child->m_Index = 0;
    }

    m_Children.Clear();
    m_ChildToBeParsedCount = 0;
}

// =====================================================
// CKSceneGraphNode Node Management
// =====================================================

void CKSceneGraphNode::AddNode(CKSceneGraphNode *node) {
    if (!node)
        return;

    // IDA @ 0x100770b5
    // Set the index to current children count
    node->m_Index = m_Children.Size();
    node->m_Parent = this;

    // Add to children array
    m_Children.PushBack(node);

    // Invalidate bounding box
    node->InvalidateBox(TRUE);

    // Force recalculation of render context mask hierarchy
    // IDA: if entity exists use m_InRenderContext, else use 0
    CKDWORD mask = 0;
    if (m_Entity)
        mask = m_Entity->m_InRenderContext;
    SetRenderContextMask(mask, TRUE);

    // Update entity flags
    node->EntityFlagsChanged(TRUE);

    // Check priorities
    if (node->m_MaxPriority > m_Priority || node->m_Priority > m_Priority) {
        PrioritiesChanged();
    }
}

void CKSceneGraphNode::RemoveNode(CKSceneGraphNode *node) {
    // IDA @ 0x1007715f
    if (!node)
        return;

    int removeIndex = node->m_Index;
    if (removeIndex < 0 || removeIndex >= m_Children.Size() || m_Children[removeIndex] != node) {
        removeIndex = -1;
        for (int i = 0; i < m_Children.Size(); ++i) {
            if (m_Children[i] == node) {
                removeIndex = i;
                break;
            }
        }
        if (removeIndex < 0)
            return;
    }

    node->m_Parent = nullptr;

    // Decrement child to be parsed count if node was in parsed section
    if (removeIndex < m_ChildToBeParsedCount)
        --m_ChildToBeParsedCount;

    // Remove from children array using iterator-style removal
    m_Children.RemoveAt(removeIndex);

    // Update indices of subsequent children
    int newIndex = removeIndex;
    for (CKSceneGraphNode **it = m_Children.Begin() + newIndex; it < m_Children.End(); ++it) {
        (*it)->m_Index = newIndex++;
    }

    // Update priorities
    PrioritiesChanged();

    // Invalidate bounding box
    InvalidateBox(TRUE);

    // Recalculate render context mask
    CKDWORD mask = 0;
    if (m_Entity)
        mask = m_Entity->m_InRenderContext;
    SetRenderContextMask(mask, TRUE);

    // A hidden ancestor can lose its last parsed child without a mask change.
    // Keep equal-priority siblings in draw order when closing the gap.
    for (CKSceneGraphNode *child = this; child->m_Parent; child = child->m_Parent) {
        CKSceneGraphNode *parent = child->m_Parent;
        if (child->m_Index >= parent->m_ChildToBeParsedCount || child->IsToBeParsed())
            break;

        const int last = --parent->m_ChildToBeParsedCount;
        for (int i = child->m_Index; i < last; ++i) {
            parent->m_Children[i] = parent->m_Children[i + 1];
            parent->m_Children[i]->m_Index = i;
        }
        parent->m_Children[last] = child;
        child->m_Index = last;
    }
}

void CKSceneGraphNode::PrioritiesChanged() {
    // IDA @ 0x10076fdd: Iterate upward updating m_Priority based on children
    for (CKSceneGraphNode *node = this; node != nullptr; node = node->m_Parent) {
        short priority = 0;

        // Find maximum priority among children
        CKSceneGraphNode **it = node->m_Children.Begin();
        CKSceneGraphNode **end = node->m_Children.End();
        while (it < end) {
            CKSceneGraphNode *child = *it;
            if ((int) child->m_Priority > (int) priority)
                priority = child->m_Priority;
            if ((int) child->m_MaxPriority > (int) priority)
                priority = child->m_MaxPriority;
            ++it;
        }

        // Stop if priority hasn't changed
        if (node->m_Priority == priority)
            break;

        // Update flags and priority
        node->MarkNeedSort();
        node->m_Priority = priority;
    }
}

// Check if this node should be parsed for rendering
// IDA @ 0x1007766d
CKBOOL CKSceneGraphNode::IsToBeParsed() {
    if (m_EntityMask == 0)
        return FALSE;

    if ((m_Entity->m_MoveableFlags & VX_MOVEABLE_VISIBLE) != 0)
        return TRUE;

    if ((m_Entity->m_MoveableFlags & VX_MOVEABLE_HIERARCHICALHIDE) != 0)
        return FALSE;

    return m_ChildToBeParsedCount;
}

// IDA @ 0x1007784f
void CKSceneGraphNode::SetRenderContextMask(CKDWORD mask, CKBOOL force) {
    if (mask != m_RenderContextMask || force) {
        m_RenderContextMask = mask;

        // Update entity mask up the hierarchy
        for (CKSceneGraphNode *node = this; node != nullptr; node = node->m_Parent) {
            CKDWORD oldEntityMask = node->m_EntityMask;
            node->m_EntityMask = node->m_RenderContextMask;

            // Combine with children's masks using iterator style
            CKSceneGraphNode **it = node->m_Children.Begin();
            CKSceneGraphNode **end = node->m_Children.End();
            while (it < end) {
                node->m_EntityMask |= (*it)->m_EntityMask;
                ++it;
            }

            // Stop if mask didn't change or we're at root
            if (node->m_EntityMask == oldEntityMask || node->m_Parent == nullptr)
                break;

            // Update flags if mask changed (before next iteration)
            node->EntityFlagsChanged(TRUE);
        }
    }
}

// IDA @ 0x10077426
void CKSceneGraphNode::EntityFlagsChanged(CKBOOL updateParent) {
    // IDA @ 0x10077426 - Safety check: if no parent, nothing to do
    if (!m_Parent)
        return;

    // Check if parent has children
    if (m_Parent->m_Children.Size() == 0)
        return;

    CKBOOL shouldParse = IsToBeParsed();
    if (shouldParse) {
        // Node should be parsed
        if (m_Index >= m_Parent->m_ChildToBeParsedCount) {
            // Need to move to parsed section
            if (m_Parent->m_Children.Size() == 1) {
                m_Parent->m_ChildToBeParsedCount = 1;
                if (updateParent && m_Parent->m_Parent)
                    m_Parent->EntityFlagsChanged(TRUE);
            } else {
                if (m_Index > m_Parent->m_ChildToBeParsedCount) {
                    // Swap with first non-parsed node
                    int swapIndex = m_Parent->m_ChildToBeParsedCount;
                    CKSceneGraphNode *other = m_Parent->m_Children[swapIndex];
                    m_Parent->m_Children[m_Index] = other;
                    m_Parent->m_Children[swapIndex] = this;
                    other->m_Index = m_Index;
                    m_Index = swapIndex;
                }
                ++m_Parent->m_ChildToBeParsedCount;
                if (updateParent && m_Parent->m_Parent)
                    m_Parent->EntityFlagsChanged(TRUE);
            }
            m_Parent->MarkNeedSort();
        }
    } else {
        // Node should not be parsed
        if (m_Index < m_Parent->m_ChildToBeParsedCount) {
            // Need to move out of parsed section
            if (m_Index < m_Parent->m_ChildToBeParsedCount - 1) {
                // Swap with last parsed node
                int swapIndex = m_Parent->m_ChildToBeParsedCount - 1;
                CKSceneGraphNode *other = m_Parent->m_Children[swapIndex];
                m_Parent->m_Children[m_Index] = other;
                m_Parent->m_Children[swapIndex] = this;
                other->m_Index = m_Index;
                m_Index = swapIndex;
            }
            --m_Parent->m_ChildToBeParsedCount;
            if (updateParent && m_Parent->m_Parent)
                m_Parent->EntityFlagsChanged(TRUE);
            m_Parent->MarkNeedSort();
        }
    }
}

// IDA @ 0x10076f50
void CKSceneGraphNode::SetPriority(int priority, CKBOOL propagate) {
    // Clamp priority to [-10000, 10000] range
    int p = priority;
    if (p < -10000)
        p = -10000;
    else if (p > 10000)
        p = 10000;

    // Store as offset (priority + 10000) so range becomes [0, 20000]
    int newMaxPriority = p + 10000;

    const int oldMaxPriority = m_MaxPriority;
    if (oldMaxPriority == newMaxPriority) {
        return;
    }

    m_MaxPriority = newMaxPriority;
    if (!m_Parent) {
        return;
    }

    // Always mark parent sort as child key changed.
    m_Parent->MarkNeedSort();

    // Recompute parent priorities when explicitly requested or when this change can affect parent max.
    if (propagate || newMaxPriority > m_Parent->m_Priority || oldMaxPriority == m_Parent->m_Priority) {
        m_Parent->PrioritiesChanged();
    }
}

void CKSceneGraphNode::InvalidateBox(CKBOOL propagate) {
    // Clear the "box valid" flags (0xC = 0x4 | 0x8)
    InvalidateHierarchyBox();

    // Propagate to parents if requested
    if (propagate) {
        for (CKSceneGraphNode *parent = m_Parent;
             parent && parent->IsHierarchyBoxComputed();
             parent = parent->m_Parent) {
            parent->InvalidateHierarchyBox();
        }
    }
}

// IDA @ 0x1000d250: Clear visibility test flags (bits 0,1)
void CKSceneGraphNode::SetAsPotentiallyVisible() {
    ClearFlags(CKSGN_FRUSTUM_MASK); // Clear bits 0 and 1
}

// IDA @ 0x1000d270: Set as inside frustum (bit 0)
void CKSceneGraphNode::SetAsInsideFrustum() {
    // IDA @ 0x1000D270: this->m_Flags |= 1
    SetFlags(CKSGN_INSIDEFRUSTUM);
}

void CKSceneGraphNode::SetAsOutsideFrustum() {
    // IDA @ 0x1000D2B0: sets bit 1 (outside) without clearing bit 0
    SetFlags(CKSGN_OUTSIDEFRUSTUM);
}

void CKSceneGraphNode::SortNodes() {
    ClearNeedSort();

    if (m_ChildToBeParsedCount < 2)
        return;

    CKSceneGraphNode **begin = m_Children.Begin();
    CKSceneGraphNode **end = begin + m_ChildToBeParsedCount;

    CKBOOL noSwaps = TRUE;
    for (CKSceneGraphNode **i = begin + 1; i < end; ++i) {
        for (CKSceneGraphNode **curr = end - 1; curr >= i; --curr) {
            CKSceneGraphNode **prev = curr - 1;

            const CKDWORD currKey = GetSceneGraphPriorityKey(*curr);
            const CKDWORD prevKey = GetSceneGraphPriorityKey(*prev);

            if (currKey > prevKey) {
                CKSceneGraphNode *tmp = *curr;
                *curr = *prev;
                *prev = tmp;

                int prevIndex = (*curr)->m_Index;
                (*curr)->m_Index = (*prev)->m_Index;
                (*prev)->m_Index = prevIndex;

                noSwaps = FALSE;
            }
        }

        if (noSwaps)
            break;
        noSwaps = TRUE;
    }
}

void CKSceneGraphNode::ClearTransparentFlags() {
    // IDA @ 0x100789A0
    // Clear flag 0x01 and set flag 0x02
    ClearFlags(CKSGN_INSIDEFRUSTUM);
    SetFlags(CKSGN_OUTSIDEFRUSTUM);

    // Only traverse children that are to be parsed (not all children)
    int i = 0;
    CKSceneGraphNode **it = m_Children.Begin();
    while (i < m_ChildToBeParsedCount) {
        (*it)->ClearTransparentFlags();
        ++it;
        ++i;
    }
}

CKBOOL CKSceneGraphNode::CheckHierarchyFrustum() {
    // IDA @ 0x1000D290: return this->m_Flags & 1
    // Check flag 0x01 to determine if hierarchy frustum test passed
    return HasAnyFlags(CKSGN_INSIDEFRUSTUM);
}

CKBOOL CKSceneGraphNode::IsAllOutsideFrustum() const {
    // IDA @ 0x1000D2D0: return node->m_Flags & 2
    return HasAnyFlags(CKSGN_OUTSIDEFRUSTUM);
}

void CKSceneGraphNode::NoTestsTraversal(RCKRenderContext *dev, CKDWORD flags) {
    CKBOOL clipRectSet = FALSE;

    dev->m_SceneTraversalCalls++;

    SetAsPotentiallyVisible();
    SetAsInsideFrustum();

    if (NeedsSort())
        SortNodes();

    if (m_Entity->GetClassID() == CKCID_PLACE) {
        RCKPlace *place = (RCKPlace *) m_Entity;
        VxRect &clip = place->ViewportClip();
        if (!clip.IsNull()) {
            if (ShouldApplyPlaceClip(clip)) {
                clipRectSet = TRUE;

                VxRect rect = clip;
                float right = (float) dev->m_ViewportData.ViewX + (float) dev->m_ViewportData.ViewWidth;
                float bottom = (float) dev->m_ViewportData.ViewY + (float) dev->m_ViewportData.ViewHeight;
                VxRect viewport((float) dev->m_ViewportData.ViewX, (float) dev->m_ViewportData.ViewY, right, bottom);
                rect.TransformFromHomogeneous(viewport);
                dev->SetClipRect(&rect);
            }
        }
    }

    if (m_Entity->GetClassID() == CKCID_CHARACTER)
        m_Entity->m_MoveableFlags |= VX_MOVEABLE_CHARACTERRENDERED;

    // CK2_3D.dll NoTestsTraversal @ 0x10077fb4 tests the current entity with m_RenderContextMask.
    if ((m_RenderContextMask & dev->m_MaskFree) != 0 && m_Entity->IsToBeRendered()) {
        m_Entity->ModifyMoveableFlags(0, VX_MOVEABLE_EXTENTSUPTODATE);
        UpdateCameraFacingEntity(dev, m_Entity);
        if (m_Entity->IsToBeRenderedLast()) {
            m_TimeFpsCalc = dev->m_TimeFpsCalc;
            dev->m_RenderManager->m_SceneGraphRootNode.AddTransparentObject(this);
        } else {
            dev->m_Stats.SceneTraversalTime += dev->m_SceneTraversalTimeProfiler.Current();
            m_Entity->Render((CKRenderContext *) dev, flags);
            dev->m_SceneTraversalTimeProfiler.Reset();
        }
    }

    CKSceneGraphNode **it = m_Children.Begin();
    for (int parsed = 0; parsed < m_ChildToBeParsedCount; ++parsed, ++it) {
        if ((dev->m_MaskFree & (*it)->m_EntityMask) != 0)
            (*it)->NoTestsTraversal(dev, flags);
    }

    if (clipRectSet) {
        dev->m_RasterizerContext->SetViewport(&dev->m_ViewportData);
        dev->SetProjectionTransformationMatrix(dev->m_ProjectionMatrix);
    }
}

void CKSceneGraphRootNode::RenderTransparentObjects(RCKRenderContext *rc, CKDWORD flags) {
    // CK2_3D.dll CKRenderedScene::Draw calls RenderTransparents @ 0x10077912
    // directly. The root's transparent list persists across frames: traversal
    // only appends nodes without flag 0x20, and SortTransparentObjects
    // @ 0x10078183 drops entries whose m_TimeFpsCalc is not this context's, so
    // the bubble sort starts from the previous frame's order.
    //
    // The stamp is each context's own FPS counter, so an entry stamped by
    // another context, or by an earlier DrawScene that did not advance the
    // counter, is drawn again when the values coincide. The DLL keeps that.
    RenderTransparentObjectsRecursive(this, this, rc, flags);
}

void CKSceneGraphRootNode::SortTransparentObjects(RCKRenderContext *dev, CKDWORD flags) {
    int count = m_TransparentObjects.Size();
    if (count == 0)
        return;

    CKDWORD timeFpsCalc = dev->m_TimeFpsCalc;

    if (dev->m_RenderManager->m_SortTransparentObjects.Value && count > 1) {
        dev->m_TransparentObjectsSortTimeProfiler.Reset();

        // Native sorting uses the current device transforms, including writes
        // made by callbacks without updating the context's CPU caches.
        VxMatrix view = dev->m_ViewMatrix, projection = dev->m_ProjectionMatrix;
        if (dev->m_RasterizerContext) {
            VxMatrix current;
            if (dev->m_RasterizerContext->GetTransformMatrix(VXMATRIX_VIEW, current))
                view = current;
            if (dev->m_RasterizerContext->GetTransformMatrix(VXMATRIX_PROJECTION, current))
                projection = current;
        }
        VxMatrix viewProj;
        Vx3DMultiplyMatrix4(viewProj, projection, view);

        CKTransparentObject *it = m_TransparentObjects.Begin();
        while (it != m_TransparentObjects.End()) {
            CKSceneGraphNode *node = it->m_Node;

            if ((dev->m_MaskFree & node->m_RenderContextMask) != 0 && node->m_TimeFpsCalc == timeFpsCalc) {
                RCK3dEntity *entity = node->m_Entity;

                if (CKIsChildClassOf(entity, CKCID_SPRITE3D)) {
                    UpdateCameraFacingEntity(dev, entity);
                    entity->m_MoveableFlags &= ~VX_MOVEABLE_UPTODATE;
                    entity->UpdateBox(TRUE);
                }

                VxMatrix mvp;
                Vx3DMultiplyMatrix4(mvp, viewProj, entity->GetWorldMatrix());

                // CK2_3D.dll passes TRUE here: mvp already contains the entity world matrix.
                const VxBbox &bbox = entity->GetBoundingBox(TRUE);
                VxProjectBoxZExtents(mvp, bbox, it->m_ZhMin, it->m_ZhMax);

                ++it;
            } else {
                node->ClearInTransparentList();
                it = m_TransparentObjects.Remove(it);
            }
        }

        if (m_TransparentObjects.Size() > 0) {
            // IDA: uses root entity world position for tie-breaking.
            VxVector cameraPos(0.0f);

            const CK3dEntity *rootEntity = dev->m_RenderedScene->GetRootEntity();
            if (rootEntity) {
                const VxMatrix &rootWorldMatrix = rootEntity->GetWorldMatrix();
                cameraPos = static_cast<VxVector>(rootWorldMatrix[3]);
            }

            CKBOOL noSwaps = TRUE;
            for (CKTransparentObject *i = m_TransparentObjects.Begin() + 1; i != m_TransparentObjects.End(); ++i) {
                for (CKTransparentObject *k = m_TransparentObjects.End() - 1; k != (i - 1); --k) {
                    CKTransparentObject *prev = k - 1;

                    if (k->m_Node->m_MaxPriority > prev->m_Node->m_MaxPriority) {
                        SwapTransparentObjects(k, prev);
                        noSwaps = FALSE;
                        continue;
                    }

                    if (k->m_Node->m_MaxPriority == prev->m_Node->m_MaxPriority) {
                        // IDA/DLL behavior:
                        // - If projected Z ranges do NOT overlap, swap directly.
                        // - If they overlap, use sub_10009BB9 as an expensive tie-breaker,
                        //   then a final epsilon compare using EPSILON.
                        //
                        // Overlap test reconstructed from FPU status checks in the DLL:
                        //   (prev.ZhMin < k.ZhMax) && (k.ZhMin <= prev.ZhMax)
                        if (prev->m_ZhMin < k->m_ZhMax) {
                            if (!(k->m_ZhMin <= prev->m_ZhMax)) {
                                // Non-overlap case: swap.
                                SwapTransparentObjects(k, prev);
                                noSwaps = FALSE;
                                continue;
                            }

                            // Overlap case: tie-breaker.
                            const RCK3dEntity *a = prev->m_Node->m_Entity;
                            const RCK3dEntity *b = k->m_Node->m_Entity;

                            const int cmp1 = ClassifyTransparentOrder(a, b, cameraPos);
                            if (cmp1 < 0) {
                                SwapTransparentObjects(k, prev);
                                noSwaps = FALSE;
                                continue;
                            }
                            if (cmp1 > 0)
                                continue;

                            const int cmp2 = ClassifyTransparentOrder(b, a, cameraPos);
                            if (cmp2 < 0)
                                continue;
                            if (cmp2 > 0) {
                                SwapTransparentObjects(k, prev);
                                noSwaps = FALSE;
                                continue;
                            }

                            if (ShouldSwapTransparentTieFallback(*k, *prev)) {
                                SwapTransparentObjects(k, prev);
                                noSwaps = FALSE;
                            }
                        }
                    }
                }

                if (noSwaps)
                    break;
                noSwaps = TRUE;
            }

            dev->m_Stats.TransparentObjectsSortTime = dev->m_TransparentObjectsSortTimeProfiler.Current();

            for (CKTransparentObject *renderIt = m_TransparentObjects.Begin(); renderIt != m_TransparentObjects.End(); ++renderIt)
                renderIt->m_Node->m_Entity->Render(dev, flags);
        }
    } else {
        CKTransparentObject *it = m_TransparentObjects.Begin();
        while (it != m_TransparentObjects.End()) {
            CKSceneGraphNode *node = it->m_Node;

            if ((dev->m_MaskFree & node->m_RenderContextMask) != 0) {
                if (node->m_TimeFpsCalc == timeFpsCalc) {
                    node->m_Entity->Render(dev, flags);
                    ++it;
                } else {
                    node->ClearInTransparentList();
                    it = m_TransparentObjects.Remove(it);
                }
            } else {
                ++it;
            }
        }
    }
}

void CKSceneGraphRootNode::AddTransparentObject(CKSceneGraphNode *node) {
    // Check if already in the list (flag 0x20)
    if (!node->IsInTransparentList()) {
        CKTransparentObject obj = {};
        obj.m_Node = node;
        obj.m_ZhMin = 0.0f;
        obj.m_ZhMax = 0.0f;
        m_TransparentObjects.PushBack(obj);
        node->MarkInTransparentList();
    }
}

void CKSceneGraphRootNode::Clear() {
    for (CKTransparentObject *it = m_TransparentObjects.Begin(); it != m_TransparentObjects.End(); ++it) {
        CKSceneGraphNode *node = it->m_Node;
        if (node)
            node->ClearInTransparentList();
    }
    m_TransparentObjects.Resize(0);

    for (CKSceneGraphNode **it = m_Children.Begin(); it != m_Children.End(); ++it) {
        CKSceneGraphNode *child = *it;
        if (child) {
            child->m_Parent = nullptr;
            child->ClearInTransparentList();
        }
    }
    m_Children.Clear();
    m_ChildToBeParsedCount = 0;
    m_Index = 0;
    m_Flags = 0;
    m_Priority = 10000;
    m_MaxPriority = 10000;
    m_RenderContextMask = 0;
    m_EntityMask = 0;
    m_TimeFpsCalc = 0;
}

void CKSceneGraphRootNode::Check() {
    CKTransparentObject *it = m_TransparentObjects.Begin();
    while (it != m_TransparentObjects.End()) {
        CKSceneGraphNode *node = it->m_Node;
        RCK3dEntity *entity = node->m_Entity;
        if (entity && entity->IsToBeDeleted()) {
            node->ClearInTransparentList();
            it = m_TransparentObjects.Remove(it);
        } else {
            ++it;
        }
    }
}

CKDWORD CKSceneGraphNode::Rebuild() {
    int childCount = m_Children.Size();
    m_EntityMask = m_RenderContextMask;

    if (childCount == 0)
        return m_EntityMask;

    if (childCount == 1) {
        CKSceneGraphNode *child = m_Children[0];
        m_EntityMask |= child->Rebuild();
        m_ChildToBeParsedCount = child->IsToBeParsed() ? 1 : 0;
        return m_EntityMask;
    }

    MarkNeedSort();

    XArray<CKSceneGraphNode *> reordered;
    reordered.Resize(childCount);

    int parsedIndex = 0;
    int unparsedIndex = childCount - 1;

    for (CKSceneGraphNode **it = m_Children.Begin(); it < m_Children.End(); ++it) {
        CKSceneGraphNode *child = *it;
        m_EntityMask |= child->Rebuild();

        if (child->IsToBeParsed()) {
            child->m_Index = parsedIndex;
            reordered[parsedIndex++] = child;
        } else {
            child->m_Index = unparsedIndex;
            reordered[unparsedIndex--] = child;
        }
    }

    m_ChildToBeParsedCount = parsedIndex;

    for (int i = 0; i < childCount; ++i)
        m_Children[i] = reordered[i];

    return m_EntityMask;
}

CKDWORD CKSceneGraphNode::ComputeHierarchicalBox() {
    if (IsHierarchyBoxComputed())
        return m_Flags & CKSGN_BOXVALID;

    SetFlags(CKSGN_BOXCOMPUTED);

    m_Entity->UpdateBox(TRUE);

    if ((m_Entity->m_MoveableFlags & VX_MOVEABLE_BOXVALID) != 0) {
        m_Bbox = m_Entity->m_WorldBoundingBox;

        CKSceneGraphNode **it = m_Children.Begin();
        while (it < m_Children.End()) {
            if ((*it)->ComputeHierarchicalBox())
                m_Bbox.Merge((*it)->m_Bbox);
            ++it;
        }

        SetFlags(CKSGN_BOXVALID);
    } else {
        CKSceneGraphNode **it = m_Children.Begin();
        while (it < m_Children.End()) {
            if ((*it)->ComputeHierarchicalBox()) {
                m_Bbox = (*it)->m_Bbox;
                SetFlags(CKSGN_BOXVALID);
                ++it;
                break;
            }
            ++it;
        }

        while (it < m_Children.End()) {
            if ((*it)->ComputeHierarchicalBox())
                m_Bbox.Merge((*it)->m_Bbox);
            ++it;
        }
    }

    return m_Flags & CKSGN_BOXVALID;
}
