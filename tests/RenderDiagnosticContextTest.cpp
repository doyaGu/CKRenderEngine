#include "XText.h"
#include "XPathText.h"
#include <gtest/gtest.h>
#include "CKRenderDiagnosticsContext.h"
#include "CKRenderContextDiagnostics.h"
#include "CKRenderSettings.h"
#include "CKDebugLogger.h"
#include "CKRenderPerfStats.h"
#include "CKRenderFrameCostStats.h"
#include "CKFFDebug.h"
#include "CKFixedFunctionPipeline.h"
#include "VxWindowFunctions.h"
#include "VxSharedLibrary.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

class RenderDiagnosticContextTest : public ::testing::Test {
protected:
    std::filesystem::path Directory;
    void SetUp() override {
        Directory = std::filesystem::temp_directory_path() /
            ("nemo-diagnostics-" + XNumberText(std::chrono::steady_clock::now().time_since_epoch().count())).CStr();
        ASSERT_TRUE(std::filesystem::create_directory(Directory));
    }
    void TearDown() override { std::filesystem::remove_all(Directory); }
    XText Path(const char *name) { return XPathText((Directory / name)); }
    void Configure(CKRenderSettingsState &settings, CKRenderDiagnosticsContext &context,
                   const char *name, int warmup, int samples, int drawLimit = 1, bool explicitPath = true) {
        const XText ini = Path((XText(name) + ".ini").CStr());
        std::ofstream file(ini.CStr());
        XText logPath = explicitPath ? Path(name) : "";
        for (char &c : logPath)
            if (c == '\\') c = '/';
        file << "<CK2_3D>\n<Debug>\nOutput=1\nLogPath=" << logPath
             << "\n<RenderStats>\nEnabled=1\n</RenderStats>\n<FFPLog>\nDrawLimit=" << drawLimit
             << "\n</FFPLog>\n<FrameCostStats>\nEnabled=1\nWarmupFrames=" << warmup
             << "\nSampleFrames=" << samples << "\nOutput=log\n</FrameCostStats>\n</Debug>\n</CK2_3D>\n";
        file.close();
        ASSERT_TRUE(settings.Load(ini.CStr()));
        context.Configure(&settings);
        CKRenderDiagnosticScope scope(context.Handle());
        CKDebugLogger::Instance().EnableDebuggerOutput(false);
    }
    XText Read(const char *name) {
        std::ifstream file(Path(name).CStr());
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }
};

