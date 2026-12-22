#include "CKRenderProfile.h"
#include "CKTransientGeometry.h"
#include "CKRasterizer.h"
#include "CKVertexLayoutCache.h"
#include "CKFFConstants.h"
#include "CKFFStateDesc.h"
#include "CKRenderFrameCostStats.h"

#include <algorithm>
#include <math.h>
#include <cmath>

static bool SupportsWrapTopology(VXPRIMITIVETYPE primType)
{
    return primType == VX_TRIANGLELIST || primType == VX_TRIANGLEFAN || primType == VX_TRIANGLESTRIP ||
           primType == VX_LINELIST || primType == VX_LINESTRIP;
}

static void AdjustPrimitiveWrapTexcoords(float texcoords[3][4], int vertexCount, CKDWORD wrapMode,
                                         CKDWORD componentCount)
{
    static const CKDWORD wrapFlags[4] = {VXWRAP_U, VXWRAP_V, VXWRAP_S, VXWRAP_T};
    if (vertexCount < 2 || vertexCount > 3)
        return;
    if (componentCount > 4)
        componentCount = 4;

    for (CKDWORD component = 0; component < componentCount; ++component) {
        if ((wrapMode & wrapFlags[component]) == 0)
            continue;
        const float reference = texcoords[0][component];
        for (int vertex = 1; vertex < vertexCount; ++vertex) {
            const float offset = floorf(reference - texcoords[vertex][component] + 0.5f);
            texcoords[vertex][component] += offset;
        }
    }
}

static VxVector TransformPoint(const VxVector &point, const VxMatrix &matrix)
{
    return VxVector(point.x * matrix[0][0] + point.y * matrix[1][0] + point.z * matrix[2][0] + matrix[3][0],
                    point.x * matrix[0][1] + point.y * matrix[1][1] + point.z * matrix[2][1] + matrix[3][1],
                    point.x * matrix[0][2] + point.y * matrix[1][2] + point.z * matrix[2][2] +
                        matrix[3][2]);
}

static VxVector TransformDirection(const VxVector &dir, const VxMatrix &matrix)
{
    return VxVector(dir.x * matrix[0][0] + dir.y * matrix[1][0] + dir.z * matrix[2][0],
                    dir.x * matrix[0][1] + dir.y * matrix[1][1] + dir.z * matrix[2][1],
                    dir.x * matrix[0][2] + dir.y * matrix[1][2] + dir.z * matrix[2][2]);
}

static CKDWORD TexcoordComponentCount(const CKBYTE *texcoordComponentCounts, int stage)
{
    if (!texcoordComponentCounts || stage < 0 || stage >= CKRST_MAX_STAGES)
        return 2;
    CKDWORD count = texcoordComponentCounts[stage];
    if (count == 0)
        return 2;
    if (count > 4)
        return 2;
    return count;
}

static inline CKDWORD ConvertArgbToAbgr(CKDWORD argb)
{
    return (argb & 0xFF00FF00) | ((argb & 0x00FF0000) >> 16) | ((argb & 0x000000FF) << 16);
}

static float HomogeneousW(const VxVector &point, const VxMatrix &matrix)
{
    return point.x * matrix[0][3] + point.y * matrix[1][3] + point.z * matrix[2][3] + matrix[3][3];
}

static float ComputePointSpritePixelSize(const VxVector &viewPos, const CKFFPointSpriteParams &params)
{
    const float distance = params.ScaleEnable ? viewPos.Magnitude() : 0.0f;
    return CKTransientGeometry::ComputePointSpriteSizeForDistance(
        params.Size, params.MinSize, params.MaxSize, params.ScaleEnable, params.ScaleA, params.ScaleB,
        params.ScaleC, distance, params.ViewportHeight);
}

static CKDWORD PointSpriteSizeOffset(CKDWORD flags, CKDWORD formatFlags)
{
    if (formatFlags & CKFF_VF_POSITIONT)
        return 16;
    if ((formatFlags & (CKFF_VF_BLENDWEIGHT | CKFF_VF_BLENDINDEX)) != 0)
        return CKFFVertexLayout::DPFlagsToBlendRecordSize(flags);
    return 12;
}

static CKFFPointSpriteParams PointSpriteParamsForVertex(const VxDrawPrimitiveData *data, CKDWORD srcIndex,
                                                        CKDWORD formatFlags,
                                                        const CKFFPointSpriteParams &baseParams)
{
    CKFFPointSpriteParams params = baseParams;
    if (!data || !data->PositionPtr || (data->Flags & CKRST_DP_PSIZE) == 0)
        return params;

    const CKDWORD offset = PointSpriteSizeOffset(data->Flags, formatFlags);
    if (data->PositionStride < offset + sizeof(float))
        return params;

    float size = 0.0f;
    const CKBYTE *src = (const CKBYTE *)data->PositionPtr + srcIndex * data->PositionStride + offset;
    memcpy(&size, src, sizeof(float));
    params.Size = size;
    return params;
}

float CKTransientGeometry::ComputePointSpriteSizeForDistance(float size, float minSize, float maxSize,
                                                             CKBOOL scaleEnable, float scaleA, float scaleB,
                                                             float scaleC, float distance,
                                                             float viewportHeight)
{
    if (size <= 0.0f)
        size = 1.0f;
    if (scaleEnable) {
        if (distance < 0.0f)
            distance = 0.0f;
        const float denomSq = scaleA + scaleB * distance + scaleC * distance * distance;
        if (denomSq > 0.000001f)
            size = (viewportHeight > 0.0f ? viewportHeight : 1.0f) * size / sqrtf(denomSq);
    }

    if (minSize <= 0.0f)
        minSize = 1.0f;
    if (maxSize < minSize)
        maxSize = minSize;
    if (size < minSize)
        size = minSize;
    if (size > maxSize)
        size = maxSize;
    return size;
}

