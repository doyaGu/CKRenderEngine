#include "MaterialRenderObserver.h"
#include "CKAll.h"
#include "RCKRenderObject.h"
#include "RCK3dEntity.h"
#include "RCK2dEntity.h"
#include "RCKMaterial.h"
#include "RCKRenderContext.h"
#include "RCKRenderManager.h"
#include <SDL3/SDL.h>

extern void SetProcessorSpecific_FunctionsPtr();
extern XClassArray<CKRasterizerInfo> g_RasterizersInfo;

namespace {
struct ManagerContextCalls {
    int Creates = 0, Destroys = 0, OptionWrites = 0;
    int Begins = 0, Overlays = 0, Ends = 0;
    CKBOOL CreateResult = TRUE;
    CKBOOL ShutdownResult = TRUE;
    CKBOOL RefuseDelete = FALSE;
};

// Observes only the engine/driver interface. No GPU implementation runs.
class ManagerContextObserver : public MaterialRenderObserver {
public:
    ManagerContextCalls *Calls;
    ManagerContextObserver(CKRasterizerDriver *driver, ManagerContextCalls *calls) : Calls(calls) {
        m_Driver = driver;
    }
    ~ManagerContextObserver() override { ++Calls->Destroys; }
    CKBOOL BeginScene() override { ++Calls->Begins; return TRUE; }
    CKBOOL BeginOverlayPhase() override { ++Calls->Overlays; return TRUE; }
    CKBOOL EndScene() override { ++Calls->Ends; return TRUE; }
    CKBOOL BeginShutdown() override { return Calls->ShutdownResult; }
    CKBOOL Create(WIN_HANDLE window, int x, int y, int width, int height, int bpp,
                  CKBOOL fullscreen, int refresh, int zbpp, int stencil) override {
        ++Calls->Creates;
        SetContextDesc(window, x, y, width, height, bpp, fullscreen, refresh, zbpp, stencil);
        return Calls->CreateResult;
    }
    CKBOOL SetOptions(const CKRasterizerOptions *options) override {
        ++Calls->OptionWrites;
        SetContextOptions(*options);
        return TRUE;
    }
    void Fullscreen(CKBOOL value) {
        CKRasterizerContextDesc desc = {};
        GetDesc(&desc);
        SetContextDesc(desc.Window, desc.PosX, desc.PosY, desc.Width, desc.Height,
                       desc.Bpp, value, desc.RefreshRate, desc.ZBpp, desc.StencilBpp);
    }
};

class ManagerContextDriver : public CKRasterizerDriver {
public:
    ManagerContextCalls Calls;
    CKBOOL HasNativeLimits = FALSE;
    CKRasterizerNativeCapsDesc Limits = {};
    ManagerContextDriver(CKRasterizer *owner, CKDWORD index, CKSTRING name, CKBOOL hardware)
        : CKRasterizerDriver(owner, index, name, hardware) {
        m_CapsFinal = TRUE;
        VxDisplayMode mode = {800, 600, 32, 75};
        m_DisplayModes.PushBack(mode);
        const VX_PIXELFORMAT formats[] = {_24_RGB888, _16_ARGB1555, _32_ARGB8888};
        for (int i = 0; i < 3; ++i) {
            CKTextureDesc desc;
            VxPixelFormat2ImageDesc(formats[i], desc.Format);
            m_TextureFormats.PushBack(desc);
        }
    }
    ~ManagerContextDriver() override { DestroyContexts(); }
    CKBOOL DestroyContext(CKRasterizerContext *context) override {
        return Calls.RefuseDelete ? FALSE : CKRasterizerDriver::DestroyContext(context);
    }
    CKBOOL GetNativeCaps(CKRasterizerNativeCapsDesc *caps) const override {
        if (!HasNativeLimits) return FALSE;
        *caps = Limits;
        return TRUE;
    }
    CKRasterizerContext *CreateContext() override {
        ManagerContextObserver *context = new ManagerContextObserver(this, &Calls);
        AddContext(context);
        return context;
    }
    void Description(const char *value) { m_Description = value; }
    void Backend(CKRasterizerBackend value) { m_Backend = value; }
    void PublishCaps(CKBOOL final, int width) { m_CapsFinal = final; m_DisplayModes[0].Width = width; }
    void PublishFirstFormat(VX_PIXELFORMAT format) {
        VxPixelFormat2ImageDesc(format, m_TextureFormats[0].Format);
    }
};

class ManagerContextRasterizer : public CKRasterizer {
public:
    ManagerContextRasterizer() {
        AddDriver(new ManagerContextDriver(this, 0, "Hardware observer", TRUE));
        AddDriver(new ManagerContextDriver(this, 1, "Software observer", FALSE));
        AddDriver(new ManagerContextDriver(this, 2, "Second software observer", FALSE));
    }
};

static CKRasterizer *StartManagerContextRasterizer(WIN_HANDLE) { return new ManagerContextRasterizer; }
static void CloseManagerContextRasterizer(CKRasterizer *rasterizer) { delete rasterizer; }

class RenderManagerContextTest : public ::testing::Test {
protected:
    CKContext *Context = nullptr, *OtherContext = nullptr;
    RCKRenderManager *Manager = nullptr;
    SDL_Window *Window = nullptr;
    XClassArray<CKRasterizerInfo> SavedRasterizers;
    void SetUp() override {
        SetProcessorSpecific_FunctionsPtr();
        ASSERT_EQ(CK_OK, CKStartUp());
        CKCLASSREGISTERCID(RCKRenderObject, CKCID_BEOBJECT);
        CKCLASSREGISTERCID(RCK3dEntity, CKCID_RENDEROBJECT);
        CKCLASSREGISTERCID(RCK2dEntity, CKCID_RENDEROBJECT);
        CKCLASSREGISTERCID(RCKMaterial, CKCID_BEOBJECT);
        CKCLASSREGISTERCID(RCKRenderContext, CKCID_OBJECT);
        CKBuildClassHierarchyTable();
        SavedRasterizers = g_RasterizersInfo;
        g_RasterizersInfo.Clear();
        CKRasterizerInfo info;
        info.StartFct = StartManagerContextRasterizer;
        info.CloseFct = CloseManagerContextRasterizer;
        info.InterfaceRevision = CKRST_INTERFACE_REVISION;
        g_RasterizersInfo.PushBack(info);
        ASSERT_EQ(CK_OK, CKCreateContext(&Context, nullptr, 0, 0));
        Manager = new RCKRenderManager(Context);
        ASSERT_EQ(3, Manager->GetRenderDriverCount());
    }
    void TearDown() override {
        if (OtherContext) CKCloseContext(OtherContext);
        if (Context) CKCloseContext(Context);
        if (Window) {
            SDL_DestroyWindow(Window);
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        }
        g_RasterizersInfo = SavedRasterizers;
        CKShutdown();
    }
    ManagerContextDriver *Driver(int index = 0) {
        return static_cast<ManagerContextDriver *>(Manager->GetDriver(index));
    }
    CKRenderContext *Create(int driver = 0) {
        CKRECT rect = {3, 5, 323, 245};
        return Manager->CreateRenderContext(nullptr, driver, &rect, FALSE, 32, 24, 8, 75);
    }
    void CreateHiddenWindow(int width, int height) {
        ASSERT_TRUE(SDL_InitSubSystem(SDL_INIT_VIDEO)) << SDL_GetError();
        Window = SDL_CreateWindow("Render manager", width, height, SDL_WINDOW_HIDDEN | SDL_WINDOW_BORDERLESS);
        if (!Window) SDL_QuitSubSystem(SDL_INIT_VIDEO);
        ASSERT_NE(nullptr, Window) << SDL_GetError();
    }
};

TEST_F(RenderManagerContextTest, FailedCreationDoesNotPublishContextAndRestoresItsMask) {
    const CKDWORD freeMask = Manager->m_RenderContextMaskFree;
    Driver()->Calls.CreateResult = FALSE;
    EXPECT_EQ(nullptr, Create());
    EXPECT_EQ(1, Driver()->Calls.Creates);
    EXPECT_EQ(1, Driver()->Calls.Destroys);
    EXPECT_EQ(0, Manager->GetRenderContextCount());
    EXPECT_EQ(0, Context->GetObjectsCountByClassID(CKCID_RENDERCONTEXT));
    EXPECT_EQ(freeMask, Manager->m_RenderContextMaskFree);
    EXPECT_EQ(nullptr, Manager->GetFullscreenContext());
}

TEST_F(RenderManagerContextTest, ContextListOwnsPublishedEntriesAndRemoveDoesNotDestroyObjects) {
    CKRenderContext *first = Create(), *second = Create(1);
    ASSERT_NE(nullptr, first);
    ASSERT_NE(nullptr, second);
    ASSERT_EQ(0, static_cast<RCKRenderContext *>(first)->m_ObjectExtents.Size());
    ASSERT_EQ(0, static_cast<RCKRenderContext *>(second)->m_ObjectExtents.Size());
    EXPECT_GE(static_cast<RCKRenderContext *>(first)->m_ObjectExtents.Allocated(), 500);
    EXPECT_GE(static_cast<RCKRenderContext *>(second)->m_ObjectExtents.Allocated(), 500);
    const CK_ID firstId = first->GetID(), secondId = second->GetID();
    EXPECT_EQ(2, Manager->GetRenderContextCount());
    EXPECT_EQ(first, Manager->GetRenderContext(0));
    EXPECT_EQ(second, Manager->GetRenderContext(1));
    EXPECT_EQ(nullptr, Manager->GetRenderContext(-1));
    EXPECT_EQ(nullptr, Manager->GetRenderContext(2));
    CKPOINT point = {11, 13};
    EXPECT_EQ(nullptr, Manager->GetRenderContextFromPoint(point));

    Manager->RemoveRenderContext(first);
    EXPECT_EQ(1, Manager->GetRenderContextCount());
    EXPECT_EQ(first, Context->GetObject(firstId));
    EXPECT_EQ(second, Manager->GetRenderContext(0));
    EXPECT_EQ(CKERR_INVALIDPARAMETER, Manager->DestroyRenderContext(first));
    EXPECT_EQ(first, Context->GetObject(firstId));
    EXPECT_EQ(CK_OK, Manager->DestroyRenderContext(second));
    EXPECT_EQ(nullptr, Context->GetObject(secondId));
    EXPECT_EQ(0, Manager->GetRenderContextCount());
    EXPECT_EQ(CKERR_INVALIDPARAMETER, Manager->DestroyRenderContext(nullptr));
    Context->DestroyObject(first);
    EXPECT_EQ(1, Driver()->Calls.Destroys);
    EXPECT_EQ(1, Driver(1)->Calls.Destroys);
}

#ifdef CK_RENDER_MANAGER_WINDOW_VERSION
void DetachDuringDraw(CKRenderContext *view, void *argument) {
    CKRenderManager *manager = view->GetCKContext()->GetRenderManager();
    *static_cast<CKERROR *>(argument) = manager->SetRenderContextWindow(view, nullptr);
}

TEST_F(RenderManagerContextTest, DrawingRejectsWindowDetachment) {
    CKRenderContext *view = Create();
    ASSERT_NE(nullptr, view);
    CKERROR result = CK_OK;
    view->AddPreRenderCallBack(DetachDuringDraw, &result);
    ASSERT_EQ(CK_OK, view->DrawScene(CK_RENDER_DONOTUPDATEEXTENTS));
    view->RemovePreRenderCallBack(DetachDuringDraw, &result);
    EXPECT_EQ(CKERR_INVALIDOPERATION, result);
    EXPECT_EQ(1, Driver()->Calls.Begins);
    EXPECT_EQ(1, Driver()->Calls.Overlays);
    EXPECT_EQ(1, Driver()->Calls.Ends);
    EXPECT_EQ(0, Driver()->Calls.Destroys);
    EXPECT_EQ(CK_OK, Manager->SetRenderContextWindow(view, nullptr));
    EXPECT_EQ(1, Driver()->Calls.Destroys);
}

TEST_F(RenderManagerContextTest, RebindingPreservesSceneObjectsAndRestoresProjection) {
    ASSERT_NO_FATAL_FAILURE(CreateHiddenWindow(320, 240));
    CKRenderManager *manager = Manager;
    CKRenderContext *view = Create(1);
    ASSERT_NE(nullptr, view);
    CKRenderContext *second = Create();
    ASSERT_NE(nullptr, second);
    CKRasterizerContext *otherDevice = second->GetRasterizerContext();
    CK3dEntity *root = view->GetViewpoint();
    CKMaterial *background = view->GetBackgroundMaterial();
    ASSERT_NE(nullptr, root);
    ASSERT_NE(nullptr, background);
    const CK_ID id = view->GetID(), rootId = root->GetID(), materialId = background->GetID();
    const int count = Context->GetObjectCount();
    view->SetStereoParameters(0.125f, 15.0f);
    view->Activate(FALSE);
    CKRECT rect = {7, 11, 327, 251};
    EXPECT_EQ(CKERR_INVALIDOPERATION, manager->SetRenderContextWindow(view, Window, &rect));
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ(CK_OK, manager->SetRenderContextWindow(view, nullptr));
        EXPECT_EQ(CK_OK, manager->SetRenderContextWindow(view, nullptr));
        EXPECT_EQ(nullptr, view->GetWindowHandle());
        EXPECT_EQ(nullptr, view->GetRasterizerContext());
        EXPECT_EQ(CKERR_INVALIDRENDERCONTEXT, view->Resize(0, 0, 320, 240));
        EXPECT_EQ(CKERR_INVALIDRENDERCONTEXT, view->Render());
        CKRECT empty = {0, 0, 0, 240};
        EXPECT_EQ(CKERR_INVALIDPARAMETER, manager->SetRenderContextWindow(view, Window, &empty));
        EXPECT_EQ(i + 1, Driver(1)->Calls.Creates);
        ASSERT_EQ(CK_OK, manager->SetRenderContextWindow(view, Window, &rect));
        EXPECT_EQ(Window, view->GetWindowHandle());
        EXPECT_EQ(1, view->GetDriverIndex());
        EXPECT_EQ(320, view->GetWidth());
        EXPECT_EQ(240, view->GetHeight());
        EXPECT_TRUE(static_cast<RCKRenderContext *>(view)->m_ProjectionUpdated);
        EXPECT_EQ(CKERR_RENDERCONTEXTINACTIVE, view->Render());
        float separation, focal;
        view->GetStereoParameters(separation, focal);
        EXPECT_EQ(0.125f, separation);
        EXPECT_EQ(15.0f, focal);
        EXPECT_EQ(count, Context->GetObjectCount());
        EXPECT_EQ(view, Context->GetObject(id));
        EXPECT_EQ(root, Context->GetObject(rootId));
        EXPECT_EQ(background, Context->GetObject(materialId));
        EXPECT_EQ(root, view->GetViewpoint());
        EXPECT_EQ(background, view->GetBackgroundMaterial());
        EXPECT_EQ(view, manager->GetRenderContext(0));
        EXPECT_EQ(second, manager->GetRenderContext(1));
        EXPECT_EQ(otherDevice, second->GetRasterizerContext());
    }
}