TEST_F(RenderDiagnosticContextTest, InterleavedScopesKeepLogsCountersAndWarmupIndependent) {
    CKRenderSettingsState aSettings, bSettings;
    CKRenderDiagnosticsContext a, b;
    Configure(aSettings, a, "a.log", 0, 2, 2);
    Configure(bSettings, b, "b.log", 1, 1, 7);
    ASSERT_NE(a.Handle()->Id, b.Handle()->Id);
    CKRenderFrameCostStatsSnapshot aSnapshot = {}, bSnapshot = {};
    {
        CKRenderDiagnosticScope outer(a.Handle());
        CK_LOG("Test", "alpha");
        CKRenderPerfBeginFrame(1, 0, 0, 0);
        CKRenderPerfCurrent().MeshRenderCalls = 13;
        CKRenderFrameCostStatsBeginRenderFrame(1, 0, 0, 0);
        CKRenderFrameCostStatsAddDrawPrimitive();
        EXPECT_EQ(2, CKFFDebugConfig::Get().DrawLogLimit);
        {
            CKRenderDiagnosticScope inner(b.Handle());
            CK_LOG("Test", "beta");
            CKRenderPerfBeginFrame(2, 0, 0, 0);
            CKRenderPerfCurrent().MeshRenderCalls = 29;
            CKRenderFrameCostStatsBeginRenderFrame(2, 0, 0, 0);
            EXPECT_FALSE(CKRenderFrameCostStatsIsCollecting());
            EXPECT_EQ(7, CKFFDebugConfig::Get().DrawLogLimit);
            struct Library { VxSharedLibrary Value; ~Library() { Value.ReleaseLibrary(); } } module;
            ASSERT_NE(nullptr, module.Value.Load(CKRE_DIAGNOSTIC_PROBE));
            typedef void (*Probe)(const CKRenderDiagnosticHandle *);
            Probe probe = reinterpret_cast<Probe>(module.Value.GetFunctionPtr("CKREDiagnosticProbe"));
            ASSERT_NE(nullptr, probe);
            probe(a.Handle());
            module.Value.ReleaseLibrary();
            EXPECT_EQ(b.Handle(), CKRenderCurrentDiagnostics());
            CKRenderFrameCostStatsEndRenderFrame();
            CKRenderFrameCostStatsCopySnapshot(&bSnapshot);
            EXPECT_EQ(29u, CKRenderPerfCurrent().MeshRenderCalls);
        }
        EXPECT_EQ(a.Handle(), CKRenderCurrentDiagnostics());
        EXPECT_EQ(13u, CKRenderPerfCurrent().MeshRenderCalls);
        CKRenderFrameCostStatsEndRenderFrame();
        CKRenderFrameCostStatsCopySnapshot(&aSnapshot);
    }
    EXPECT_EQ(nullptr, CKRenderCurrentDiagnostics());
    EXPECT_EQ(1u, aSnapshot.SampledFrames);
    EXPECT_EQ(2u, aSnapshot.DrawPrimitiveCalls);
    EXPECT_EQ(0u, bSnapshot.SampledFrames);
    EXPECT_EQ(0u, bSnapshot.DrawPrimitiveCalls);
    EXPECT_NE(XText::NPos, Read("a.log").Find("alpha"));
    EXPECT_NE(XText::NPos, Read("a.log").Find("from-module"));
    EXPECT_EQ(XText::NPos, Read("a.log").Find("beta"));
    EXPECT_NE(XText::NPos, Read("b.log").Find("beta"));
    EXPECT_EQ(XText::NPos, Read("b.log").Find("alpha"));
}

static void RunDiagnosticFrames(CKRenderDiagnosticsContext *context, const char *message, int count) {
    CKRenderDiagnosticScope scope(context->Handle());
    CKRenderPerfBeginFrame(0, 0, 0, 0);
    CKRenderFrameCostStatsBeginRenderFrame(0, 0, 0, 0);
    for (int i = 0; i < count; ++i) {
        CK_LOG("Thread", message);
        ++CKRenderPerfCurrent().DrawPrimitiveCalls;
        CKRenderFrameCostStatsAddDrawPrimitive();
    }
    CKRenderFrameCostStatsEndRenderFrame();
    CKRenderFrameCostStatsAddPlayerTiming(1, 0, 0, 0, TRUE, TRUE);
}

TEST_F(RenderDiagnosticContextTest, ConcurrentContextsAndOutputGatesDoNotShareState) {
    CKRenderSettingsState aSettings, bSettings;
    CKRenderDiagnosticsContext a, b;
    Configure(aSettings, a, "a.log", 0, 1);
    Configure(bSettings, b, "b.log", 0, 1);
    std::thread first(RunDiagnosticFrames, &a, "thread-alpha", 19);
    std::thread second(RunDiagnosticFrames, &b, "thread-beta", 37);
    first.join();
    second.join();
    CKRenderFrameCostStatsSnapshot snapshot = {};
    {
        CKRenderDiagnosticScope scope(a.Handle());
        EXPECT_EQ(19u, CKRenderPerfCurrent().DrawPrimitiveCalls);
        CKRenderFrameCostStatsCopySnapshot(&snapshot);
        EXPECT_EQ(19u, snapshot.DrawPrimitiveCalls);
        EXPECT_TRUE(snapshot.Completed);
        CKDebugLogger::Instance().EnableOutput(false);
        CK_LOG("Test", "suppressed-alpha");
        CKRenderFrameCostStatsResetForTests();
    }
    {
        CKRenderDiagnosticScope scope(b.Handle());
        EXPECT_TRUE(CKDebugLogger::OutputEnabled());
        EXPECT_EQ(37u, CKRenderPerfCurrent().DrawPrimitiveCalls);
        CKRenderFrameCostStatsCopySnapshot(&snapshot);
        EXPECT_EQ(37u, snapshot.DrawPrimitiveCalls);
        EXPECT_TRUE(snapshot.Completed);
        CK_LOG("Test", "beta-still-enabled");
    }
    EXPECT_EQ(XText::NPos, Read("a.log").Find("thread-beta"));
    EXPECT_EQ(XText::NPos, Read("b.log").Find("thread-alpha"));
    EXPECT_EQ(XText::NPos, Read("a.log").Find("suppressed-alpha"));
    EXPECT_NE(XText::NPos, Read("b.log").Find("beta-still-enabled"));
    EXPECT_NE(XText::NPos, Read("a.log").Find("FrameCostStats.Core"));
    EXPECT_NE(XText::NPos, Read("b.log").Find("FrameCostStats.Core"));
}