void CKTransientGeometry::InterleaveVertex(void *dst, CKDWORD stride, CKDWORD dstIndex, CKDWORD srcIndex,
                                           CKDWORD formatFlags, VxDrawPrimitiveData *data,
                                           const float *texcoord0Override, const float *positionOverride,
                                           const CKBYTE *texcoordComponentCounts,
                                           const float *texcoordOverrides)
{
    CKBYTE *out = (CKBYTE *)dst + dstIndex * stride;
    CKDWORD offset = 0;

    if (formatFlags & CKFF_VF_POSITION) {
        if (positionOverride) {
            memcpy(out + offset, positionOverride, 12);
        } else if (data->PositionPtr) {
            memcpy(out + offset, (CKBYTE *)data->PositionPtr + srcIndex * data->PositionStride, 12);
        } else {
            memset(out + offset, 0, 12);
        }
        offset += 12;
    }

    if (formatFlags & CKFF_VF_POSITIONT) {
        if (positionOverride) {
            memcpy(out + offset, positionOverride, 16);
        } else if (data->PositionPtr) {
            memcpy(out + offset, (CKBYTE *)data->PositionPtr + srcIndex * data->PositionStride, 16);
        } else {
            float defPositionT[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            memcpy(out + offset, defPositionT, 16);
        }
        offset += 16;
    }

    if (formatFlags & CKFF_VF_NORMAL) {
        if (data->NormalPtr) {
            memcpy(out + offset, (CKBYTE *)data->NormalPtr + srcIndex * data->NormalStride, 12);
        } else {
            float defNormal[3] = {0.0f, 0.0f, 1.0f};
            memcpy(out + offset, defNormal, 12);
        }
        offset += 12;
    }

    if (formatFlags & CKFF_VF_TWEENPOSITION) {
        if (data->TweenPositionPtr) {
            memcpy(out + offset, (CKBYTE *)data->TweenPositionPtr + srcIndex * data->TweenPositionStride,
                   12);
        } else {
            memset(out + offset, 0, 12);
        }
        offset += 12;
    }

    if (formatFlags & CKFF_VF_TWEENNORMAL) {
        if (data->TweenNormalPtr) {
            memcpy(out + offset, (CKBYTE *)data->TweenNormalPtr + srcIndex * data->TweenNormalStride, 12);
        } else {
            float defNormal[3] = {0.0f, 0.0f, 1.0f};
            memcpy(out + offset, defNormal, 12);
        }
        offset += 12;
    }

    if (formatFlags & CKFF_VF_BLENDWEIGHT) {
        float weights[3] = {};
        const CKDWORD weightCount = CKFFVertexLayout::DPFlagsToBlendWeightCount(data->Flags);
        if (data->PositionPtr && data->PositionStride >= 12 + weightCount * 4) {
            const CKBYTE *src = (const CKBYTE *)data->PositionPtr + srcIndex * data->PositionStride + 12;
            memcpy(weights, src, weightCount * 4);
        }
        memcpy(out + offset, weights, 12);
        offset += 12;
    }

    if (formatFlags & CKFF_VF_BLENDINDEX) {
        CKDWORD indices = 0;
        const CKDWORD indexOffset = CKFFVertexLayout::DPFlagsToBlendIndexOffset(data->Flags);
        if (data->PositionPtr && data->PositionStride >= indexOffset + 4) {
            const CKBYTE *src =
                (const CKBYTE *)data->PositionPtr + srcIndex * data->PositionStride + indexOffset;
            memcpy(&indices, src, 4);
        }
        memcpy(out + offset, &indices, 4);
        offset += 4;
    }

    for (int stage = 0; stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
        if (formatFlags & CKFF_VF_TEXCOORD(stage)) {
            const void *src = nullptr;
            CKDWORD srcStride = 0;
            if (stage == 0) {
                src = data->TexCoordPtr;
                srcStride = data->TexCoordStride;
            } else {
                src = data->TexCoordPtrs[stage - 1];
                srcStride = data->TexCoordStrides[stage - 1];
            }

            float texcoord[4] = {};
            if (texcoordOverrides) {
                memcpy(texcoord, texcoordOverrides + stage * 4, sizeof(texcoord));
            } else if (stage == 0 && texcoord0Override) {
                texcoord[0] = texcoord0Override[0];
                texcoord[1] = texcoord0Override[1];
            } else if (src) {
                const CKDWORD componentCount = TexcoordComponentCount(texcoordComponentCounts, stage);
                memcpy(texcoord, (CKBYTE *)src + srcIndex * srcStride, componentCount * sizeof(float));
            }
            memcpy(out + offset, texcoord, sizeof(texcoord));
            offset += 16;
        }
    }

    if (formatFlags & CKFF_VF_COLOR0) {
        if ((data->Flags & CKRST_DP_DIFFUSE) && data->ColorPtr) {
            CKDWORD argb;
            memcpy(&argb, (CKBYTE *)data->ColorPtr + srcIndex * data->ColorStride, 4);
            CKDWORD abgr = ConvertArgbToAbgr(argb);
            memcpy(out + offset, &abgr, 4);
        } else {
            CKDWORD white = 0xFFFFFFFF;
            memcpy(out + offset, &white, 4);
        }
        offset += 4;
    }

    if (formatFlags & CKFF_VF_COLOR1) {
        if ((data->Flags & CKRST_DP_SPECULAR) && data->SpecularColorPtr) {
            CKDWORD argb;
            memcpy(&argb, (CKBYTE *)data->SpecularColorPtr + srcIndex * data->SpecularColorStride, 4);
            CKDWORD abgr = ConvertArgbToAbgr(argb);
            memcpy(out + offset, &abgr, 4);
        } else {
            CKDWORD black = (formatFlags & CKFF_VF_POSITIONT) ? 0xFF000000 : 0x00000000;
            memcpy(out + offset, &black, 4);
        }
    }
}

static void ReadTexcoord(VxDrawPrimitiveData *data, int stage, CKDWORD srcIndex, CKDWORD componentCount,
                         float texcoord[4])
{
    memset(texcoord, 0, sizeof(float) * 4);
    if (!data || stage < 0 || stage >= CKFF_MAX_TEXTURE_STAGES)
        return;

    const void *src = stage == 0 ? data->TexCoordPtr : data->TexCoordPtrs[stage - 1];
    const CKDWORD stride = stage == 0 ? data->TexCoordStride : data->TexCoordStrides[stage - 1];
    if (!src || stride == 0)
        return;
    if (componentCount == 0 || componentCount > 4)
        componentCount = 2;
    memcpy(texcoord, (const CKBYTE *)src + srcIndex * stride, componentCount * sizeof(float));
}

CKTransientGeometry::CKTransientGeometry()
    : m_FormatFlags(0), m_VertexCount(0), m_VertexStride(0), m_IndexCount(0), m_Index32(FALSE),
      m_LastVertexBytes(0), m_LastIndexBytes(0)
{}

CKTransientGeometry::~CKTransientGeometry()
{
    Clear();
}

static void PointFillTransform(const VxMatrix &matrix, const float input[4], float output[4])
{
    for (int column = 0; column < 4; ++column) {
        output[column] = input[0] * matrix[0][column] + input[1] * matrix[1][column] +
                         input[2] * matrix[2][column] + input[3] * matrix[3][column];
    }
}

template <typename Params>
static void PointFillWorldPosition(const CKBYTE *vertex, CKDWORD formatFlags, const Params &params,
                                   float worldPosition[4])
{
    float position[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    memcpy(position, vertex, 12);

    CKDWORD offset = 12;
    if (formatFlags & CKFF_VF_NORMAL)
        offset += 12;
    if (formatFlags & CKFF_VF_TWEENPOSITION) {
        if (params.BlendMode == CKFF_VERTEX_BLEND_TWEEN) {
            float tween[3];
            memcpy(tween, vertex + offset, sizeof(tween));
            for (int i = 0; i < 3; ++i)
                position[i] += (tween[i] - position[i]) * params.TweenFactor;
        }
        offset += 12;
    }
    if (formatFlags & CKFF_VF_TWEENNORMAL)
        offset += 12;

    if (params.BlendMode == CKFF_VERTEX_BLEND_NORMAL) {
        float weights[3] = {};
        if (formatFlags & CKFF_VF_BLENDWEIGHT) {
            memcpy(weights, vertex + offset, sizeof(weights));
            offset += 12;
        }
        const CKBYTE *indices = (formatFlags & CKFF_VF_BLENDINDEX) ? vertex + offset : nullptr;
        memset(worldPosition, 0, sizeof(float) * 4);
        float remaining = 1.0f;
        for (CKDWORD slot = 0; slot <= params.BlendCount; ++slot) {
            float weight = remaining;
            if (slot != params.BlendCount) {
                weight = weights[slot];
                remaining -= weight;
            }
            CKDWORD matrixIndex = params.IndexedBlend && indices ? indices[slot] : slot;
            if (matrixIndex >= 4)
                matrixIndex = 3;
            float transformed[4];
            PointFillTransform(params.BlendMatrices[matrixIndex], position, transformed);
            for (int component = 0; component < 4; ++component)
                worldPosition[component] += transformed[component] * weight;
        }
    } else {
        PointFillTransform(params.World, position, worldPosition);
    }
}

template <typename Params>
static bool PointFillHomogeneousPosition(const CKBYTE *vertex, CKDWORD formatFlags, const Params &params,
                                         double &x, double &y, double &w)
{
    float position[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    memcpy(position, vertex, (formatFlags & CKFF_VF_POSITIONT) ? 16 : 12);
    if (formatFlags & CKFF_VF_POSITIONT) {
        if (!std::isfinite(position[0]) || !std::isfinite(position[1]))
            return false;
        x = position[0];
        y = position[1];
        w = 1.0;
        return true;
    }

    float worldPosition[4];
    PointFillWorldPosition(vertex, formatFlags, params, worldPosition);

    float clip[4];
    PointFillTransform(params.ViewProjection, worldPosition, clip);
    if (!std::isfinite(clip[0]) || !std::isfinite(clip[1]) || !std::isfinite(clip[3]))
        return false;
    x = clip[0];
    y = clip[1];
    w = clip[3];
    return true;
}

struct CKFFLineClipPosition {
    double X, Y, Z, W;
};

static bool LinePatternClipPosition(const CKBYTE *vertex, CKDWORD formatFlags,
                                    const CKFFLinePatternParams &params, CKFFLineClipPosition &result)
{
    if (formatFlags & CKFF_VF_POSITIONT) {
        float position[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        memcpy(position, vertex, sizeof(position));
        const double rhw = position[3] == 0.0f ? 1.0 : position[3];
        const double clipW = 1.0 / rhw;
        result.X =
            ((position[0] + 0.5) * params.PositionTViewport[0] + params.PositionTViewport[2]) * clipW;
        result.Y =
            ((position[1] + 0.5) * params.PositionTViewport[1] + params.PositionTViewport[3]) * clipW;
        result.Z = position[2] * clipW;
        result.W = clipW;
    } else {
        float worldPosition[4];
        float clip[4];
        PointFillWorldPosition(vertex, formatFlags, params, worldPosition);
        PointFillTransform(params.ViewProjection, worldPosition, clip);
        result.X = clip[0] * params.ClipScaleX + clip[3] * params.ClipOffsetX;
        result.Y = clip[1] * params.ClipScaleY + clip[3] * params.ClipOffsetY;
        result.Z = clip[2];
        result.W = clip[3];
    }
    return std::isfinite(result.X) && std::isfinite(result.Y) && std::isfinite(result.Z) &&
           std::isfinite(result.W);
}

static bool ClipLinePatternSegment(const CKFFLineClipPosition &first, const CKFFLineClipPosition &second,
                                   bool depthClipEnabled, double &enter, double &leave)
{
    const double planes[6][2] = {
        {first.X + first.W, second.X + second.W},
        {first.W - first.X, second.W - second.X},
        {first.Y + first.W, second.Y + second.W},
        {first.W - first.Y, second.W - second.Y},
        {first.Z, second.Z},
        {first.W - first.Z, second.W - second.Z},
    };
    enter = 0.0;
    leave = 1.0;
    const int planeCount = depthClipEnabled ? 6 : 4;
    for (int plane = 0; plane < planeCount; ++plane) {
        const double a = planes[plane][0];
        const double b = planes[plane][1];
        if (a < 0.0 && b < 0.0)
            return false;
        if ((a < 0.0) != (b < 0.0)) {
            const double crossing = a / (a - b);
            if (a < 0.0)
                enter = (std::max)(enter, crossing);
            else
                leave = (std::min)(leave, crossing);
        }
    }
    return enter <= leave;
}

static CKFFLineClipPosition InterpolateLineClipPosition(const CKFFLineClipPosition &first,
                                                        const CKFFLineClipPosition &second, double t)
{
    CKFFLineClipPosition result;
    result.X = first.X + (second.X - first.X) * t;
    result.Y = first.Y + (second.Y - first.Y) * t;
    result.Z = first.Z + (second.Z - first.Z) * t;
    result.W = first.W + (second.W - first.W) * t;
    return result;
}

static bool LinePatternScreenPosition(const CKFFLineClipPosition &clip, const CKFFLinePatternParams &params,
                                      double &screenX, double &screenY)
{
    if (clip.W <= 1.0e-12)
        return false;
    const double ndcX = clip.X / clip.W;
    const double ndcY = clip.Y / clip.W;
    screenX = (ndcX + 1.0) * params.TargetWidth * 0.5;
    screenY = (1.0 - ndcY) * params.TargetHeight * 0.5;
    return std::isfinite(screenX) && std::isfinite(screenY);
}

CKBOOL CKTransientGeometry::CullPointFilledTriangles(const CKFFPointFillCullParams &params)
{
    if (params.CullMode == VXCULL_NONE || m_VertexData.IsEmpty())
        return TRUE;

    const CKDWORD elementCount = m_IndexCount ? m_IndexCount : m_VertexCount;
    if (elementCount > 0x7fffffffu / m_VertexStride)
        return FALSE;
    XArray<CKBYTE> kept;
    kept.Resize((int)(elementCount * m_VertexStride));
    const bool trackSources = !m_SourceVertexIndices.IsEmpty();
    XArray<CKDWORD> keptSources;
    if (trackSources)
        keptSources.Resize((int)elementCount);
    CKDWORD keptCount = 0;
    for (CKDWORD first = 0; first + 2 < elementCount; first += 3) {
        CKDWORD source[3];
        double x[3], y[3], w[3];
        for (int corner = 0; corner < 3; ++corner) {
            source[corner] = m_IndexCount
                                 ? (m_Index32 ? ((const CKDWORD *)m_IndexData.Begin())[first + corner]
                                              : ((const CKWORD *)m_IndexData.Begin())[first + corner])
                                 : first + corner;
            if (source[corner] >= m_VertexCount)
                return FALSE;
            if (!PointFillHomogeneousPosition(m_VertexData.Begin() + source[corner] * m_VertexStride,
                                              m_FormatFlags, params, x[corner], y[corner], w[corner]))
                return FALSE;
        }

        const double area = x[0] * (y[1] * w[2] - w[1] * y[2]) - y[0] * (x[1] * w[2] - w[1] * x[2]) +
                            w[0] * (x[1] * y[2] - y[1] * x[2]);
        if (!std::isfinite(area))
            return FALSE;
        bool culled = area == 0.0;
        if (!culled) {
            bool clockwise = (m_FormatFlags & CKFF_VF_POSITIONT) ? area > 0.0 : area < 0.0;
            if (params.InverseWinding)
                clockwise = !clockwise;
            culled = params.CullMode == VXCULL_CW ? clockwise : !clockwise;
        }
        if (culled)
            continue;
        for (int corner = 0; corner < 3; ++corner) {
            memcpy(kept.Begin() + keptCount * m_VertexStride,
                   m_VertexData.Begin() + source[corner] * m_VertexStride, m_VertexStride);
            if (trackSources)
                keptSources[keptCount] = m_SourceVertexIndices[source[corner]];
            ++keptCount;
        }
    }
    kept.Resize((int)(keptCount * m_VertexStride));
    m_VertexData.Swap(kept);
    if (trackSources) {
        keptSources.Resize((int)keptCount);
        m_SourceVertexIndices.Swap(keptSources);
    }
    m_VertexCount = keptCount;
    m_LastVertexBytes = keptCount * m_VertexStride;
    m_IndexData.Resize(0);
    m_IndexCount = 0;
    m_LastIndexBytes = 0;
    m_Index32 = FALSE;
    return TRUE;
}

CKBOOL CKTransientGeometry::ExpandPointFilledTriangles(const CKFFPointSpriteParams &params,
                                                       CKBOOL pointSprites,
                                                       const VxDrawPrimitiveData *sourceData)
{
    if (!sourceData || m_VertexData.IsEmpty() || m_VertexStride == 0)
        return FALSE;
    if ((sourceData->Flags & CKRST_DP_PSIZE) != 0 && m_SourceVertexIndices.Size() != (int)m_VertexCount)
        return FALSE;

    const CKDWORD elementCount = m_IndexCount ? m_IndexCount : m_VertexCount;
    const CKDWORD pointCount = elementCount / 3 * 3;
    const CKDWORD sourceStride = m_VertexStride;
    const bool pointOffsetWeight = params.BlendMode == CKFF_VERTEX_BLEND_TWEEN;
    const bool reusesPointOffsetAttribute = pointOffsetWeight
                                                ? (m_FormatFlags & CKFF_VF_BLENDWEIGHT) != 0
                                                : (m_FormatFlags & CKFF_VF_TWEENPOSITION) != 0;
    CKDWORD pointOffset = sourceStride;
    if (reusesPointOffsetAttribute) {
        pointOffset = (m_FormatFlags & CKFF_VF_POSITIONT) ? 16u : 12u;
        if (m_FormatFlags & CKFF_VF_NORMAL)
            pointOffset += 12;
        if (pointOffsetWeight) {
            if (m_FormatFlags & CKFF_VF_TWEENPOSITION)
                pointOffset += 12;
            if (m_FormatFlags & CKFF_VF_TWEENNORMAL)
                pointOffset += 12;
        }
    }
    const CKDWORD expandedStride = sourceStride + (reusesPointOffsetAttribute ? 0u : 2u * sizeof(float));
    if (pointCount == 0 || pointCount > 0x2aaaaaaau || pointCount > 0x7fffffffu / 4 / expandedStride)
        return FALSE;
    const CKDWORD vertexCapacity = pointCount * 4;
    const CKBOOL index32 = vertexCapacity > 0x10000u ? TRUE : FALSE;
    const CKDWORD indexSize = index32 ? 4u : 2u;
    if (pointCount > 0x7fffffffu / 6 / indexSize)
        return FALSE;

    XArray<CKBYTE> quads;
    XArray<CKBYTE> quadIndices;
    quads.Resize((int)(vertexCapacity * expandedStride));
    quadIndices.Resize((int)(pointCount * 6 * indexSize));

    const bool positionT = (m_FormatFlags & CKFF_VF_POSITIONT) != 0;
    CKDWORD texcoordOffset = positionT ? 16u : 12u;
    if (m_FormatFlags & CKFF_VF_NORMAL)
        texcoordOffset += 12;
    if (m_FormatFlags & CKFF_VF_TWEENPOSITION)
        texcoordOffset += 12;
    if (m_FormatFlags & CKFF_VF_TWEENNORMAL)
        texcoordOffset += 12;
    if (m_FormatFlags & CKFF_VF_BLENDWEIGHT)
        texcoordOffset += 12;
    if (m_FormatFlags & CKFF_VF_BLENDINDEX)
        texcoordOffset += 4;
    static const float pointUV[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};

    CKDWORD emitted = 0;
    for (CKDWORD point = 0; point < pointCount; ++point) {
        const CKDWORD vertexIndex = m_IndexCount
                                        ? (m_Index32 ? ((const CKDWORD *)m_IndexData.Begin())[point]
                                                     : ((const CKWORD *)m_IndexData.Begin())[point])
                                        : point;
        if (vertexIndex >= m_VertexCount)
            return FALSE;
        const CKBYTE *source = m_VertexData.Begin() + vertexIndex * sourceStride;
        const CKDWORD originalIndex =
            m_SourceVertexIndices.IsEmpty() ? vertexIndex : m_SourceVertexIndices[vertexIndex];
        if (originalIndex >= (CKDWORD)sourceData->VertexCount)
            return FALSE;
        const CKFFPointSpriteParams vertexParams =
            PointSpriteParamsForVertex(sourceData, originalIndex, m_FormatFlags, params);

        float center[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        memcpy(center, source, positionT ? 16 : 12);
        float pixelSize = 0.0f;
        if (positionT) {
            pixelSize = ComputePointSpriteSizeForDistance(vertexParams.Size, vertexParams.MinSize,
                                                          vertexParams.MaxSize, FALSE, vertexParams.ScaleA,
                                                          vertexParams.ScaleB, vertexParams.ScaleC, 0.0f);
        } else {
            float worldPosition[4];
            float viewPosition[4];
            PointFillWorldPosition(source, m_FormatFlags, vertexParams, worldPosition);
            PointFillTransform(vertexParams.View, worldPosition, viewPosition);
            const VxVector view(viewPosition[0], viewPosition[1], viewPosition[2]);
            pixelSize = ComputePointSpritePixelSize(view, vertexParams);
        }

        const CKDWORD base = emitted * 4;
        const float half = pixelSize * 0.5f;
        const float pointOffsets[4][2] = {{-half, -half}, {half, -half}, {half, half}, {-half, half}};
        for (int corner = 0; corner < 4; ++corner) {
            CKBYTE *dst = quads.Begin() + (base + corner) * expandedStride;
            memcpy(dst, source, sourceStride);
            memcpy(dst + pointOffset, pointOffsets[corner], sizeof(pointOffsets[corner]));
            if (pointSprites) {
                CKDWORD offset = texcoordOffset;
                for (int stage = 0; stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
                    if ((m_FormatFlags & CKFF_VF_TEXCOORD(stage)) == 0)
                        continue;
                    memcpy(dst + offset, pointUV[corner], sizeof(pointUV[corner]));
                    offset += 16;
                }
            }
        }
        if (index32) {
            CKDWORD *dst = (CKDWORD *)quadIndices.Begin() + emitted * 6;
            dst[0] = base;
            dst[1] = base + 1;
            dst[2] = base + 2;
            dst[3] = base;
            dst[4] = base + 2;
            dst[5] = base + 3;
        } else {
            CKWORD *dst = (CKWORD *)quadIndices.Begin() + emitted * 6;
            dst[0] = (CKWORD)base;
            dst[1] = (CKWORD)(base + 1);
            dst[2] = (CKWORD)(base + 2);
            dst[3] = (CKWORD)base;
            dst[4] = (CKWORD)(base + 2);
            dst[5] = (CKWORD)(base + 3);
        }
        ++emitted;
    }
    quads.Resize((int)(emitted * 4 * expandedStride));
    quadIndices.Resize((int)(emitted * 6 * indexSize));
    m_VertexData.Swap(quads);
    m_IndexData.Swap(quadIndices);
    m_SourceVertexIndices.Resize(0);
    m_FormatFlags |= CKFF_VF_POINTOFFSET;
    if (pointOffsetWeight)
        m_FormatFlags |= CKFF_VF_POINTOFFSET_WEIGHT;
    m_VertexStride = expandedStride;
    m_VertexCount = emitted * 4;
    m_IndexCount = emitted * 6;
    m_Index32 = index32;
    m_LastVertexBytes = m_VertexCount * m_VertexStride;
    m_LastIndexBytes = m_IndexCount * indexSize;
    return TRUE;
}

CKBOOL CKTransientGeometry::ExpandPatternedLines(VXPRIMITIVETYPE sourceType, CKBOOL wireframeTriangles,
                                                 const CKFFLinePatternParams &params)
{
    m_LinePatternSpans.Resize(0);
    if (m_VertexData.IsEmpty() || m_VertexStride == 0 || params.TargetWidth <= 0.0f ||
        params.TargetHeight <= 0.0f)
        return FALSE;

    const CKDWORD elementCount = m_IndexCount ? m_IndexCount : m_VertexCount;
    CKDWORD lineCount = 0;
    if (wireframeTriangles) {
        lineCount = (elementCount / 3u) * 3u;
    } else if (sourceType == VX_LINELIST) {
        lineCount = elementCount / 2u;
    } else if (sourceType == VX_LINESTRIP) {
        lineCount = elementCount > 1u ? elementCount - 1u : 0u;
    } else {
        return FALSE;
    }
    if (lineCount == 0 || lineCount > 0x3fffffffu)
        return FALSE;

    const CKDWORD sourceStride = m_VertexStride;
    const bool useWeight =
        (m_FormatFlags & CKFF_VF_POSITIONT) == 0 && params.BlendMode == CKFF_VERTEX_BLEND_TWEEN;
    const bool reusesAttribute = useWeight ? (m_FormatFlags & CKFF_VF_BLENDWEIGHT) != 0
                                           : (m_FormatFlags & CKFF_VF_TWEENPOSITION) != 0;
    CKDWORD phaseOffset = sourceStride;
    if (reusesAttribute) {
        phaseOffset = (m_FormatFlags & CKFF_VF_POSITIONT) ? 16u : 12u;
        if (m_FormatFlags & CKFF_VF_NORMAL)
            phaseOffset += 12u;
        if (useWeight) {
            if (m_FormatFlags & CKFF_VF_TWEENPOSITION)
                phaseOffset += 12u;
            if (m_FormatFlags & CKFF_VF_TWEENNORMAL)
                phaseOffset += 12u;
        }
    }
    const CKDWORD expandedStride = sourceStride + (reusesAttribute ? 0u : (CKDWORD)sizeof(float));
    const CKDWORD expandedVertexCount = lineCount * 2u;
    if (expandedVertexCount > 0x7fffffffu / expandedStride)
        return FALSE;

    XArray<CKBYTE> lines;
    lines.Resize((int)(expandedVertexCount * expandedStride));

    auto elementIndex = [this](CKDWORD element) -> CKDWORD {
        if (!m_IndexCount)
            return element;
        return m_Index32 ? ((const CKDWORD *)m_IndexData.Begin())[element]
                         : ((const CKWORD *)m_IndexData.Begin())[element];
    };
    CKDWORD emitted = 0;
    for (CKDWORD line = 0; line < lineCount; ++line) {
        CKDWORD firstElement = 0, secondElement = 0;
        if (wireframeTriangles) {
            const CKDWORD triangle = line / 3u;
            const CKDWORD edge = line % 3u;
            firstElement = triangle * 3u + edge;
            secondElement = triangle * 3u + ((edge + 1u) % 3u);
        } else if (sourceType == VX_LINELIST) {
            firstElement = line * 2u;
            secondElement = firstElement + 1u;
        } else {
            firstElement = line;
            secondElement = line + 1u;
        }

        const CKDWORD firstIndex = elementIndex(firstElement);
        const CKDWORD secondIndex = elementIndex(secondElement);
        if (firstIndex >= m_VertexCount || secondIndex >= m_VertexCount)
            return FALSE;
        const CKBYTE *first = m_VertexData.Begin() + firstIndex * sourceStride;
        const CKBYTE *second = m_VertexData.Begin() + secondIndex * sourceStride;

        CKFFLineClipPosition firstClip, secondClip;
        if (!LinePatternClipPosition(first, m_FormatFlags, params, firstClip) ||
            !LinePatternClipPosition(second, m_FormatFlags, params, secondClip))
            return FALSE;
        double clipEnter = 0.0, clipLeave = 1.0;
        const bool visible = ClipLinePatternSegment(firstClip, secondClip, params.DepthClipEnabled != FALSE,
                                                    clipEnter, clipLeave);
        double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
        if (visible) {
            const CKFFLineClipPosition clippedFirst =
                InterpolateLineClipPosition(firstClip, secondClip, clipEnter);
            const CKFFLineClipPosition clippedSecond =
                InterpolateLineClipPosition(firstClip, secondClip, clipLeave);
            if (!LinePatternScreenPosition(clippedFirst, params, x0, y0) ||
                !LinePatternScreenPosition(clippedSecond, params, x1, y1))
                return FALSE;
        }
        const double dx = x1 - x0;
        const double dy = y1 - y0;
        const bool xMajor = fabs(dx) >= fabs(dy);
        const double firstMajor = xMajor ? x0 : y0;
        const double secondMajor = xMajor ? x1 : y1;
        const double majorLow = (std::min)(firstMajor, secondMajor);
        const double majorHigh = (std::max)(firstMajor, secondMajor);
        const double phaseDirection = secondMajor >= firstMajor ? 1.0 : -1.0;
        const int majorLimit = (int)(xMajor ? params.TargetWidth : params.TargetHeight);
        int firstPixel = (int)floor(majorLow - 1.0);
        int lastPixel = (int)ceil(majorHigh + 1.0);
        firstPixel = (std::max)(0, (std::min)(majorLimit, firstPixel));
        lastPixel = (std::max)(0, (std::min)(majorLimit, lastPixel));
        int runStart = -1;
        for (int pixel = firstPixel; visible && pixel <= lastPixel; ++pixel) {
            bool enabled = false;
            if (pixel < lastPixel) {
                const double phase = fabs((double)pixel + 0.5 - firstMajor) /
                                     (double)(params.RepeatFactor ? params.RepeatFactor : 1u);
                const int bit = 15 - ((int)phase & 15);
                enabled = (params.Pattern & (1u << bit)) != 0;
            }
            if (enabled && runStart < 0) {
                runStart = pixel;
            } else if (!enabled && runStart >= 0) {
                if (m_LinePatternSpans.Size() == 0x7fffffff)
                    return FALSE;
                CKFFLinePatternSpan span = {};
                span.FirstVertex = emitted;
                if (xMajor) {
                    span.Scissor.left = runStart;
                    span.Scissor.top = 0;
                    span.Scissor.right = pixel;
                    span.Scissor.bottom = (int)params.TargetHeight;
                } else {
                    span.Scissor.left = 0;
                    span.Scissor.top = runStart;
                    span.Scissor.right = (int)params.TargetWidth;
                    span.Scissor.bottom = pixel;
                }
                m_LinePatternSpans.PushBack(span);
                runStart = -1;
            }
        }
        const double repeat = (double)(params.RepeatFactor ? params.RepeatFactor : 1u);
        float firstPhase = 0.0f;
        float secondPhase = 0.0f;
        if (visible) {
            // Store phase * clip-W. Perspective interpolation followed by
            // gl_FragCoord.w reconstructs a screen-linear phase, including
            // when an original endpoint lies on or behind the eye plane.
            if (xMajor) {
                const double halfWidth = params.TargetWidth * 0.5;
                firstPhase =
                    (float)(phaseDirection *
                            (halfWidth * firstClip.X + (halfWidth - firstMajor) * firstClip.W) / repeat);
                secondPhase =
                    (float)(phaseDirection *
                            (halfWidth * secondClip.X + (halfWidth - firstMajor) * secondClip.W) / repeat);
            } else {
                const double halfHeight = params.TargetHeight * 0.5;
                firstPhase =
                    (float)(phaseDirection *
                            (-halfHeight * firstClip.Y + (halfHeight - firstMajor) * firstClip.W) / repeat);
                secondPhase =
                    (float)(phaseDirection *
                            (-halfHeight * secondClip.Y + (halfHeight - firstMajor) * secondClip.W) /
                            repeat);
            }
        }

        CKBYTE *firstOut = lines.Begin() + emitted * expandedStride;
        CKBYTE *secondOut = firstOut + expandedStride;
        memcpy(firstOut, first, sourceStride);
        memcpy(secondOut, second, sourceStride);
        memcpy(firstOut + phaseOffset, &firstPhase, sizeof(firstPhase));
        memcpy(secondOut + phaseOffset, &secondPhase, sizeof(secondPhase));
        emitted += 2u;
    }

    m_VertexData.Swap(lines);
    m_IndexData.Resize(0);
    m_SourceVertexIndices.Resize(0);
    m_FormatFlags |= CKFF_VF_LINEPATTERN;
    if (useWeight)
        m_FormatFlags |= CKFF_VF_LINEPATTERN_WEIGHT;
    m_VertexStride = expandedStride;
    m_VertexCount = emitted;
    m_IndexCount = 0;
    m_Index32 = FALSE;
    m_LastVertexBytes = emitted * expandedStride;
    m_LastIndexBytes = 0;
    return TRUE;
}

CKBOOL CKTransientGeometry::ExpandAntialiasedLines(VXPRIMITIVETYPE sourceType,
                                                   const CKFFLinePatternParams &params, CKBOOL patterned)
{
    m_LinePatternSpans.Resize(0);
    if (m_VertexData.IsEmpty() || m_VertexStride == 0 || params.TargetWidth <= 0.0f ||
        params.TargetHeight <= 0.0f)
        return FALSE;

    const CKDWORD elementCount = m_IndexCount ? m_IndexCount : m_VertexCount;
    CKDWORD lineCount = 0;
    if (sourceType == VX_LINELIST)
        lineCount = elementCount / 2u;
    else if (sourceType == VX_LINESTRIP)
        lineCount = elementCount > 1u ? elementCount - 1u : 0u;
    else
        return FALSE;
    if (lineCount == 0)
        return FALSE;

    const CKDWORD sourceStride = m_VertexStride;
    const bool useWeight =
        (m_FormatFlags & CKFF_VF_POSITIONT) == 0 && params.BlendMode == CKFF_VERTEX_BLEND_TWEEN;
    const bool reusesAttribute = useWeight ? (m_FormatFlags & CKFF_VF_BLENDWEIGHT) != 0
                                           : (m_FormatFlags & CKFF_VF_TWEENPOSITION) != 0;
    CKDWORD auxiliaryOffset = sourceStride;
    if (reusesAttribute) {
        auxiliaryOffset = (m_FormatFlags & CKFF_VF_POSITIONT) ? 16u : 12u;
        if (m_FormatFlags & CKFF_VF_NORMAL)
            auxiliaryOffset += 12u;
        if (useWeight) {
            if (m_FormatFlags & CKFF_VF_TWEENPOSITION)
                auxiliaryOffset += 12u;
            if (m_FormatFlags & CKFF_VF_TWEENNORMAL)
                auxiliaryOffset += 12u;
        }
    }
    const CKDWORD expandedStride = sourceStride + (reusesAttribute ? 0u : 3u * (CKDWORD)sizeof(float));
    if (lineCount > 0x7fffffffu / 4u / expandedStride ||
        lineCount > 0x7fffffffu / 6u / (CKDWORD)sizeof(CKDWORD))
        return FALSE;

    const CKDWORD vertexCapacity = lineCount * 4u;
    const CKBOOL index32 = vertexCapacity > 0x10000u ? TRUE : FALSE;
    const CKDWORD indexSize = index32 ? 4u : 2u;
    XArray<CKBYTE> quads;
    XArray<CKBYTE> quadIndices;
    quads.Resize((int)(vertexCapacity * expandedStride));
    quadIndices.Resize((int)(lineCount * 6u * indexSize));

    auto elementIndex = [this](CKDWORD element) -> CKDWORD {
        if (!m_IndexCount)
            return element;
        return m_Index32 ? ((const CKDWORD *)m_IndexData.Begin())[element]
                         : ((const CKWORD *)m_IndexData.Begin())[element];
    };

    CKDWORD emitted = 0;
    for (CKDWORD line = 0; line < lineCount; ++line) {
        const CKDWORD firstElement = sourceType == VX_LINELIST ? line * 2u : line;
        const CKDWORD secondElement = firstElement + 1u;
        const CKDWORD firstIndex = elementIndex(firstElement);
        const CKDWORD secondIndex = elementIndex(secondElement);
        if (firstIndex >= m_VertexCount || secondIndex >= m_VertexCount)
            return FALSE;
        const CKBYTE *first = m_VertexData.Begin() + firstIndex * sourceStride;
        const CKBYTE *second = m_VertexData.Begin() + secondIndex * sourceStride;

        CKFFLineClipPosition firstClip, secondClip;
        if (!LinePatternClipPosition(first, m_FormatFlags, params, firstClip) ||
            !LinePatternClipPosition(second, m_FormatFlags, params, secondClip))
            return FALSE;
        double clipEnter = 0.0, clipLeave = 1.0;
        if (!ClipLinePatternSegment(firstClip, secondClip, params.DepthClipEnabled != FALSE, clipEnter,
                                    clipLeave))
            continue;
        const CKFFLineClipPosition clippedFirst =
            InterpolateLineClipPosition(firstClip, secondClip, clipEnter);
        const CKFFLineClipPosition clippedSecond =
            InterpolateLineClipPosition(firstClip, secondClip, clipLeave);
        double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
        if (!LinePatternScreenPosition(clippedFirst, params, x0, y0) ||
            !LinePatternScreenPosition(clippedSecond, params, x1, y1))
            continue;

        const double dx = x1 - x0;
        const double dy = y1 - y0;
        const double length = sqrt(dx * dx + dy * dy);
        if (!(length > 1.0e-9) || !std::isfinite(length))
            continue;
        const float normalX = (float)(-dy / length);
        const float normalY = (float)(dx / length);

        float firstPhase = 0.0f;
        float secondPhase = 0.0f;
        if (patterned) {
            const bool xMajor = fabs(dx) >= fabs(dy);
            const double firstMajor = xMajor ? x0 : y0;
            const double secondMajor = xMajor ? x1 : y1;
            const double majorLow = (std::min)(firstMajor, secondMajor);
            const double majorHigh = (std::max)(firstMajor, secondMajor);
            const double phaseDirection = secondMajor >= firstMajor ? 1.0 : -1.0;
            const int majorLimit = (int)(xMajor ? params.TargetWidth : params.TargetHeight);
            int firstPixel = (int)floor(majorLow - 1.0);
            int lastPixel = (int)ceil(majorHigh + 1.0);
            firstPixel = (std::max)(0, (std::min)(majorLimit, firstPixel));
            lastPixel = (std::max)(0, (std::min)(majorLimit, lastPixel));
            int runStart = -1;
            for (int pixel = firstPixel; pixel <= lastPixel; ++pixel) {
                bool enabled = false;
                if (pixel < lastPixel) {
                    const double phase = fabs((double)pixel + 0.5 - firstMajor) /
                                         (double)(params.RepeatFactor ? params.RepeatFactor : 1u);
                    const int bit = 15 - ((int)phase & 15);
                    enabled = (params.Pattern & (1u << bit)) != 0;
                }
                if (enabled && runStart < 0) {
                    runStart = pixel;
                } else if (!enabled && runStart >= 0) {
                    if (m_LinePatternSpans.Size() == 0x7fffffff)
                        return FALSE;
                    CKFFLinePatternSpan span = {};
                    span.FirstVertex = emitted * 4u;
                    if (xMajor) {
                        span.Scissor.left = runStart;
                        span.Scissor.top = 0;
                        span.Scissor.right = pixel;
                        span.Scissor.bottom = (int)params.TargetHeight;
                    } else {
                        span.Scissor.left = 0;
                        span.Scissor.top = runStart;
                        span.Scissor.right = (int)params.TargetWidth;
                        span.Scissor.bottom = pixel;
                    }
                    m_LinePatternSpans.PushBack(span);
                    runStart = -1;
                }
            }

            const double repeat = (double)(params.RepeatFactor ? params.RepeatFactor : 1u);
            if (xMajor) {
                const double halfWidth = params.TargetWidth * 0.5;
                firstPhase =
                    (float)(phaseDirection *
                            (halfWidth * firstClip.X + (halfWidth - firstMajor) * firstClip.W) / repeat);
                secondPhase =
                    (float)(phaseDirection *
                            (halfWidth * secondClip.X + (halfWidth - firstMajor) * secondClip.W) / repeat);
            } else {
                const double halfHeight = params.TargetHeight * 0.5;
                firstPhase =
                    (float)(phaseDirection *
                            (-halfHeight * firstClip.Y + (halfHeight - firstMajor) * firstClip.W) / repeat);
                secondPhase =
                    (float)(phaseDirection *
                            (-halfHeight * secondClip.Y + (halfHeight - firstMajor) * secondClip.W) /
                            repeat);
            }
        }

        const CKDWORD base = emitted * 4u;
        const CKBYTE *sources[4] = {first, first, second, second};
        const float phases[4] = {firstPhase, firstPhase, secondPhase, secondPhase};
        const float offsets[4][2] = {
            {-normalX, -normalY}, {normalX, normalY}, {normalX, normalY}, {-normalX, -normalY}};
        for (int corner = 0; corner < 4; ++corner) {
            CKBYTE *dst = quads.Begin() + (base + (CKDWORD)corner) * expandedStride;
            memcpy(dst, sources[corner], sourceStride);
            float auxiliary[3] = {offsets[corner][0], offsets[corner][1], phases[corner]};
            memcpy(dst + auxiliaryOffset, auxiliary, sizeof(auxiliary));
        }
        if (index32) {
            CKDWORD *dst = (CKDWORD *)quadIndices.Begin() + emitted * 6u;
            dst[0] = base;
            dst[1] = base + 1u;
            dst[2] = base + 2u;
            dst[3] = base;
            dst[4] = base + 2u;
            dst[5] = base + 3u;
        } else {
            CKWORD *dst = (CKWORD *)quadIndices.Begin() + emitted * 6u;
            dst[0] = (CKWORD)base;
            dst[1] = (CKWORD)(base + 1u);
            dst[2] = (CKWORD)(base + 2u);
            dst[3] = (CKWORD)base;
            dst[4] = (CKWORD)(base + 2u);
            dst[5] = (CKWORD)(base + 3u);
        }
        ++emitted;
    }

    quads.Resize((int)(emitted * 4u * expandedStride));
    quadIndices.Resize((int)(emitted * 6u * indexSize));
    m_VertexData.Swap(quads);
    m_IndexData.Swap(quadIndices);
    m_SourceVertexIndices.Resize(0);
    m_FormatFlags |= CKFF_VF_EDGEANTIALIAS;
    if (useWeight)
        m_FormatFlags |= CKFF_VF_EDGEANTIALIAS_WEIGHT;
    if (patterned) {
        m_FormatFlags |= CKFF_VF_LINEPATTERN;
        if (useWeight)
            m_FormatFlags |= CKFF_VF_LINEPATTERN_WEIGHT;
    }
    m_VertexStride = expandedStride;
    m_VertexCount = emitted * 4u;
    m_IndexCount = emitted * 6u;
    m_Index32 = index32;
    m_LastVertexBytes = m_VertexCount * m_VertexStride;
    m_LastIndexBytes = m_IndexCount * indexSize;
    return TRUE;
}

void CKTransientGeometry::Clear()
{
    m_VertexData.Resize(0);
    m_IndexData.Resize(0);
    m_SourceVertexIndices.Resize(0);
    m_LinePatternSpans.Resize(0);
    m_FormatFlags = 0;
    m_VertexCount = 0;
    m_VertexStride = 0;
    m_IndexCount = 0;
    m_Index32 = FALSE;
    m_LastVertexBytes = 0;
    m_LastIndexBytes = 0;
}

CKBOOL CKTransientGeometry::Prepare(VXPRIMITIVETYPE primType, CKWORD *indices, int indexCount,
                                    VxDrawPrimitiveData *data, CKDWORD wrapMode, CKBOOL pointSprites,
                                    const CKFFPointSpriteParams *pointParams,
                                    const CKBYTE *texcoordComponentCounts, const CKDWORD *wrapModes,
                                    CKBOOL trackSourceIndices)
{
    if (!data || data->VertexCount <= 0)
        return FALSE;
    Clear();

    // Determine vertex format from data
    const CKDWORD formatFlags = CKFFVertexLayout::DrawPrimitiveDataToFormatFlags(data);

    const CKDWORD stride = CKFFVertexLayout::ComputeStride(formatFlags);
    if (stride == 0)
        return FALSE;
    m_FormatFlags = formatFlags;
    m_VertexStride = stride;

    CKDWORD vertexCount = data->VertexCount;
    if (indices && indexCount > 0) {
        for (int i = 0; i < indexCount; ++i) {
            if (indices[i] >= vertexCount)
                return FALSE;
        }
    }

    if ((pointSprites || pointParams) && primType == VX_POINTLIST && data->PositionPtr) {
        CKFFPointSpriteParams params;
        if (pointParams) {
            params = *pointParams;
        } else {
            params.Size = 1.0f;
            params.MinSize = 1.0f;
            params.MaxSize = 64.0f;
            params.ScaleEnable = FALSE;
            params.ScaleA = 1.0f;
            params.ScaleB = 0.0f;
            params.ScaleC = 0.0f;
            params.World = VxMatrix::Identity();
            params.View = VxMatrix::Identity();
            params.Projection = VxMatrix::Identity();
            params.ViewportWidth = 1.0f;
            params.ViewportHeight = 1.0f;
        }
        const CKDWORD pointCount = indices && indexCount > 0 ? (CKDWORD)indexCount : vertexCount;
        if (pointCount > 0x2aaaaaaau)
            return FALSE;
        const CKDWORD spriteIndexCount = pointCount * 6;
        const CKDWORD spriteVertexCount = pointCount * 4;
        const CKBOOL index32 = spriteVertexCount > 0x10000u ? TRUE : FALSE;
        const CKDWORD indexSize = index32 ? 4u : 2u;
        if (spriteVertexCount > 0x7fffffffu / stride || spriteIndexCount > 0x7fffffffu / indexSize)
            return FALSE;
        m_VertexCount = spriteVertexCount;
        m_IndexCount = spriteIndexCount;
        m_Index32 = index32;
        m_LastVertexBytes = spriteVertexCount * stride;
        m_LastIndexBytes = spriteIndexCount * indexSize;
        m_VertexData.Resize((int)m_LastVertexBytes);
        m_IndexData.Resize((int)m_LastIndexBytes);
        CKBYTE *vertexData = m_VertexData.Begin();
        CKBYTE *indexData = m_IndexData.Begin();

        VxMatrix invWorld;
        VxMatrix invView;
        Vx3DInverseMatrix(invWorld, params.World);
        Vx3DInverseMatrix(invView, params.View);
        VxVector cameraRightWorld(invView[0][0], invView[0][1], invView[0][2]);
        VxVector cameraUpWorld(invView[1][0], invView[1][1], invView[1][2]);
        VxVector cameraRightLocal = TransformDirection(cameraRightWorld, invWorld);
        VxVector cameraUpLocal = TransformDirection(cameraUpWorld, invWorld);

        const float uv[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
        for (CKDWORD i = 0; i < pointCount; ++i) {
            const CKDWORD srcIndex = indices && indexCount > 0 ? indices[i] : i;
            const CKFFPointSpriteParams vertexParams =
                PointSpriteParamsForVertex(data, srcIndex, formatFlags, params);
            float pointTexcoords[4][CKFF_MAX_TEXTURE_STAGES][4] = {};
            if (pointSprites) {
                for (int corner = 0; corner < 4; ++corner) {
                    for (int stage = 0; stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
                        pointTexcoords[corner][stage][0] = uv[corner][0];
                        pointTexcoords[corner][stage][1] = uv[corner][1];
                    }
                }
            }
            const CKBYTE *src = (const CKBYTE *)data->PositionPtr + srcIndex * data->PositionStride;
            float pos3[4] = {};
            if (formatFlags & CKFF_VF_POSITIONT) {
                memcpy(pos3, src, 16);
                const float x = pos3[0];
                const float y = pos3[1];
                const VxVector center(x, y, pos3[2]);
                const float half =
                    ComputePointSpriteSizeForDistance(vertexParams.Size, vertexParams.MinSize,
                                                      vertexParams.MaxSize, FALSE, vertexParams.ScaleA,
                                                      vertexParams.ScaleB, vertexParams.ScaleC, 0.0f) *
                    0.5f;
                float corners[4][4] = {{x - half, y - half, pos3[2], pos3[3]},
                                       {x + half, y - half, pos3[2], pos3[3]},
                                       {x + half, y + half, pos3[2], pos3[3]},
                                       {x - half, y + half, pos3[2], pos3[3]}};
                for (int j = 0; j < 4; ++j)
                    InterleaveVertex(vertexData, stride, i * 4 + j, srcIndex, formatFlags, data, nullptr,
                                     corners[j], texcoordComponentCounts,
                                     pointSprites ? &pointTexcoords[j][0][0] : nullptr);
            } else {
                memcpy(pos3, src, 12);
                const VxVector center(pos3[0], pos3[1], pos3[2]);
                const VxVector worldPos = TransformPoint(center, vertexParams.World);
                const VxVector viewPos = TransformPoint(worldPos, vertexParams.View);
                const float pixelSize = ComputePointSpritePixelSize(viewPos, vertexParams);
                float clipW = HomogeneousW(viewPos, vertexParams.Projection);
                if (clipW < 0.0f)
                    clipW = -clipW;
                if (clipW < 0.000001f)
                    clipW = 1.0f;
                const float projectionX = fabsf(vertexParams.Projection[0][0]);
                const float projectionY = fabsf(vertexParams.Projection[1][1]);
                const float viewportWidth =
                    vertexParams.ViewportWidth > 0.0f ? vertexParams.ViewportWidth : 1.0f;
                const float viewportHeight =
                    vertexParams.ViewportHeight > 0.0f ? vertexParams.ViewportHeight : 1.0f;
                const float halfX = projectionX > 0.000001f
                                        ? pixelSize * clipW / (viewportWidth * projectionX)
                                        : pixelSize * 0.5f;
                const float halfY = projectionY > 0.000001f
                                        ? pixelSize * clipW / (viewportHeight * projectionY)
                                        : pixelSize * 0.5f;
                const VxVector right = cameraRightLocal * halfX;
                const VxVector up = cameraUpLocal * halfY;
                VxVector cornerVecs[4] = {center - right - up, center + right - up, center + right + up,
                                          center - right + up};
                float corners[4][3] = {{cornerVecs[0].x, cornerVecs[0].y, cornerVecs[0].z},
                                       {cornerVecs[1].x, cornerVecs[1].y, cornerVecs[1].z},
                                       {cornerVecs[2].x, cornerVecs[2].y, cornerVecs[2].z},
                                       {cornerVecs[3].x, cornerVecs[3].y, cornerVecs[3].z}};
                for (int j = 0; j < 4; ++j)
                    InterleaveVertex(vertexData, stride, i * 4 + j, srcIndex, formatFlags, data, nullptr,
                                     corners[j], texcoordComponentCounts,
                                     pointSprites ? &pointTexcoords[j][0][0] : nullptr);
            }

            const CKDWORD base = i * 4;
            if (index32) {
                CKDWORD *out = (CKDWORD *)indexData + i * 6;
                out[0] = base;
                out[1] = base + 1;
                out[2] = base + 2;
                out[3] = base;
                out[4] = base + 2;
                out[5] = base + 3;
            } else {
                CKWORD *out = (CKWORD *)indexData + i * 6;
                out[0] = (CKWORD)base;
                out[1] = (CKWORD)(base + 1);
                out[2] = (CKWORD)(base + 2);
                out[3] = (CKWORD)base;
                out[4] = (CKWORD)(base + 2);
                out[5] = (CKWORD)(base + 3);
            }
        }

        CK_FRAME_COST_ADD_TRANSIENT_PREPARE(m_LastVertexBytes, m_LastIndexBytes, FALSE);
        return TRUE;
    }

    CKDWORD activeWrapModes[CKFF_MAX_TEXTURE_STAGES] = {};
    activeWrapModes[0] = wrapMode;
    if (wrapModes)
        memcpy(activeWrapModes, wrapModes, sizeof(activeWrapModes));

    bool wrapTexcoords = false;
    if (SupportsWrapTopology(primType)) {
        for (int stage = 0; stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
            if ((formatFlags & CKFF_VF_TEXCOORD(stage)) == 0)
                continue;
            const void *texcoord = stage == 0 ? data->TexCoordPtr : data->TexCoordPtrs[stage - 1];
            if ((activeWrapModes[stage] & VXWRAP_MASK) != 0 && texcoord) {
                wrapTexcoords = true;
                break;
            }
        }
    }

    if (wrapTexcoords) {
        int srcCount = (indices && indexCount > 0) ? indexCount : (int)vertexCount;
        const int primitiveVertexCount = (primType == VX_LINELIST || primType == VX_LINESTRIP) ? 2 : 3;
        if (srcCount < primitiveVertexCount)
            return FALSE;

        XArray<CKDWORD> sourceIndices;
        if (indices && indexCount > 0) {
            sourceIndices.Resize(indexCount);
            for (int i = 0; i < indexCount; ++i)
                sourceIndices[i] = indices[i];
        } else {
            sourceIndices.Resize(srcCount);
            for (int i = 0; i < srcCount; ++i)
                sourceIndices[i] = (CKDWORD)i;
        }

        XArray<CKDWORD> primitiveIndices;
        if (primType == VX_TRIANGLELIST) {
            const int triIndexCount = (srcCount / 3) * 3;
            if (triIndexCount <= 0)
                return FALSE;
            primitiveIndices.Resize(triIndexCount);
            for (int i = 0; i < triIndexCount; ++i)
                primitiveIndices[i] = sourceIndices[i];
        } else if (primType == VX_TRIANGLEFAN || primType == VX_TRIANGLESTRIP) {
            const int maxTriListIndices = (srcCount - 2) * 3;
            if (maxTriListIndices <= 0)
                return FALSE;
            primitiveIndices.Resize(maxTriListIndices);
            int outCount = 0;
            for (int i = 0; i < srcCount - 2; ++i) {
                if (primType == VX_TRIANGLEFAN) {
                    primitiveIndices[outCount++] = sourceIndices[0];
                    primitiveIndices[outCount++] = sourceIndices[i + 1];
                } else if (i & 1) {
                    primitiveIndices[outCount++] = sourceIndices[i + 1];
                    primitiveIndices[outCount++] = sourceIndices[i];
                } else {
                    primitiveIndices[outCount++] = sourceIndices[i];
                    primitiveIndices[outCount++] = sourceIndices[i + 1];
                }
                primitiveIndices[outCount++] = sourceIndices[i + 2];
            }
        } else if (primType == VX_LINELIST) {
            const int lineIndexCount = (srcCount / 2) * 2;
            if (lineIndexCount <= 0)
                return FALSE;
            primitiveIndices.Resize(lineIndexCount);
            for (int i = 0; i < lineIndexCount; ++i)
                primitiveIndices[i] = sourceIndices[i];
        } else {
            const int lineIndexCount = (srcCount - 1) * 2;
            primitiveIndices.Resize(lineIndexCount);
            for (int i = 0; i < srcCount - 1; ++i) {
                primitiveIndices[i * 2] = sourceIndices[i];
                primitiveIndices[i * 2 + 1] = sourceIndices[i + 1];
            }
        }

        if (primitiveIndices.IsEmpty())
            return FALSE;

        const CKDWORD expandedVertexCount = (CKDWORD)primitiveIndices.Size();
        if (expandedVertexCount > 0x7fffffffu / stride)
            return FALSE;
        m_VertexCount = expandedVertexCount;
        m_LastVertexBytes = expandedVertexCount * stride;
        m_VertexData.Resize((int)m_LastVertexBytes);
        if (trackSourceIndices)
            m_SourceVertexIndices.Resize((int)expandedVertexCount);
        CKBYTE *vertexData = m_VertexData.Begin();

        for (int i = 0; i < primitiveIndices.Size(); i += primitiveVertexCount) {
            float texcoords[3][CKFF_MAX_TEXTURE_STAGES][4] = {};
            for (int stage = 0; stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
                if ((formatFlags & CKFF_VF_TEXCOORD(stage)) == 0)
                    continue;
                const CKDWORD componentCount = TexcoordComponentCount(texcoordComponentCounts, stage);
                float stageTexcoords[3][4];
                for (int j = 0; j < primitiveVertexCount; ++j) {
                    ReadTexcoord(data, stage, primitiveIndices[i + j], componentCount, stageTexcoords[j]);
                }
                AdjustPrimitiveWrapTexcoords(stageTexcoords, primitiveVertexCount, activeWrapModes[stage],
                                             componentCount);
                for (int j = 0; j < primitiveVertexCount; ++j)
                    memcpy(texcoords[j][stage], stageTexcoords[j], sizeof(stageTexcoords[j]));
            }
            for (int j = 0; j < primitiveVertexCount; ++j) {
                InterleaveVertex(vertexData, stride, (CKDWORD)(i + j), primitiveIndices[i + j], formatFlags,
                                 data, nullptr, nullptr, texcoordComponentCounts, &texcoords[j][0][0]);
                if (trackSourceIndices)
                    m_SourceVertexIndices[i + j] = primitiveIndices[i + j];
            }
        }

        CK_FRAME_COST_ADD_TRANSIENT_PREPARE(m_LastVertexBytes, m_LastIndexBytes,
                                            primType == VX_TRIANGLEFAN || primType == VX_TRIANGLESTRIP);
        return TRUE;
    }

    CKDWORD transientIndexCount = 0;
    if (primType == VX_TRIANGLEFAN || primType == VX_TRIANGLESTRIP) {
        const int srcCount = (indices && indexCount > 0) ? indexCount : (int)vertexCount;
        const int maxTriListIndices = (srcCount - 2) * 3;
        if (maxTriListIndices <= 0)
            return FALSE;
        transientIndexCount = (CKDWORD)maxTriListIndices;
    } else if (indices && indexCount > 0) {
        transientIndexCount = (CKDWORD)indexCount;
    }

    if (vertexCount > 0x7fffffffu / stride)
        return FALSE;
    m_VertexCount = vertexCount;
    m_LastVertexBytes = vertexCount * stride;
    m_VertexData.Resize((int)m_LastVertexBytes);
    if (trackSourceIndices) {
        m_SourceVertexIndices.Resize((int)vertexCount);
        for (CKDWORD i = 0; i < vertexCount; ++i)
            m_SourceVertexIndices[i] = i;
    }

    InterleaveVertices(m_VertexData.Begin(), stride, vertexCount, formatFlags, data,
                       texcoordComponentCounts);

    // Handle indices and topology conversion
    if (primType == VX_TRIANGLEFAN || primType == VX_TRIANGLESTRIP) {
        // Fans have no native topology; strips share the list path.
        int srcCount = (indices && indexCount > 0) ? indexCount : (int)vertexCount;

        if (transientIndexCount > 0x7fffffffu / sizeof(CKWORD))
            return FALSE;
        m_IndexCount = transientIndexCount;
        m_Index32 = FALSE;
        m_LastIndexBytes = transientIndexCount * sizeof(CKWORD);
        m_IndexData.Resize((int)m_LastIndexBytes);

        if (indices && indexCount > 0) {
            ConvertPrimitiveToTriangleList(primType, indices, srcCount, (CKWORD *)m_IndexData.Begin());
        } else {
            // Generate sequential indices for non-indexed fan/strip
            m_TempIndices.Resize(srcCount);
            for (int i = 0; i < srcCount; i++)
                m_TempIndices[i] = (CKWORD)i;
            ConvertPrimitiveToTriangleList(primType, m_TempIndices.Begin(), srcCount,
                                           (CKWORD *)m_IndexData.Begin());
        }
    } else if (indices && indexCount > 0) {
        // Triangle list or line list with explicit indices
        if ((CKDWORD)indexCount > 0x7fffffffu / sizeof(CKWORD))
            return FALSE;
        m_IndexCount = (CKDWORD)indexCount;
        m_Index32 = FALSE;
        m_LastIndexBytes = (CKDWORD)indexCount * sizeof(CKWORD);
        m_IndexData.Resize((int)m_LastIndexBytes);
        memcpy(m_IndexData.Begin(), indices, m_LastIndexBytes);
    }

    CK_FRAME_COST_ADD_TRANSIENT_PREPARE(m_LastVertexBytes, m_LastIndexBytes,
                                        primType == VX_TRIANGLEFAN || primType == VX_TRIANGLESTRIP);
    return TRUE;
}

void CKTransientGeometry::InterleaveVertices(void *dst, CKDWORD stride, CKDWORD vertexCount,
                                             CKDWORD formatFlags, VxDrawPrimitiveData *data,
                                             const CKBYTE *texcoordComponentCounts)
{
    CKRE_PROFILE_SCOPE("CKRE.FFP.Interleave");

    // DrawPrimitiveDataToFormatFlags produces these common layouts for
    // the ordinary mesh/particle path. Hoist format, default and stream
    // decisions out of the vertex loop instead of rechecking every optional
    // attribute and all eight texture stages for every vertex.
    const CKDWORD common = CKFF_VF_TEXCOORD0 | CKFF_VF_COLOR0 | CKFF_VF_COLOR1;
    const bool position3 = formatFlags == (common | CKFF_VF_POSITION);
    const CKDWORD lit = common | CKFF_VF_POSITION | CKFF_VF_NORMAL;
    const bool dualUV = formatFlags == (lit | CKFF_VF_TEXCOORD1) &&
                        TexcoordComponentCount(texcoordComponentCounts, 0) == 2 &&
                        TexcoordComponentCount(texcoordComponentCounts, 1) == 2;
    const bool positionNormal = formatFlags == lit || dualUV;
    const bool positionT = formatFlags == (common | CKFF_VF_POSITIONT);
    if (data && (position3 || positionNormal || positionT)) {
        const CKDWORD texcoordComponentCount = TexcoordComponentCount(texcoordComponentCounts, 0);
        const CKDWORD texcoordBytes = texcoordComponentCount * sizeof(float);
        const CKDWORD positionBytes = positionT ? 16 : 12;
        const CKDWORD normalOffset = positionBytes;
        const CKDWORD texcoordOffset = normalOffset + (positionNormal ? 12 : 0);
        const CKDWORD color0Offset = texcoordOffset + (dualUV ? 32 : 16);
        const CKDWORD color1Offset = color0Offset + 4;
        const float defaultPosition3[3] = {0.0f, 0.0f, 0.0f};
        const float defaultPositionT[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const float defaultNormal[3] = {0.0f, 0.0f, 1.0f};
        const float defaultTexcoord[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        const CKBYTE *positions = data->PositionPtr
                                      ? (const CKBYTE *)data->PositionPtr
                                      : (const CKBYTE *)(positionT ? (const void *)defaultPositionT
                                                                   : (const void *)defaultPosition3);
        const CKDWORD positionStride = data->PositionPtr ? data->PositionStride : 0;
        const CKBYTE *normals =
            data->NormalPtr ? (const CKBYTE *)data->NormalPtr : (const CKBYTE *)defaultNormal;
        const CKDWORD normalStride = data->NormalPtr ? data->NormalStride : 0;
        const CKBYTE *texcoords =
            data->TexCoordPtr ? (const CKBYTE *)data->TexCoordPtr : (const CKBYTE *)defaultTexcoord;
        const CKDWORD texcoordStride = data->TexCoordPtr ? data->TexCoordStride : 0;
        const CKBYTE *colors =
            (data->Flags & CKRST_DP_DIFFUSE) && data->ColorPtr ? (const CKBYTE *)data->ColorPtr : nullptr;
        const CKBYTE *specular = (data->Flags & CKRST_DP_SPECULAR) && data->SpecularColorPtr
                                     ? (const CKBYTE *)data->SpecularColorPtr
                                     : nullptr;
        const CKDWORD defaultSpecular = positionT ? 0xFF000000u : 0x00000000u;
        CKBYTE *out = (CKBYTE *)dst;
        if (texcoordComponentCount == 2) {
            const CKBYTE *uv1 = dualUV && data->TexCoordPtrs[0]
                                    ? (const CKBYTE *)data->TexCoordPtrs[0]
                                    : (const CKBYTE *)defaultTexcoord;
            const CKDWORD uv1Stride = dualUV && data->TexCoordPtrs[0] ? data->TexCoordStrides[0] : 0;
            for (CKDWORD i = 0; i < vertexCount; ++i) {
                if (positionT)
                    memcpy(out, positions, 16);
                else
                    memcpy(out, positions, 12);
                if (positionNormal)
                    memcpy(out + normalOffset, normals, 12);
                memcpy(out + texcoordOffset, texcoords, 8);
                memset(out + texcoordOffset + 8, 0, 8);
                if (dualUV) {
                    memcpy(out + texcoordOffset + 16, uv1 + i * uv1Stride, 8);
                    memset(out + texcoordOffset + 24, 0, 8);
                }

                CKDWORD color0 = 0xFFFFFFFFu;
                if (colors) {
                    memcpy(&color0, colors, 4);
                    color0 = ConvertArgbToAbgr(color0);
                }
                memcpy(out + color0Offset, &color0, 4);
                CKDWORD color1 = defaultSpecular;
                if (specular) {
                    memcpy(&color1, specular, 4);
                    color1 = ConvertArgbToAbgr(color1);
                }
                memcpy(out + color1Offset, &color1, 4);

                out += stride;
                positions += positionStride;
                normals += normalStride;
                texcoords += texcoordStride;
                if (colors)
                    colors += data->ColorStride;
                if (specular)
                    specular += data->SpecularColorStride;
            }
            return;
        }

        for (CKDWORD i = 0; i < vertexCount; ++i) {
            memcpy(out, positions, positionBytes);
            if (positionNormal)
                memcpy(out + normalOffset, normals, 12);
            memcpy(out + texcoordOffset, texcoords, texcoordBytes);
            if (texcoordBytes < 16)
                memset(out + texcoordOffset + texcoordBytes, 0, 16 - texcoordBytes);

            CKDWORD color0 = 0xFFFFFFFFu;
            if (colors) {
                memcpy(&color0, colors, 4);
                color0 = ConvertArgbToAbgr(color0);
            }
            memcpy(out + color0Offset, &color0, 4);
            CKDWORD color1 = defaultSpecular;
            if (specular) {
                memcpy(&color1, specular, 4);
                color1 = ConvertArgbToAbgr(color1);
            }
            memcpy(out + color1Offset, &color1, 4);

            out += stride;
            positions += positionStride;
            normals += normalStride;
            texcoords += texcoordStride;
            if (colors)
                colors += data->ColorStride;
            if (specular)
                specular += data->SpecularColorStride;
        }
        return;
    }
    for (CKDWORD i = 0; i < vertexCount; i++) {
        InterleaveVertex(dst, stride, i, i, formatFlags, data, nullptr, nullptr, texcoordComponentCounts);
    }
}

void CKTransientGeometry::AdjustTriangleWrapTexcoords(float uv[3][2], CKDWORD wrapMode)
{
    CKRSTAdjustTriangleWrapTexcoords(uv, wrapMode);
}

void CKTransientGeometry::AdjustTriangleWrapTexcoords(float texcoords[3][4], CKDWORD wrapMode,
                                                      CKDWORD componentCount)
{
    AdjustPrimitiveWrapTexcoords(texcoords, 3, wrapMode, componentCount);
}

int CKTransientGeometry::ConvertToTriangleList(VXPRIMITIVETYPE srcType, CKWORD *srcIndices, int srcCount,
                                               CKWORD *dst)
{
    return ConvertPrimitiveToTriangleList(srcType, srcIndices, srcCount, dst);
}

int CKTransientGeometry::ConvertPrimitiveToTriangleList(VXPRIMITIVETYPE srcType, CKWORD *srcIndices,
                                                        int srcCount, CKWORD *dst)
{
    if (srcCount < 3)
        return 0;

    int outCount = 0;

    if (srcType == VX_TRIANGLEFAN) {
        // Fan: vertex 0 is the hub
        for (int i = 1; i < srcCount - 1; i++) {
            dst[outCount++] = srcIndices[0];
            dst[outCount++] = srcIndices[i];
            dst[outCount++] = srcIndices[i + 1];
        }
    } else if (srcType == VX_TRIANGLESTRIP) {
        for (int i = 0; i < srcCount - 2; i++) {
            if (i & 1) {
                // Odd triangle: swap winding
                dst[outCount++] = srcIndices[i + 1];
                dst[outCount++] = srcIndices[i];
                dst[outCount++] = srcIndices[i + 2];
            } else {
                dst[outCount++] = srcIndices[i];
                dst[outCount++] = srcIndices[i + 1];
                dst[outCount++] = srcIndices[i + 2];
            }
        }
    }

    return outCount;
}