static void CheckDetachedDevice(CKRenderContext *view) {
    EXPECT_EQ(nullptr, view->GetRasterizerContext());
    EXPECT_EQ(CKERR_INVALIDRENDERCONTEXT, view->Render());
    EXPECT_FALSE(view->SetTextureStageState(CKRST_TSS_OP, CKRST_TOP_SELECTARG1));
    EXPECT_FALSE(view->SetRenderTarget(nullptr));
    VxDrawPrimitiveData data = {};
    data.VertexCount = 3;
    EXPECT_FALSE(view->DrawPrimitive(VX_TRIANGLELIST, nullptr, 0, &data));
    VxImageDescEx image = {};
    EXPECT_FALSE(view->CopyToVideo(nullptr, VXBUFFER_BACKBUFFER, image));
    EXPECT_FALSE(view->DumpToMemory(nullptr, VXBUFFER_BACKBUFFER, image));
}

TEST_F(RenderManagerContextTest, RebindingRequiresAcknowledgedDeviceDestruction) {
    ASSERT_NO_FATAL_FAILURE(CreateHiddenWindow(320, 240));
    CKRenderContext *view = Manager->CreateRenderContext(Window);
    ASSERT_NE(nullptr, view);
    CKRECT bounds;
    ASSERT_TRUE(VxGetWindowRect(Window, &bounds));
    CKPOINT point = {bounds.left + 1, bounds.top + 1};
    ASSERT_EQ(view, Manager->GetRenderContextFromPoint(point));
    ASSERT_NE(nullptr, view->GetRasterizerContext());
    ManagerContextCalls &calls = Driver()->Calls;
    calls.ShutdownResult = FALSE;
    EXPECT_EQ(CKERR_INVALIDOPERATION, Manager->SetRenderContextWindow(view, nullptr));
    EXPECT_EQ(Window, view->GetWindowHandle());
    EXPECT_EQ(nullptr, Manager->GetRenderContextFromPoint(point));
    CheckDetachedDevice(view);
    EXPECT_EQ(0, calls.Destroys);
    EXPECT_EQ(CKERR_INVALIDRENDERCONTEXT, view->Clear());
    EXPECT_EQ(CKERR_INVALIDRENDERCONTEXT, view->DrawScene());
    EXPECT_EQ(CKERR_INVALIDRENDERCONTEXT, view->BackToFront());
    EXPECT_EQ(0, calls.Begins);
    EXPECT_EQ(CKERR_INVALIDOPERATION, Manager->SetRenderContextWindow(view, Window));
    calls.ShutdownResult = TRUE;
    ASSERT_EQ(CK_OK, Manager->SetRenderContextWindow(view, nullptr));
    EXPECT_EQ(1, calls.Destroys);

    calls.CreateResult = FALSE;
    calls.RefuseDelete = TRUE;
    EXPECT_EQ(CKERR_CANCREATERENDERCONTEXT, Manager->SetRenderContextWindow(view, Window));
    EXPECT_EQ(Window, view->GetWindowHandle());
    EXPECT_EQ(nullptr, Manager->GetRenderContextFromPoint(point));
    CheckDetachedDevice(view);
    EXPECT_EQ(CKERR_INVALIDOPERATION, Manager->SetRenderContextWindow(view, Window));
    EXPECT_EQ(CKERR_INVALIDOPERATION, Manager->SetRenderContextWindow(view, nullptr));
    calls.RefuseDelete = FALSE;
    ASSERT_EQ(CK_OK, Manager->SetRenderContextWindow(view, nullptr));
    EXPECT_EQ(2, calls.Destroys);
    EXPECT_EQ(CKERR_CANCREATERENDERCONTEXT, Manager->SetRenderContextWindow(view, Window));
    EXPECT_EQ(nullptr, view->GetWindowHandle());
    calls.CreateResult = TRUE;
    ASSERT_EQ(CK_OK, Manager->SetRenderContextWindow(view, Window));
    EXPECT_EQ(view, Manager->GetRenderContextFromPoint(point));
    EXPECT_NE(nullptr, view->GetRasterizerContext());
    EXPECT_EQ(4, calls.Creates);
    EXPECT_EQ(3, calls.Destroys);
}

