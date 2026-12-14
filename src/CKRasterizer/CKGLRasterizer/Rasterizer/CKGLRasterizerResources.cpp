#include "CKGLRasterizerContext.h"
#include "CKRenderDiagnosticsContext.h"

// Monotonic generations survive device recreation. A recycled GL name never
// becomes a valid public handle for a different object.
CKDWORD CKGLRasterizerContext::AllocateHandle()
{
    if (m_NextHandle == UINT32_MAX)
        return 0;
    return ++m_NextHandle;
}

CKERROR CKGLRasterizerContext::CreateBuffer(const CKBufferDesc *desc, CKDWORD *handle)
{
    Access access(*this);
    if (!access || !desc->Size)
        return CKERR_INVALIDPARAMETER;
    GLuint name;
    m_GL.GenBuffers(1, &name);
    m_GL.BindBuffer(GL_ARRAY_BUFFER, name);
    m_GL.BufferData(GL_ARRAY_BUFFER, desc->Size, desc->InitialData,
                    desc->Dynamic ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
    if (!Check("allocate buffer") || !(*handle = AllocateHandle())) {
        m_GL.DeleteBuffers(1, &name);
        return CKERR_OUTOFMEMORY;
    }
    m_Buffers.Insert(*handle, name);
    return CK_OK;
}

CKERROR CKGLRasterizerContext::UpdateBuffer(const CKBufferUpdateDesc *update)
{
    auto found = m_Buffers.Find(update->Buffer);
    if (found == m_Buffers.End())
        return CKERR_INVALIDPARAMETER;
    m_GL.BindBuffer(GL_ARRAY_BUFFER, *found);
    // GL orders the update with prior uses and preserves untouched ranges.
    m_GL.BufferSubData(GL_ARRAY_BUFFER, update->Offset, update->Size, update->Data);
    return Check("update buffer") ? CK_OK : CKERR_INVALIDOPERATION;
}

CKERROR CKGLRasterizerContext::DestroyObject(CKDWORD handle, CKRST_OBJECTTYPE type)
{
    Access access(*this);
    if (!access)
        return CKERR_INVALIDOPERATION;
    if (type == CKRST_OBJ_TEXTURE) {
        const auto *texture = m_Textures.FindPtr(handle);
        if (!texture)
            return CKERR_INVALIDPARAMETER;
        if (auto *layers = m_RenderTargets.FindPtr(handle)) {
            for (auto it = layers->Begin(); it != layers->End(); ++it)
                DeleteSurface(*it);
            m_RenderTargets.Remove(handle);
        }
        if (!texture->Borrowed)
            m_GL.DeleteTextures(1, &texture->Name);
        m_Textures.Remove(handle);
    } else {
        const auto *buffer = m_Buffers.FindPtr(handle);
        if (!buffer)
            return CKERR_INVALIDPARAMETER;
        // Unbound VAOs retain deleted buffers. Drop their pointers before a
        // driver can reuse the same numeric name for unrelated storage.
        for (auto vao = m_VertexArrays.Begin(); vao != m_VertexArrays.End();) {
            const auto &state = *vao;
            if (state.VertexBuffer == *buffer || state.IndexBuffer == *buffer) {
                m_GL.DeleteVertexArrays(1, &state.Name);
                vao = m_VertexArrays.Remove(vao);
            } else {
                ++vao;
            }
        }
        m_GL.DeleteBuffers(1, buffer);
        m_Buffers.Remove(handle);
    }
    m_Bound = {};
    return CK_OK;
}

CKBOOL CKGLRasterizerContext::SetResourceName(CKRST_HANDLE handle, CKRST_OBJECTTYPE type, CKSTRING name)
{
    if (!Ready() || !name || !m_PublicResources.IsAlive(handle, type))
        return FALSE;
    if (!m_SupportsLabels)
        return TRUE;
    Access access(*this);
    if (!access)
        return FALSE;
    if (type == CKRST_OBJ_TEXTURE) {
        const auto *texture = m_Textures.FindPtr(handle);
        if (!texture)
            return FALSE;
        if (!texture->Borrowed)
            m_GL.ObjectLabel(GL_TEXTURE, texture->Name, -1, name);
    } else {
        const auto *buffer = m_Buffers.FindPtr(handle);
        if (!buffer)
            return FALSE;
        m_GL.ObjectLabel(GL_BUFFER, *buffer, -1, name);
    }
    return Check("label resource");
}

CKBOOL CKGLRasterizerContext::GetVertexBufferDesc(CKDWORD VB, CKVertexBufferDesc *Desc) const
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetVertexBufferDesc(VB, Desc);
}

CKBOOL CKGLRasterizerContext::GetIndexBufferDesc(CKDWORD IB, CKIndexBufferDesc *Desc) const
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetIndexBufferDesc(IB, Desc);
}

CKBOOL CKGLRasterizerContext::GetTextureDesc(CKDWORD Texture, CKTextureDesc *Desc) const
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    return m_PublicResources.GetTextureDesc(Texture, Desc);
}

CKBOOL CKGLRasterizerContext::CreateVertexBuffer(const CKVertexBufferDesc *Desc, const void *Data,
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

CKBOOL CKGLRasterizerContext::CreateIndexBuffer(const CKIndexBufferDesc *Desc, const void *Data,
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

void *CKGLRasterizerContext::LockVertexBuffer(CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount,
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

CKBOOL CKGLRasterizerContext::UnlockVertexBuffer(CKDWORD VB)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    VertexBufferData *buffer = m_PublicResources.FindVertexBuffer(VB);
    if (!buffer) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    Access access(*this);
    if (!access)
        return FALSE;
    CKFFBufferUpload source;
    if (buffer->PrepareUnlock(source) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferUpdateDesc update;
    const auto retired = GetCompletedSubmitId();
    if (m_DeviceLost || m_BufferUses.PrepareUpdate(retired, CKRST_BUFFER_VERTEX, VB,
                                                   buffer->Desc.m_MaxVertexCount * buffer->NativeStride,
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

void *CKGLRasterizerContext::LockIndexBuffer(CKDWORD IB, CKDWORD StartIndex, CKDWORD IndexCount,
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

CKBOOL CKGLRasterizerContext::UnlockIndexBuffer(CKDWORD IB)
{
    CK_DIAGNOSTIC_SCOPE(GetDiagnosticContext());
    if (!Ready())
        return FALSE;
    IndexBufferData *buffer = m_PublicResources.FindIndexBuffer(IB);
    if (!buffer) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    Access access(*this);
    if (!access)
        return FALSE;
    CKFFBufferUpload source;
    if (buffer->PrepareUnlock(source) != CK_OK) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    CKBufferUpdateDesc update;
    const auto retired = GetCompletedSubmitId();
    if (m_DeviceLost ||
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

CKBOOL CKGLRasterizerContext::DeleteObject(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type)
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

CKBOOL CKGLRasterizerContext::FlushObjects(CKRST_OBJECTMASK TypeMask)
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
