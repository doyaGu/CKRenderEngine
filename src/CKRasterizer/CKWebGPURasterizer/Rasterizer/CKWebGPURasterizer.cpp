#include "CKWebGPURasterizerContext.h"
#include "CKRasterizerDriverCaps.h"

#include <new>

CKWebGPURasterizerDriver::CKWebGPURasterizerDriver(CKRasterizer *owner)
    : CKRasterizerDriver(owner, 0, "WebGPU Driver", TRUE, CKRasterizerBackend::WebGPU)
{
    CKRSTInitializeDriverCaps(m_DisplayModes, m_TextureFormats, m_NativeCaps);
    m_NativeCaps.MaxTextureSize = 1024;
    m_NativeCaps.MaxMSAASamples = 1;
    m_NativeCaps.MaxAnisotropy = 1;
}

CKRasterizerContext *CKWebGPURasterizerDriver::CreateContext()
{
    auto *context = new (std::nothrow) CKWebGPURasterizerContext(this);
    if (context)
        AddContext(context);
    return context;
}

void CKWebGPURasterizerDriver::Publish(const CKRasterizerDeviceCaps &caps, unsigned anisotropy)
{
    CKFFUpdateDriverCaps(caps, m_NativeCaps);
    m_NativeCaps.MaxAnisotropy = anisotropy;
    m_NativeCaps.Features |= CKRST_CAPS_TEXTURE_DXT | CKRST_CAPS_BORDER_COLOR | CKRST_CAPS_POINT_SIZE;
    m_NativeCaps.MaxPointSize = 8192.0f;
    if (caps.MaxMSAASamples > 1)
        m_NativeCaps.Features |= CKRST_CAPS_MSAA;
    m_CapsFinal = TRUE;
}

namespace {

class CKWebGPURasterizer final : public CKRasterizer {
public:
    CKBOOL Start(WIN_HANDLE window) override
    {
        if (GetDriverCount() != 0)
            return TRUE;

        CKRasterizer::Start(window);
        CKWebGPURasterizerDriver *driver = new (std::nothrow) CKWebGPURasterizerDriver(this);
        if (!driver)
            return FALSE;
        AddDriver(driver);
        return TRUE;
    }
};

CKRasterizer *StartRasterizer(WIN_HANDLE window)
{
    CKWebGPURasterizer *rasterizer = new (std::nothrow) CKWebGPURasterizer();
    if (!rasterizer)
        return NULL;
    if (!rasterizer->Start(window)) {
        delete rasterizer;
        return NULL;
    }
    return rasterizer;
}

void CloseRasterizer(CKRasterizer *rasterizer)
{
    delete rasterizer;
}

} // namespace

#ifdef CKWEBGPU_RASTERIZER_STATIC
void CKWebGPURasterizerGetInfo(CKRasterizerInfo *info)
#else
#ifdef _WIN32
extern "C" __declspec(dllexport) void CKRasterizerGetInfo(CKRasterizerInfo *info)
#else
extern "C" __attribute__((visibility("default"))) void CKRasterizerGetInfo(CKRasterizerInfo *info)
#endif
#endif
{
    if (!info)
        return;

    info->Desc = "WebGPU Rasterizer";
    info->StartFct = StartRasterizer;
    info->CloseFct = CloseRasterizer;
    info->InterfaceRevision = CKRST_INTERFACE_REVISION;
}