TEST_F(RenderManagerContextTest, WindowBindingRejectsSameIdFromAnotherContext) {
    CKRenderContext *view = Create();
    ASSERT_NE(nullptr, view);
    ASSERT_EQ(CK_OK, CKCreateContext(&OtherContext, nullptr, 0, 0));
    RCKRenderManager *other = new RCKRenderManager(OtherContext);
    CKRECT rect = {0, 0, 320, 240};
    CKRenderContext *foreign = other->CreateRenderContext(nullptr, 0, &rect);
    ASSERT_NE(nullptr, foreign);
    ASSERT_EQ(view->GetID(), foreign->GetID());
    EXPECT_EQ(CKERR_INVALIDPARAMETER, Manager->SetRenderContextWindow(foreign, nullptr));
    EXPECT_NE(nullptr, view->GetRasterizerContext());
    EXPECT_NE(nullptr, foreign->GetRasterizerContext());
}
#endif

TEST_F(RenderManagerContextTest, ContextDriverRegistrationRetainsIdentityAndForgetRemovesFullscreenLookup) {
    CKRenderContext *created = Create();
    ASSERT_NE(nullptr, created);
    RCKRenderContext *view = static_cast<RCKRenderContext *>(created);
    ManagerContextObserver *boundary = static_cast<ManagerContextObserver *>(view->m_RasterizerContext);
    VxDriverDescEx *driver = Manager->GetDriverDescription(0);
    EXPECT_EQ(driver, Manager->GetDriverDescription(boundary));
    EXPECT_TRUE(Manager->RegisterRasterizerContext(boundary, 0));
    EXPECT_FALSE(Manager->RegisterRasterizerContext(boundary, 1));
    EXPECT_FALSE(Manager->RegisterRasterizerContext(nullptr, 0));
    EXPECT_FALSE(Manager->RegisterRasterizerContext(boundary, 3));
    EXPECT_EQ(nullptr, Manager->GetFullscreenContext());
    boundary->Fullscreen(TRUE);
    EXPECT_EQ(boundary, Manager->GetFullscreenContext());
    Manager->ForgetRasterizerContext(boundary);
    EXPECT_EQ(nullptr, Manager->GetDriverDescription(boundary));
    EXPECT_EQ(nullptr, Manager->GetFullscreenContext());
    EXPECT_TRUE(Manager->RegisterRasterizerContext(boundary, 1));
    EXPECT_EQ(Manager->GetDriverDescription(1), Manager->GetDriverDescription(boundary));
    Manager->ForgetRasterizerContext(boundary);
    EXPECT_EQ(CK_OK, Manager->DestroyRenderContext(created));
}