TEST_F(RenderDiagnosticContextTest, ResetAndRecreationPreserveOtherContextsAndTheUnboundFallback) {
    CKRenderDiagnosticScope unbound(nullptr);
    struct Overrides {
        ~Overrides() {
            CKRenderSettingsClearOverridesForTests();
            CKRenderFrameCostStatsResetForTests();
        }
    } overrides;
    CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection::DebugFrameCostStats, "Enabled", "1");
    CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection::DebugFrameCostStats, "WarmupFrames", "0");
    CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection::DebugFrameCostStats, "SampleFrames", "2");
    CKRenderSettingsSetOverrideForTests(CKRenderSettingsSection::DebugFrameCostStats, "Output", "none");
    CKRenderFrameCostStatsResetForTests();
    CKRenderFrameCostStatsBeginRenderFrame(0, 0, 0, 0);
    CKRenderFrameCostStatsAddDrawPrimitive();
    CKRenderFrameCostStatsEndRenderFrame();

    CKRenderSettingsState aSettings, bSettings;
    CKRenderDiagnosticsContext a, b;
    Configure(aSettings, a, "a.log", 0, 2);
    Configure(bSettings, b, "b.log", 0, 2);
    {
        CKRenderDiagnosticScope scope(a.Handle());
        CKRenderContextLogLimits().CameraAttach = 16;
        CKRenderPerfCurrent().MeshRenderCalls = 13;
        CKRenderPerfResetNowCallCountForTests();
        CKRenderPerfNow();
        EXPECT_EQ(1u, CKRenderPerfNowCallCountForTests());
    }
    {
        CKRenderDiagnosticScope scope(b.Handle());
        EXPECT_EQ(0, CKRenderContextLogLimits().CameraAttach);
        EXPECT_EQ(0u, CKRenderPerfNowCallCountForTests());
        CKRenderPerfCurrent().MeshRenderCalls = 29;
    }
    a.Configure(&aSettings);
    {
        CKRenderDiagnosticScope scope(a.Handle());
        EXPECT_EQ(0, CKRenderContextLogLimits().CameraAttach);
        EXPECT_EQ(0u, CKRenderPerfCurrent().MeshRenderCalls);
        EXPECT_EQ(0u, CKRenderPerfNowCallCountForTests());
    }
    {
        CKRenderDiagnosticScope scope(b.Handle());
        EXPECT_EQ(29u, CKRenderPerfCurrent().MeshRenderCalls);
    }
    uint64_t retiredId;
    {
        CKRenderDiagnosticsContext retired;
        retiredId = retired.Handle()->Id;
        CKRenderDiagnosticScope scope(retired.Handle());
        CKRenderPerfCurrent().MeshRenderCalls = 99;
    }
    {
        CKRenderDiagnosticsContext replacement;
        EXPECT_NE(retiredId, replacement.Handle()->Id);
        CKRenderDiagnosticScope scope(replacement.Handle());
        EXPECT_EQ(0u, CKRenderPerfCurrent().MeshRenderCalls);
    }
    CKRenderFrameCostStatsSnapshot legacy = {};
    CKRenderFrameCostStatsCopySnapshot(&legacy);
    EXPECT_EQ(1u, legacy.SampledFrames);
    EXPECT_EQ(1u, legacy.DrawPrimitiveCalls);
}

