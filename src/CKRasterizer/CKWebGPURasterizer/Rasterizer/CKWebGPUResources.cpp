#include "CKWebGPURasterizerContext.h"
#include "CKRenderDiagnosticsContext.h"

CKDWORD CKWebGPURasterizerContext::Allocate() { return nextHandle == UINT32_MAX ? 0 : ++nextHandle; }
CKERROR CKWebGPURasterizerContext::CreateBuffer(const CKBufferDesc *desc, CKDWORD *handle) {
    if (!desc->Size || !(*handle = Allocate()))
        return CKERR_INVALIDPARAMETER;
    Buffer b;
    b.bytes.resize((size_t(desc->Size) + 3) & ~size_t(3));
    b.gpu = NewBuffer(b.bytes.size(),
                      WGPUBufferUsage_CopyDst |
                          (desc->Kind == CKRST_BUFFER_VERTEX ? WGPUBufferUsage_Vertex : WGPUBufferUsage_Index));
    if (!b.gpu)
        return CKERR_OUTOFMEMORY;
    if (desc->InitialData) {
        memcpy(b.bytes.data(), desc->InitialData, desc->Size);
        wgpuQueueWriteBuffer(queue.get(), b.gpu.get(), 0, b.bytes.data(), b.bytes.size());
    }
    buffers.emplace(*handle, std::move(b));
    return CK_OK;
}
CKERROR CKWebGPURasterizerContext::UpdateBuffer(const CKBufferUpdateDesc *u) {
    auto &b = buffers.at(u->Buffer);
    if (size_t(u->Offset) + u->Size > b.bytes.size())
        return CKERR_INVALIDPARAMETER;
    Submit();
    memcpy(b.bytes.data() + u->Offset, u->Data, u->Size);
    auto first = u->Offset & ~3u;
    wgpuQueueWriteBuffer(queue.get(), b.gpu.get(), first, b.bytes.data() + first,
                         ((u->Offset + u->Size + 3) & ~3u) - first);
    return CK_OK;
}
CKERROR CKWebGPURasterizerContext::DestroyObject(CKDWORD handle, CKRST_OBJECTTYPE type) {
    if (type == CKRST_OBJ_TEXTURE) {
        EndPass();
        for (auto i = targets.lower_bound({handle, 0}); i != targets.end() && i->first.first == handle;)
            i = targets.erase(i);
        for (auto &[k, v] : programs)
            v.groups.clear();
        textures.erase(handle);
    } else
        buffers.erase(handle);
    return CK_OK;
}
CKBOOL CKWebGPURasterizerContext::SetResourceName(CKRST_HANDLE h, CKRST_OBJECTTYPE t, CKSTRING name) {
    if (!Ready() || !name || !m_PublicResources.IsAlive(h, t))
        return FALSE;
#ifndef CKWEBGPU_NATIVE
    if (t == CKRST_OBJ_TEXTURE)
        wgpuTextureSetLabel(textures.at(h).name.get(), StringView(name));
    else
        wgpuBufferSetLabel(buffers.at(h).gpu.get(), StringView(name));
#endif
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::GetVertexBufferDesc(CKDWORD VB, CKVertexBufferDesc *Desc) const {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetVertexBufferDesc(VB, Desc);
}

CKBOOL CKWebGPURasterizerContext::GetIndexBufferDesc(CKDWORD IB, CKIndexBufferDesc *Desc) const {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetIndexBufferDesc(IB, Desc);
}

CKBOOL CKWebGPURasterizerContext::GetTextureDesc(CKDWORD Texture, CKTextureDesc *Desc) const {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetTextureDesc(Texture, Desc);
}

CKBOOL CKWebGPURasterizerContext::CreateVertexBuffer(const CKVertexBufferDesc *Desc, const void *Data,
                                                     CKDWORD *OutHandle) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (OutHandle)
        *OutHandle = 0;
    if (!Ready() || !Desc || !OutHandle)
        return FALSE;
    VertexBufferData buffer;
    XArray<CKBYTE> converted;
    if (buffer.Initialize(*Desc, Data, converted) != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferDesc deviceDesc;
    deviceDesc.Kind = CKRST_BUFFER_VERTEX;
    deviceDesc.Size = Desc->m_MaxVertexCount * buffer.NativeStride;
    deviceDesc.Stride = buffer.NativeStride;
    deviceDesc.Dynamic = (Desc->m_Flags & CKRST_VB_DYNAMIC) != 0 ? TRUE : FALSE;

    CKDWORD handle = 0;
    deviceDesc.InitialData = converted.IsEmpty() ? NULL : converted.Begin();
    if (CreateBuffer(&deviceDesc, &handle) != CK_OK || handle == 0) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (!m_PublicResources.InsertVertexBuffer(handle, buffer)) {
        DestroyObject(handle, CKRST_OBJ_VERTEXBUFFER);
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (Data)
        ++m_FrameBufferUploads;
    *OutHandle = handle;
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::CreateIndexBuffer(const CKIndexBufferDesc *Desc, const void *Data,
                                                    CKDWORD *OutHandle) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (OutHandle)
        *OutHandle = 0;
    if (!Ready() || !Desc || !OutHandle)
        return FALSE;
    IndexBufferData buffer;
    if (buffer.Initialize(*Desc, Data) != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferDesc deviceDesc;
    deviceDesc.Kind = CKRST_BUFFER_INDEX;
    deviceDesc.Size = Desc->m_MaxIndexCount * 2;
    deviceDesc.Index32 = FALSE;
    deviceDesc.Dynamic = (Desc->m_Flags & CKRST_VB_DYNAMIC) != 0 ? TRUE : FALSE;
    deviceDesc.InitialData = Data;
    CKDWORD handle = 0;
    if (CreateBuffer(&deviceDesc, &handle) != CK_OK || handle == 0) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (Data) {
        ++m_FrameBufferUploads;
    }
    if (!m_PublicResources.InsertIndexBuffer(handle, buffer)) {
        DestroyObject(handle, CKRST_OBJ_INDEXBUFFER);
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    *OutHandle = handle;
    return TRUE;
}

void *CKWebGPURasterizerContext::LockVertexBuffer(CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount,
                                                  CKRST_LOCKFLAGS Flags) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return nullptr;
    VertexBufferData *buffer = m_PublicResources.FindVertexBuffer(VB);
    if (!buffer) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return NULL;
    }
    CKERROR error = CK_OK;
    void *data = buffer->Lock(StartVertex, VertexCount, Flags, error);
    if (error != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return NULL;
    }
    return data;
}

CKBOOL CKWebGPURasterizerContext::UnlockVertexBuffer(CKDWORD VB) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    VertexBufferData *buffer = m_PublicResources.FindVertexBuffer(VB);
    if (!buffer) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    CKFFBufferUpload source;
    if (buffer->PrepareUnlock(source) != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferUpdateDesc update;
    const auto retired = GetCompletedSubmitId();
    if (events->lost ||
        m_BufferUses.PrepareUpdate(retired, CKRST_BUFFER_VERTEX, VB,
                                   buffer->Desc.m_MaxVertexCount * buffer->NativeStride, source, update) != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (UpdateBuffer(&update) != CK_OK)
        return FALSE;
    m_BufferUses.CommitUpdate(update);
    ++m_FrameBufferUploads;
    return TRUE;
}

void *CKWebGPURasterizerContext::LockIndexBuffer(CKDWORD IB, CKDWORD StartIndex, CKDWORD IndexCount,
                                                 CKRST_LOCKFLAGS Flags) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return nullptr;
    IndexBufferData *buffer = m_PublicResources.FindIndexBuffer(IB);
    if (!buffer) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return NULL;
    }
    CKERROR error = CK_OK;
    void *data = buffer->Lock(StartIndex, IndexCount, Flags, error);
    if (error != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return NULL;
    }
    return data;
}

CKBOOL CKWebGPURasterizerContext::UnlockIndexBuffer(CKDWORD IB) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    IndexBufferData *buffer = m_PublicResources.FindIndexBuffer(IB);
    if (!buffer) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    CKFFBufferUpload source;
    if (buffer->PrepareUnlock(source) != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferUpdateDesc update;
    const auto retired = GetCompletedSubmitId();
    if (events->lost || m_BufferUses.PrepareUpdate(retired, CKRST_BUFFER_INDEX, IB, buffer->Desc.m_MaxIndexCount * 2,
                                                   source, update) != CK_OK) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (UpdateBuffer(&update) != CK_OK)
        return FALSE;
    m_BufferUses.CommitUpdate(update);
    ++m_FrameBufferUploads;
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::DeleteObject(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    if (!CKFFIsPublicResourceType(Type)) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (!m_PublicResources.IsAlive(Handle, Type)) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    if (Type == CKRST_OBJ_TEXTURE && Handle == m_BackBufferTexture) {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    const CKBOOL wasTarget = Type == CKRST_OBJ_TEXTURE && m_TargetState.Texture == Handle;
    if (wasTarget && !SetTargetTexture(0, 0, 0, CKRST_CUBEFACE_XPOS))
        return FALSE;
    if (DestroyObject(Handle, Type) != CK_OK)
        return FALSE;
    CKFFDetachDeletedResource(m_FFP, m_BufferUses, Handle, Type);
    m_PublicResources.Remove(Handle, Type);
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::FlushObjects(CKRST_OBJECTMASK TypeMask) {
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    if (!CKFFIsPublicResourceMask(TypeMask)) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    XClassArray<CKFFResourceHandle> handles;
    CKBOOL success = TRUE;
    m_PublicResources.CollectHandles(TypeMask, handles);
    for (int i = 0; i < handles.Size(); ++i)
        if (!DeleteObject(handles[i].Handle, handles[i].Type))
            success = FALSE;
    return success;
}