TEST_F(RenderManagerContextTest, PublicDriverDescriptorsBelongToTheirManagerAndRefreshInPlace) {
    VxDriverDesc *first = Manager->GetRenderDriverDescription(0);
    ASSERT_NE(nullptr, first);
    EXPECT_STREQ("Hardware observer", first->DriverDesc);
    EXPECT_TRUE(first->IsHardware);
    ASSERT_EQ(1, first->DisplayModeCount);
    EXPECT_EQ(800, first->DisplayModes[0].Width);
    EXPECT_EQ(3, first->TextureFormats.Size());
    Driver()->Description("Unpublished capability update");
    Driver()->PublishCaps(FALSE, 1024);
    Manager->m_Drivers[0].CapsUpToDate = FALSE;
    const VxDisplayMode *initialModes = first->DisplayModes;
    EXPECT_EQ(&Manager->m_Drivers[0], Manager->GetDriverDescription(0));
    EXPECT_EQ(first, Manager->GetRenderDriverDescription(0));
    EXPECT_STREQ("Hardware observer", first->DriverDesc);
    EXPECT_EQ(initialModes, first->DisplayModes);
    EXPECT_EQ(800, first->DisplayModes[0].Width);
    ASSERT_EQ(CK_OK, CKCreateContext(&OtherContext, nullptr, 0, 0));
    RCKRenderManager *other = new RCKRenderManager(OtherContext);
    static_cast<ManagerContextDriver *>(other->GetDriver(0))->Description("Other context driver");
    other->RefreshDriverCaps(0);
    VxDriverDesc *second = other->GetRenderDriverDescription(0);
    ASSERT_NE(nullptr, second);
    EXPECT_NE(first, second);
    EXPECT_STREQ("Other context driver", second->DriverDesc);
    EXPECT_STREQ("Hardware observer", first->DriverDesc);

    Driver()->Description("Updated first context");
    Driver()->PublishCaps(TRUE, 1024);
    Manager->RefreshDriverCaps(0);
    EXPECT_STREQ("Updated first context", first->DriverDesc);
    EXPECT_EQ(1024, first->DisplayModes[0].Width);
    EXPECT_STREQ("Other context driver", second->DriverDesc);
    EXPECT_EQ(first, Manager->GetRenderDriverDescription(0));
    EXPECT_EQ(nullptr, Manager->GetRenderDriverDescription(-1));
    EXPECT_EQ(nullptr, Manager->GetRenderDriverDescription(3));
    EXPECT_EQ(nullptr, Manager->GetDriver(-1));
    EXPECT_EQ(nullptr, Manager->GetDriverDescription(3));
}