TEST_F(RenderDiagnosticContextTest, FixedFunctionEntriesSelectTheirBoundOwner) {
    CKRenderSettingsState aSettings, bSettings;
    CKRenderDiagnosticsContext a, b;
    Configure(aSettings, a, "a.log", 0, 2);
    Configure(bSettings, b, "b.log", 0, 2);
    CKFixedFunctionPipeline first, second;
    first.SetDiagnosticContext(a.Handle());
    second.SetDiagnosticContext(b.Handle());
    {
        CKRenderDiagnosticScope scope(b.Handle());
        CKRenderFrameCostStatsBeginRenderFrame(0, 0, 0, 0);
    }
    CKRenderDiagnosticScope caller(a.Handle());
    CKRenderFrameCostStatsBeginRenderFrame(0, 0, 0, 0);
    EXPECT_TRUE(first.FinishDraw(CK_OK, 0));
    EXPECT_TRUE(first.FinishDraw(CK_OK, 0));
    EXPECT_TRUE(second.FinishDraw(CK_OK, 0));
    EXPECT_FALSE(second.FinishDraw(CKERR_INVALIDPARAMETER, 0));
    EXPECT_EQ(a.Handle(), CKRenderCurrentDiagnostics());
    EXPECT_EQ(0u, first.GetRejectedDrawCount(CKFF_DRAW_REJECT_BACKEND_ERROR));
    EXPECT_EQ(1u, second.GetRejectedDrawCount(CKFF_DRAW_REJECT_BACKEND_ERROR));
    CKRenderFrameCostStatsSnapshot snapshot = {};
    CKRenderFrameCostStatsCopySnapshot(&snapshot);
    EXPECT_EQ(2u, snapshot.SubmittedDraws);
    {
        CKRenderDiagnosticScope scope(b.Handle());
        CKRenderFrameCostStatsCopySnapshot(&snapshot);
        EXPECT_EQ(1u, snapshot.SubmittedDraws);
    }
    EXPECT_EQ(XText::NPos, Read("a.log").Find("FFPReject"));
    EXPECT_NE(XText::NPos, Read("b.log").Find("FFPReject"));
}

TEST_F(RenderDiagnosticContextTest, ExplicitLogPathOverridesThePendingDefault) {
    CKRenderSettingsState settings;
    CKRenderDiagnosticsContext context;
    Configure(settings, context, "pending", 0, 1, 1, false);
    CKRenderDiagnosticScope scope(context.Handle());
    CKDebugLogger &logger = CKDebugLogger::Instance();
    const XText path = Path("chosen.log");
    logger.SetLogFilePath(path.CStr());
    CK_LOG("Test", "explicit destination");
    logger.EnableOutput(false);
    EXPECT_NE(XText::NPos, Read("chosen.log").Find("explicit destination"));
}

static XText WriteDefaultLog(CKRenderDiagnosticsContext &context, const char *message) {
    const XText name = "CK2_3D_Debug.context-" + XNumberText(context.Handle()->Id) + ".log";
    XString resolved = CKRenderUserFile((const void *)&CKRenderCurrentDiagnostics, name.CStr());
    const XText path = resolved.Empty() ? name : resolved.CStr();
    std::remove(path.CStr());
    CKRenderDiagnosticScope scope(context.Handle());
    CK_LOG("Test", message);
    CKDebugLogger::Instance().EnableOutput(false);
    std::ifstream file(path.CStr());
    const XText contents{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    file.close();
    std::remove(path.CStr());
    return contents;
}

TEST_F(RenderDiagnosticContextTest, EmptyLogPathsSelectSeparateDefaultFiles) {
    CKRenderSettingsState aSettings, bSettings;
    CKRenderDiagnosticsContext a, b;
    Configure(aSettings, a, "a", 0, 1, 1, false);
    Configure(bSettings, b, "b", 0, 1, 1, false);
    const XText first = WriteDefaultLog(a, "default-alpha");
    const XText second = WriteDefaultLog(b, "default-beta");
    EXPECT_NE(XText::NPos, first.Find("default-alpha"));
    EXPECT_EQ(XText::NPos, first.Find("default-beta"));
    EXPECT_NE(XText::NPos, second.Find("default-beta"));
    EXPECT_EQ(XText::NPos, second.Find("default-alpha"));
}
