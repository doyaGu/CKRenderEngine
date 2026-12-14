#include "CKWebGPURasterizerContext.h"
#include "CKRenderDiagnosticsContext.h"

CKDWORD CKWebGPURasterizerContext::AllocateHandle()
{
    return m_NextHandle == UINT32_MAX ? 0 : ++m_NextHandle;
}

CKERROR CKWebGPURasterizerContext::CreateBuffer(const CKBufferDesc *desc, CKDWORD *handle)
{
    if (!desc->Size || !(*handle = AllocateHandle()))
        return CKERR_INVALIDPARAMETER;
    CKWebGPUBuffer buffer;
    buffer.Bytes.resize((size_t(desc->Size) + 3) & ~size_t(3));
    buffer.Handle =
        CreateNativeBuffer(buffer.Bytes.size(), WGPUBufferUsage_CopyDst | (desc->Kind == CKRST_BUFFER_VERTEX
                                                                               ? WGPUBufferUsage_Vertex
                                                                               : WGPUBufferUsage_Index));
    if (!buffer.Handle)
        return CKERR_OUTOFMEMORY;
    if (desc->InitialData) {
        memcpy(buffer.Bytes.data(), desc->InitialData, desc->Size);
        wgpuQueueWriteBuffer(m_Queue.get(), buffer.Handle.get(), 0, buffer.Bytes.data(),
                             buffer.Bytes.size());
    }
    m_Buffers.emplace(*handle, std::move(buffer));
    return CK_OK;
}

CKERROR CKWebGPURasterizerContext::UpdateBuffer(const CKBufferUpdateDesc *update)
{
    auto &buffer = m_Buffers.at(update->Buffer);
    if (size_t(update->Offset) + update->Size > buffer.Bytes.size())
        return CKERR_INVALIDPARAMETER;
    Submit();
    memcpy(buffer.Bytes.data() + update->Offset, update->Data, update->Size);
    auto first = update->Offset & ~3u;
    wgpuQueueWriteBuffer(m_Queue.get(), buffer.Handle.get(), first, buffer.Bytes.data() + first,
                         ((update->Offset + update->Size + 3) & ~3u) - first);
    return CK_OK;
}

CKERROR CKWebGPURasterizerContext::DestroyObject(CKDWORD handle, CKRST_OBJECTTYPE type)
{
    if (type == CKRST_OBJ_TEXTURE) {
        EndPass();
        for (auto target = m_RenderTargets.lower_bound({handle, 0});
             target != m_RenderTargets.end() && target->first.first == handle;)
            target = m_RenderTargets.erase(target);
        for (auto &[key, program] : m_Programs)
            program.Groups.clear();
        m_Textures.erase(handle);
    } else
        m_Buffers.erase(handle);
    return CK_OK;
}

CKBOOL CKWebGPURasterizerContext::SetResourceName(CKRST_HANDLE handle, CKRST_OBJECTTYPE type, CKSTRING name)
{
    if (!Ready() || !name || !m_PublicResources.IsAlive(handle, type))
        return FALSE;
#ifndef CKWEBGPU_NATIVE
    if (type == CKRST_OBJ_TEXTURE)
        wgpuTextureSetLabel(m_Textures.at(handle).Name.get(), CKWebGPUStringView(name));
    else
        wgpuBufferSetLabel(m_Buffers.at(handle).Handle.get(), CKWebGPUStringView(name));
#endif
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::GetVertexBufferDesc(CKDWORD VB, CKVertexBufferDesc *Desc) const
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetVertexBufferDesc(VB, Desc);
}

CKBOOL CKWebGPURasterizerContext::GetIndexBufferDesc(CKDWORD IB, CKIndexBufferDesc *Desc) const
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetIndexBufferDesc(IB, Desc);
}

CKBOOL CKWebGPURasterizerContext::GetTextureDesc(CKDWORD Texture, CKTextureDesc *Desc) const
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetTextureDesc(Texture, Desc);
}