TEST_F(RenderManagerContextTest, BackendIdentitySurvivesDescriptionChanges) {
    Driver()->Backend(CKRasterizerBackend::OpenGL);
    Driver()->Description("Localized adapter");
    Manager->RefreshDriverCaps(0);
    auto *desc = Manager->GetRenderDriverDescription(0);
    ASSERT_NE(nullptr, desc);
    EXPECT_STREQ("opengl", desc->DriverName);
    EXPECT_STREQ("Localized adapter", desc->DriverDesc);
    EXPECT_EQ(CKRST_OPENGL, desc->Caps2D.Family);
    Driver()->Description("Renamed adapter");
    Manager->RefreshDriverCaps(0);
    EXPECT_STREQ("opengl", desc->DriverName);
    EXPECT_STREQ("Renamed adapter", desc->DriverDesc);

    Driver()->Backend(CKRasterizerBackend::SdlGpu);
    Driver()->Description("OpenGL Driver");
    Manager->RefreshDriverCaps(0);
    EXPECT_STREQ("sdlgpu", desc->DriverName);
    EXPECT_NE(CKRST_OPENGL, desc->Caps2D.Family);
    Driver(1)->Backend(CKRasterizerBackend::Null);
    Manager->RefreshDriverCaps(1);
    EXPECT_STREQ("null", Manager->GetRenderDriverDescription(1)->DriverName);
}

