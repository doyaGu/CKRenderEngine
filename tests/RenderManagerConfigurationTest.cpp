#include "XText.h"
#include "XPathText.h"
#include <gtest/gtest.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include "CKAll.h"
#include "CKRenderConfiguration.h"
#include "CKRasterizer.h"
#include "../src/CKRasterizer/CKRasterizerLib/CKRenderSettings.h"
#include "RCKRenderManager.h"
#include "RCKRenderObject.h"
#include "RCK3dEntity.h"
#include "RCK2dEntity.h"
#include "RCKMaterial.h"
#include "RCKTexture.h"
#include "RCKSprite.h"

extern void SetProcessorSpecific_FunctionsPtr();
extern XClassArray<CKRasterizerInfo> g_RasterizersInfo;

namespace {
class ClassificationDriver : public CKRasterizerDriver {
public:
    CKBOOL DescriptionAvailable;
    ClassificationDriver(CKRasterizer *owner, CKDWORD index, CKBOOL hardware, CKBOOL available)
        : CKRasterizerDriver(owner, index, "classification observer", hardware), DescriptionAvailable(available) {}
    CKBOOL GetDesc(CKRasterizerDriverDesc *desc) const override {
        return DescriptionAvailable ? CKRasterizerDriver::GetDesc(desc) : FALSE;
    }
};
class ClassificationRasterizer : public CKRasterizer {
public:
    ClassificationRasterizer() {
        AddDriver(new ClassificationDriver(this, 0, FALSE, TRUE));
        AddDriver(new ClassificationDriver(this, 1, TRUE, TRUE));
        AddDriver(new ClassificationDriver(this, 2, TRUE, FALSE));
    }
};
CKRasterizer *StartClassification(WIN_HANDLE) { return new ClassificationRasterizer; }
void CloseClassification(CKRasterizer *rasterizer) { delete rasterizer; }

class RenderManagerConfigurationTest : public ::testing::Test {
protected:
    CKContext *Context = nullptr, *Other = nullptr;
    XClassArray<CKRasterizerInfo> Saved;
    static CKDWORD Option(const RCKRenderManager *manager, const char *key) {
        for (int i = 0; i < manager->m_Options.Size(); ++i)
            if (strcmp(manager->m_Options[i]->Key.CStr(), key) == 0)
                return manager->m_Options[i]->Value;
        ADD_FAILURE() << "Missing option " << key;
        return 0xffffffffu;
    }
    void SetUp() override {
        SetProcessorSpecific_FunctionsPtr();
        ASSERT_EQ(CK_OK, CKStartUp());
        CKCLASSREGISTERCID(RCKRenderObject, CKCID_BEOBJECT);
        CKCLASSREGISTERCID(RCK3dEntity, CKCID_RENDEROBJECT);
        CKCLASSREGISTERCID(RCK2dEntity, CKCID_RENDEROBJECT);
        CKCLASSREGISTERCID(RCKMaterial, CKCID_BEOBJECT);
        CKCLASSREGISTERCID(RCKTexture, CKCID_BEOBJECT);
        CKCLASSREGISTERCID(RCKSprite, CKCID_2DENTITY);
        CKBuildClassHierarchyTable();
        CKRenderSettingsClearOverridesForTests();
        Saved = g_RasterizersInfo;
        g_RasterizersInfo.Clear();
        CKRasterizerInfo factory;
        factory.StartFct = StartClassification;
        factory.CloseFct = CloseClassification;
        factory.InterfaceRevision = CKRST_INTERFACE_REVISION;
        g_RasterizersInfo.PushBack(factory);
        ASSERT_EQ(CK_OK, CKCreateContext(&Context, nullptr, 0, 0));
    }
    void TearDown() override {
        if (Other) CKCloseContext(Other);
        if (Context) CKCloseContext(Context);
        g_RasterizersInfo = Saved;
        CKRenderSettingsClearOverridesForTests();
        CKShutdown();
    }
};

TEST_F(RenderManagerConfigurationTest, RealIniValuesReachManagerOptionsAndFutureResourceDefaults) {
    RCKRenderManager *manager = new RCKRenderManager(Context);
    const char *keys[] = {"ForceLinearFog", "ForceSoftware", "DisableFilter", "Antialias",
                          "DisableMipmap", "DisableSpecular", "EnableScreenDump", "TextureCacheManagement"};
    const CKDWORD values[] = {1, 1, 1, 4, 1, 1, 1, 0};
    for (int i = 0; i < 8; ++i)
        EXPECT_EQ(values[i], Option(manager, keys[i])) << keys[i];
    RCKTexture texture(Context);
    RCKSprite sprite(Context);
    EXPECT_EQ(_16_RGB565, texture.GetDesiredVideoFormat());
    EXPECT_EQ(_DXT5, sprite.GetDesiredVideoFormat());
}

TEST_F(RenderManagerConfigurationTest, MissingIniEntriesKeepTheConstructorsDefaults) {
    RCKRenderManager *manager = new RCKRenderManager(Context);
    EXPECT_EQ(1u, Option(manager, "UseIndexBuffers"));
    EXPECT_EQ(16u, Option(manager, "VertexCache"));
    EXPECT_EQ(1u, Option(manager, "SortTransparentObjects"));
}

TEST_F(RenderManagerConfigurationTest, InvalidFormatsKeepDefaultsAndLaterSettingsDoNotMutateAnExistingManager) {
    RCKRenderManager *first = new RCKRenderManager(Context);
    CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection::Root, "TextureVideoFormat", "invalid-format");
    CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection::Root, "SpriteVideoFormat", "invalid-format");
    CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection::Root, "Antialias", "2");
    ASSERT_EQ(CK_OK, CKCreateContext(&Other, nullptr, 0, 0));
    RCKRenderManager *second = new RCKRenderManager(Other);
    EXPECT_EQ(_32_ARGB8888, second->m_TextureVideoFormat.Value);
    EXPECT_EQ(_32_ARGB8888, second->m_SpriteVideoFormat.Value);
    EXPECT_EQ(2u, Option(second, "Antialias"));
    EXPECT_EQ(4u, Option(first, "Antialias"));
    EXPECT_EQ(_16_RGB565, first->m_TextureVideoFormat.Value);
}