CKBOOL CKWebGPURasterizerContext::CreateVertexBuffer(const CKVertexBufferDesc *Desc,
                                                     const void *Data,
                                                     CKDWORD *OutHandle)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (OutHandle)
        *OutHandle = 0;
    if (!Ready() || !Desc || !OutHandle)
        return FALSE;
    VertexBufferData buffer;
    XArray<CKBYTE> converted;
    if (buffer.Initialize(*Desc, Data, converted) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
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
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (!m_PublicResources.InsertVertexBuffer(handle, buffer)) {
        DestroyObject(handle, CKRST_OBJ_VERTEXBUFFER);
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (Data)
        ++m_FrameBufferUploads;
    *OutHandle = handle;
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::CreateIndexBuffer(const CKIndexBufferDesc *Desc,
                                                    const void *Data,
                                                    CKDWORD *OutHandle)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (OutHandle)
        *OutHandle = 0;
    if (!Ready() || !Desc || !OutHandle)
        return FALSE;
    IndexBufferData buffer;
    if (buffer.Initialize(*Desc, Data) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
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
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (Data) {
        ++m_FrameBufferUploads;
    }
    if (!m_PublicResources.InsertIndexBuffer(handle, buffer)) {
        DestroyObject(handle, CKRST_OBJ_INDEXBUFFER);
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    *OutHandle = handle;
    return TRUE;
}

void *CKWebGPURasterizerContext::LockVertexBuffer(CKDWORD VB,
                                                  CKDWORD StartVertex,
                                                  CKDWORD VertexCount,
                                                  CKRST_LOCKFLAGS Flags)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return nullptr;
    VertexBufferData *buffer = m_PublicResources.FindVertexBuffer(VB);
    if (!buffer) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return NULL;
    }
    CKERROR error = CK_OK;
    void *data = buffer->Lock(StartVertex, VertexCount, Flags, error);
    if (error != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return NULL;
    }
    return data;
}

CKBOOL CKWebGPURasterizerContext::UnlockVertexBuffer(CKDWORD VB)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    VertexBufferData *buffer = m_PublicResources.FindVertexBuffer(VB);
    if (!buffer) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    CKFFBufferUpload source;
    if (buffer->PrepareUnlock(source) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferUpdateDesc update;
    const auto retired = GetCompletedSubmitId();
    if (m_DeviceEvents->Lost ||
        m_BufferUses.PrepareUpdate(retired, CKRST_BUFFER_VERTEX, VB,
                                   buffer->Desc.m_MaxVertexCount * buffer->NativeStride, source,
                                   update) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (UpdateBuffer(&update) != CK_OK)
        return FALSE;
    m_BufferUses.CommitUpdate(update);
    ++m_FrameBufferUploads;
    return TRUE;
}

void *CKWebGPURasterizerContext::LockIndexBuffer(CKDWORD IB,
                                                 CKDWORD StartIndex,
                                                 CKDWORD IndexCount,
                                                 CKRST_LOCKFLAGS Flags)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return nullptr;
    IndexBufferData *buffer = m_PublicResources.FindIndexBuffer(IB);
    if (!buffer) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return NULL;
    }
    CKERROR error = CK_OK;
    void *data = buffer->Lock(StartIndex, IndexCount, Flags, error);
    if (error != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return NULL;
    }
    return data;
}

CKBOOL CKWebGPURasterizerContext::UnlockIndexBuffer(CKDWORD IB)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    IndexBufferData *buffer = m_PublicResources.FindIndexBuffer(IB);
    if (!buffer) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    CKFFBufferUpload source;
    if (buffer->PrepareUnlock(source) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferUpdateDesc update;
    const auto retired = GetCompletedSubmitId();
    if (m_DeviceEvents->Lost ||
        m_BufferUses.PrepareUpdate(retired, CKRST_BUFFER_INDEX, IB, buffer->Desc.m_MaxIndexCount * 2,
                                   source, update) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (UpdateBuffer(&update) != CK_OK)
        return FALSE;
    m_BufferUses.CommitUpdate(update);
    ++m_FrameBufferUploads;
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::DeleteObject(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    if (!CKFFIsPublicResourceType(Type)) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (!m_PublicResources.IsAlive(Handle, Type)) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    if (Type == CKRST_OBJ_TEXTURE && Handle == m_BackBufferTexture) {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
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

CKBOOL CKWebGPURasterizerContext::FlushObjects(CKRST_OBJECTMASK TypeMask)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    if (!CKFFIsPublicResourceMask(TypeMask)) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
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