TEST_F(RenderManagerContextTest, SoftwarePreferenceAndAlphaPromotionUseOrderedDriverFormats) {
    EXPECT_EQ(1, Manager->GetPreferredSoftwareDriver());
    Manager->m_Drivers[2].Caps2D.Family = CKRST_OPENGL;
    EXPECT_EQ(2, Manager->GetPreferredSoftwareDriver());
    VxImageDescEx format;
    VxPixelFormat2ImageDesc(_24_RGB888, format);
    CKBYTE pixel = 71;
    format.Width = 11;
    format.Height = 13;
    format.BytesPerLine = 71;
    format.Image = &pixel;
    const CKDWORD flags = format.Flags;
    Manager->FindNearestTextureFormatWithAlpha(0, format);
    // Both alpha formats are eight bits away: the first enumerated one wins.
    EXPECT_EQ(16, format.BitsPerPixel);
    EXPECT_EQ(0x8000u, format.AlphaMask);
    EXPECT_EQ(0x7c00u, format.RedMask);
    EXPECT_EQ(0x03e0u, format.GreenMask);
    EXPECT_EQ(0x001fu, format.BlueMask);
    EXPECT_EQ(11, format.Width);
    EXPECT_EQ(13, format.Height);
    EXPECT_EQ(71, format.BytesPerLine);
    EXPECT_EQ(&pixel, format.Image);
    EXPECT_EQ(flags, format.Flags);
    Manager->m_Drivers[0].TextureFormats.Resize(0);
    Manager->FindNearestTextureFormatWithAlpha(0, format);
    EXPECT_EQ(16, format.BitsPerPixel);
    EXPECT_EQ(0x8000u, format.AlphaMask);
}

TEST_F(RenderManagerContextTest, DefaultMaterialIsAStableExcludedContextObjectAndCanBeRecreated) {
    CKMaterial *material = Manager->GetDefaultMaterial();
    ASSERT_NE(nullptr, material);
    EXPECT_EQ(material, Manager->GetDefaultMaterial());
    EXPECT_EQ(material, Context->GetObject(material->GetID()));
    EXPECT_TRUE((material->GetObjectFlags() & CK_OBJECT_NOTTOBELISTEDANDSAVED) == CK_OBJECT_NOTTOBELISTEDANDSAVED);
    Manager->m_DefaultMat = nullptr;
    CKMaterial *replacement = Manager->GetDefaultMaterial();
    ASSERT_NE(nullptr, replacement);
    EXPECT_NE(material, replacement);
    EXPECT_NE(material->GetID(), replacement->GetID());
    EXPECT_EQ(replacement, Manager->GetDefaultMaterial());
    EXPECT_EQ(material, Context->GetObject(material->GetID()));
}