TEST_F(RenderManagerConfigurationTest, HardwareClassificationOrdersDriversAndTreatsUnavailableDescriptionsAsNonHardware) {
    RCKRenderManager *manager = new RCKRenderManager(Context);
    ASSERT_EQ(3, manager->GetRenderDriverCount());
    CKRasterizer *factory = manager->m_Rasterizers[0];
    EXPECT_EQ(factory->GetDriver(1), manager->GetDriver(0));
    EXPECT_EQ(factory->GetDriver(0), manager->GetDriver(1));
    EXPECT_EQ(factory->GetDriver(2), manager->GetDriver(2));
    EXPECT_TRUE(manager->m_Drivers[0].Hardware);
    EXPECT_FALSE(manager->m_Drivers[1].Hardware);
    EXPECT_FALSE(manager->m_Drivers[2].Hardware);
    EXPECT_EQ(1, manager->GetPreferredSoftwareDriver());
    EXPECT_EQ(1, manager->m_Rasterizers.Size());
}
} // namespace

TEST_F(RenderManagerConfigurationTest, ExplicitFilesIsolateContextsAndFailedLoadsPreserveTheirSettings) {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    struct Files {
        std::filesystem::path First, Second;
        ~Files() {
            std::error_code error;
            std::filesystem::remove(First, error);
            std::filesystem::remove(Second, error);
        }
    } files{std::filesystem::temp_directory_path() / ("nemo2-context-first-" + XNumberText(nonce) + ".ini").CStr(),
            std::filesystem::temp_directory_path() / ("nemo2-context-second-" + XNumberText(nonce) + ".ini").CStr()};
    for (const auto &entry : {std::make_pair(files.First, 2), std::make_pair(files.Second, 8)}) {
        FILE *file = fopen(XPathText(entry.first).CStr(), "wb");
        ASSERT_NE(nullptr, file);
        fprintf(file, "<CK2_3D>\nAntialias=%d\nRenderScale=0.5\n<SdlGpu>\nDriver=auto\nWorkers=%d\nFFJit=0\n</SdlGpu>\n"
                      "<Debug>\n<FrameLog>\nEnabled=1\n</FrameLog>\n</Debug>\n</CK2_3D>\n", entry.second, entry.second);
        fclose(file);
    }
    auto *first = new RCKRenderManager(Context);
    ASSERT_EQ(CK_OK, CKCreateContext(&Other, nullptr, 0, 0));
    auto *second = new RCKRenderManager(Other);
    ASSERT_EQ(CK_OK, CKSetRenderSettingsFile(Context, XPathText(files.First).CStr()));
    ASSERT_EQ(CK_OK, CKSetRenderSettingsFile(Other, XPathText(files.Second).CStr()));
    EXPECT_EQ(2u, Option(first, "Antialias"));
    EXPECT_EQ(8u, Option(second, "Antialias"));
    CKRenderSettingsView firstGpu(CKRenderSettingsSection::SdlGpu, &first->m_Settings->Configuration);
    CKRenderSettingsView secondGpu(CKRenderSettingsSection::SdlGpu, &second->m_Settings->Configuration);
    EXPECT_EQ(2, firstGpu.GetInt("Workers", -1));
    EXPECT_EQ(8, secondGpu.GetInt("Workers", -1));
    EXPECT_FALSE(firstGpu.GetBool("FFJit", true));
    EXPECT_EQ(_32_ARGB8888, first->m_TextureVideoFormat.Value);
    std::filesystem::remove(files.First);
    XString scale;
    ASSERT_TRUE(CKRenderRootSettings(Context).GetString("RenderScale", scale));
    EXPECT_STREQ("0.5", scale.CStr());
    EXPECT_TRUE(CKRenderDiagnosticsSettings(Context).FrameLog.Enabled);
    EXPECT_EQ(CKERR_INVALIDPARAMETER, CKSetRenderSettingsFile(Context, "missing-context-settings.ini"));
    EXPECT_EQ(2, firstGpu.GetInt("Workers", -1));
    EXPECT_FALSE(firstGpu.GetBool("FFJit", true));
    EXPECT_EQ(2u, Option(first, "Antialias"));
    EXPECT_EQ(CK_OK, CKSetRenderSettingsFile(Other, nullptr));
    EXPECT_EQ(4u, Option(second, "Antialias"));
    EXPECT_EQ(2u, Option(first, "Antialias"));
    EXPECT_EQ(CKERR_INVALIDPARAMETER, CKSetRenderSettingsFile(nullptr, XPathText(files.First).CStr()));
}