TEST_F(RenderManagerContextTest, ScreenPointLookupUsesARealHiddenWindowAndPublicationOrder) {
    ASSERT_NO_FATAL_FAILURE(CreateHiddenWindow(64, 48));
    ASSERT_TRUE(SDL_SetWindowPosition(Window, 100, 120));
    int x = 0, y = 0;
    ASSERT_TRUE(SDL_GetWindowPosition(Window, &x, &y));
    CKRenderContext *first = Manager->CreateRenderContext(Window);
    CKRenderContext *second = Manager->CreateRenderContext(Window);
    ASSERT_NE(nullptr, first);
    ASSERT_NE(nullptr, second);
    CKPOINT inside = {x + 31, y + 23}, firstCorner = {x, y}, lastCorner = {x + 64, y + 48};
    CKPOINT before = {x - 1, y + 1}, after = {x + 65, y + 49};
    EXPECT_EQ(first, Manager->GetRenderContextFromPoint(inside));
    EXPECT_EQ(first, Manager->GetRenderContextFromPoint(firstCorner));
    EXPECT_EQ(first, Manager->GetRenderContextFromPoint(lastCorner));
    EXPECT_EQ(nullptr, Manager->GetRenderContextFromPoint(before));
    EXPECT_EQ(nullptr, Manager->GetRenderContextFromPoint(after));
    Manager->RemoveRenderContext(first);
    EXPECT_EQ(second, Manager->GetRenderContextFromPoint(inside));
}

TEST_F(RenderManagerContextTest, DriverStorageRetainsIdentityAndPublishesBothCapabilityBlocks) {
    for (int i = 0; i < 3; ++i) {
        VxDriverDescEx *stored = Manager->GetDriverDescription(i);
        VxDriverDesc *visible = Manager->GetRenderDriverDescription(i);
        ASSERT_NE(nullptr, stored);
        ASSERT_NE(nullptr, visible);
        EXPECT_EQ(static_cast<CKDWORD>(i), stored->DriverId);
        EXPECT_EQ(Manager->m_Rasterizers[0], stored->Rasterizer);
        EXPECT_EQ(Driver(i), stored->RasterizerDriver);
        EXPECT_TRUE(stored->CapsUpToDate);
        EXPECT_EQ(i == 0 ? TRUE : FALSE, stored->Hardware);
        EXPECT_STREQ(i == 0 ? "Hardware observer" : i == 1 ? "Software observer" : "Second software observer",
                     stored->DriverDesc);
        EXPECT_STREQ(stored->DriverDesc, stored->DriverDesc2);
        EXPECT_STREQ(stored->DriverDesc, visible->DriverDesc);
        EXPECT_STREQ(stored->DriverDesc2, visible->DriverName);
        const CKDWORD specific = stored->Caps3D.CKRasterizerSpecificCaps;
        EXPECT_EQ(i == 0 ? 0u : static_cast<CKDWORD>(CKRST_SPECIFICCAPS_SOFTWARE),
                  specific & CKRST_SPECIFICCAPS_SOFTWARE);
        EXPECT_EQ(i == 0 ? static_cast<CKDWORD>(CKRST_SPECIFICCAPS_HARDWARE | CKRST_SPECIFICCAPS_HARDWARETL) : 0u,
                  specific & (CKRST_SPECIFICCAPS_HARDWARE | CKRST_SPECIFICCAPS_HARDWARETL));
        EXPECT_EQ(0, memcmp(&stored->Caps2D, &visible->Caps2D, sizeof(stored->Caps2D)));
        EXPECT_EQ(0, memcmp(&stored->Caps3D, &visible->Caps3D, sizeof(stored->Caps3D)));
        EXPECT_EQ(static_cast<CKDWORD>(CKRST_2DCAPS_WINDOWED | CKRST_2DCAPS_3D),
                  stored->Caps2D.Caps & (CKRST_2DCAPS_WINDOWED | CKRST_2DCAPS_3D));
    }
}

TEST_F(RenderManagerContextTest, DriverNamesTruncateAtTheBufferBoundaryAndReplaceBothCachedNames) {
    char name[769];
    for (int i = 0; i < 768; ++i) name[i] = 'a' + i % 26;
    name[768] = '\0';
    Driver()->Description(name);
    Manager->RefreshDriverCaps(0);
    VxDriverDescEx *stored = Manager->GetDriverDescription(0);
    VxDriverDesc *visible = Manager->GetRenderDriverDescription(0);
    EXPECT_EQ(511u, strlen(stored->DriverDesc));
    EXPECT_EQ(511u, strlen(stored->DriverDesc2));
    EXPECT_EQ(0, memcmp(name, stored->DriverDesc, 511));
    EXPECT_EQ('\0', stored->DriverDesc[511]);
    EXPECT_EQ('\0', stored->DriverDesc2[511]);
    EXPECT_STREQ(stored->DriverDesc, visible->DriverDesc);
    EXPECT_STREQ(stored->DriverDesc2, visible->DriverName);
    Driver()->Description("Short updated driver");
    Manager->RefreshDriverCaps(0);
    EXPECT_EQ(stored, Manager->GetDriverDescription(0));
    EXPECT_EQ(visible, Manager->GetRenderDriverDescription(0));
    EXPECT_STREQ("Short updated driver", stored->DriverDesc);
    EXPECT_STREQ("Short updated driver", stored->DriverDesc2);
    EXPECT_STREQ("Short updated driver", visible->DriverDesc);
    EXPECT_STREQ("Short updated driver", visible->DriverName);
    EXPECT_EQ(0u, stored->DriverId);
    EXPECT_EQ(Driver(), stored->RasterizerDriver);
}

TEST_F(RenderManagerContextTest, RefreshCopiesDriverArraysAndLimitsWithoutAliasingPublishedTextureFormats) {
    VxDriverDescEx *stored = Manager->GetDriverDescription(0);
    VxDriverDesc *visible = Manager->GetRenderDriverDescription(0);
    ASSERT_EQ(1, stored->DisplayModeCount);
    ASSERT_EQ(3, stored->TextureFormats.Size());
    EXPECT_EQ(stored->DisplayModes, visible->DisplayModes);
    EXPECT_NE(stored->TextureFormats.Begin(), visible->TextureFormats.Begin());
    Driver()->PublishCaps(TRUE, 1366);
    Driver()->PublishFirstFormat(_16_RGB565);
    Driver()->HasNativeLimits = TRUE;
    Driver()->Limits.MaxTextureSize = 512;
    Driver()->Limits.MaxUserClipPlanes = 2;
    Driver()->Limits.MaxLights = 3;
    Driver()->Limits.MaxTextureStages = 2;
    EXPECT_EQ(800, stored->DisplayModes[0].Width);
    EXPECT_EQ(_24_RGB888, VxImageDesc2PixelFormat(stored->TextureFormats[0]));

    Manager->RefreshDriverCaps(0);
    EXPECT_EQ(stored, Manager->GetDriverDescription(0));
    EXPECT_EQ(visible, Manager->GetRenderDriverDescription(0));
    ASSERT_EQ(1, stored->DisplayModeCount);
    EXPECT_EQ(1366, stored->DisplayModes[0].Width);
    EXPECT_EQ(600, stored->DisplayModes[0].Height);
    EXPECT_EQ(32, stored->DisplayModes[0].Bpp);
    EXPECT_EQ(75, stored->DisplayModes[0].RefreshRate);
    EXPECT_EQ(stored->DisplayModes, visible->DisplayModes);
    ASSERT_EQ(3, stored->TextureFormats.Size());
    ASSERT_EQ(3, visible->TextureFormats.Size());
    EXPECT_EQ(_16_RGB565, VxImageDesc2PixelFormat(stored->TextureFormats[0]));
    EXPECT_EQ(_16_RGB565, VxImageDesc2PixelFormat(visible->TextureFormats[0]));
    EXPECT_EQ(512u, stored->Caps3D.MaxTextureWidth);
    EXPECT_EQ(512u, stored->Caps3D.MaxTextureHeight);
    EXPECT_EQ(512u, stored->Caps3D.MaxTextureRatio);
    EXPECT_EQ(2u, stored->Caps3D.MaxClipPlanes);
    EXPECT_EQ(3u, stored->Caps3D.MaxActiveLights);
    EXPECT_EQ(2u, stored->Caps3D.MaxNumberTextureStage);
    EXPECT_EQ(2u, stored->Caps3D.MaxNumberBlendStage);
    EXPECT_EQ(0, memcmp(&stored->Caps3D, &visible->Caps3D, sizeof(stored->Caps3D)));

    visible->TextureFormats[0].Width = 17;
    EXPECT_NE(17, stored->TextureFormats[0].Width);
    Driver()->PublishCaps(TRUE, 1920);
    Driver()->PublishFirstFormat(_32_ARGB8888);
    EXPECT_EQ(1366, stored->DisplayModes[0].Width);
    EXPECT_EQ(_16_RGB565, VxImageDesc2PixelFormat(stored->TextureFormats[0]));
    Manager->RefreshDriverCaps(0);
    EXPECT_EQ(1920, visible->DisplayModes[0].Width);
    EXPECT_EQ(_32_ARGB8888, VxImageDesc2PixelFormat(visible->TextureFormats[0]));
}
} // namespace