int main(int argc, char **argv) {
    // This executable owns its input file and environment. Settings are read
    // through the production parser before any manager is constructed.
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("nemo2-render-settings-" + XNumberText(sizeof(void *)) + "-" + XNumberText(nonce) + ".ini").CStr();
    FILE *file = fopen(XPathText(path).CStr(), "wb");
    if (!file) return 2;
    fputs("<CK2_3D>\nForceLinearFog=1\nForceSoftware=1\nDisableFilter=1\nAntialias=4\n"
          "DisableMipmap=1\nDisableSpecular=1\nEnableScreenDump=1\nTextureCacheManagement=0\n"
          "TextureVideoFormat=_16_RGB565\nSpriteVideoFormat=_DXT5\n</CK2_3D>\n", file);
    fclose(file);
    const char *existing = std::getenv("CKRE_SETTINGS_FILE");
    const XText previous = existing ? existing : "";
#ifdef _WIN32
    const int environmentResult = _putenv_s("CKRE_SETTINGS_FILE", XPathText(path).CStr());
#else
    const int environmentResult = setenv("CKRE_SETTINGS_FILE", XPathText(path).CStr(), 1);
#endif
    if (environmentResult != 0) {
        std::filesystem::remove(path);
        return 2;
    }
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
#ifdef _WIN32
    _putenv_s("CKRE_SETTINGS_FILE", previous.CStr());
#else
    if (existing) setenv("CKRE_SETTINGS_FILE", previous.CStr(), 1);
    else unsetenv("CKRE_SETTINGS_FILE");
#endif
    std::filesystem::remove(path);
    return result;
}
