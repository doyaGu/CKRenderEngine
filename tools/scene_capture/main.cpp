// ckre_scene_capture: reference frame and capability capture tool.
//
//   ckre_scene_capture --render-engine-dir DIR [--driver N] [--scene NAME|all]
//                      [--frames K] [--size WxH] [--out DIR] [--caps-json FILE]
//                      [--native-window-handle] [--hidden] [--verbose]
//                      [--compare REFDIR [--mask-dir DIR] [--threshold T] [--min-pass P]
//                       [--require-all]] [--list-scenes]
//   ckre_scene_capture --compare-only --out DIR --compare REFDIR [--scene NAME|all]
//
// With --scene all every scene runs in its own child process (a crashing
// engine takes down one scene, not the run; present_* scenes need a fresh
// CK2_3D.ini per process). Exit codes: 0 ok, 1 usage, 2 boot failure,
// 3 scene failure, 4 capture/image failure, 5 pixel comparison failure.

#include "XBuffer.h"
#include "XText.h"
#include "XPathText.h"
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <filesystem>
#include <system_error>


#include <SDL3/SDL.h>
#include "CaptureApp.h"
#include "ImageIO.h"
#include "SceneRegistry.h"

namespace {

enum ExitCode {
    EXIT_OK = 0,
    EXIT_USAGE = 1,
    EXIT_BOOT = 2,
    EXIT_SCENE = 3,
    EXIT_CAPTURE = 4,
    EXIT_COMPARE = 5,
    EXIT_CANCELLED = 130,
};

struct Args {
    CaptureOptions Capture;
    XText Scene = "all";
    XText OutDir = ".";
    XText CapsJson;
    XText CompareDir;
    XText MaskDir;
    XText PixelPairs;
    int Threshold = -1;       // -1 = per-scene suggestion
    float MinPass = -1.0f;    // -1 = per-scene suggestion
    bool RequireAll = false;
    bool CompareOnly = false;
    bool ListScenes = false;
    XBuffer<XText> Skip; // scenes excluded from --scene all
    bool Single = false;      // internal: run the scene in this process
    bool Help = false;
    bool DriverSpecified = false;
    bool ProfileWarmupSpecified = false;
    XBuffer<XText> Raw; // original argv for child processes
};

void PrintUsage()
{
    printf("usage: ckre_scene_capture --render-engine-dir DIR [options]\n"
           "       ckre_scene_capture --compare-only --out DIR --compare REFDIR [options]\n"
           "  --render-engine-dir DIR   directory holding CK2_3D.dll and its rasterizer DLLs\n"
           "  --driver N                render driver index (default 0)\n"
           "  --rasterizer NAME         stable provider: sdlgpu, opengl, webgpu or null; excludes --driver\n"
           "  --hold-ms N               keep the presented frame visible for desktop inspection\n"
           "  --scene NAME|all          scene to render (default all; see --list-scenes)\n"
           "  --frames K                frames rendered before the capture (default 1)\n"
           "  --frame-delay-ms N        delay between frames, 0..1000 ms (default 0; not profiling)\n"
           "  --capture-frames A,B      also write <scene>.frame-N.png at these one-based frames\n"
           "  --export-sprite-text      save the native sprites_text surface to <out>/sprites_text.bgra\n"
           "  --sprite-text-input FILE  replay a 400x48 BGRA surface from frame 2 of sprites_text\n"
           "  --size WxH                render size (default 640x480)\n"
           "  --out DIR                 output directory for <scene>.png (default .)\n"
           "  --caps-json FILE          write the driver's Vx3DCapsDesc / Vx2DCapsDesc as JSON\n"
           "  --profile-json FILE       record render CPU wall time and public rasterizer counters\n"
           "                            requests CK_FRAMERATE_FREE to disable vblank synchronization\n"
           "                            with --scene all, writes FILE-stem.<scene>.FILE-extension\n"
           "  --profile-warmup N        omit N initial frames from profile statistics (default 1)\n"
           "  --profile-interactive-start  wait for Enter in the foreground window before profiling\n"
           "                            Escape or window close cancels the run (exit 130)\n"
           "  --native-window-handle    hand the Win32 HWND to the engine (original Virtools DLLs)\n"
           "  --hidden                  create a hidden window\n"
           "  --cube-mip-trilinear      replay the trilinear final phase of the frozen cube_mip_dynamic frames\n"
           "  --no-present-last         do not present the last frame before reading it back\n"
           "  --settings-ini FILE       CK2_3D.ini to load instead of the engine's own (our engine only)\n"
           "  --compare REFDIR          compare captured PNGs with REFDIR/<scene>.png\n"
           "  --compare-only            compare existing --out PNGs; requires every reference\n"
           "  --pixel-pairs FILE        exact per-frame RGBA alternatives for internal comparisons\n"
           "  --mask-dir DIR            optional DIR/<capture>.mask.png or DIR/<scene>.mask.png\n"
           "                            (non-zero red = ignored)\n"
           "  --threshold T             per-channel tolerance 0..255 (default per scene)\n"
           "  --min-pass P              required passing pixel ratio (0,1] (default per scene)\n"
           "  --require-all             a missing reference image is a failure\n"
           "  --skip A,B                scenes to leave out of --scene all (known engine limitations)\n"
           "  --list-scenes             print the scene table and exit\n"
           "  --verbose\n");
}

bool ParseArgs(int argc, char **argv, Args &args)
{
    for (int i = 0; i < argc; ++i)
        args.Raw.PushBack(argv[i]);
    for (int i = 1; i < argc; ++i) {
        const XText a = argv[i];
        auto value = [&](XText &out) -> bool {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing value for %s\n", a.CStr());
                return false;
            }
            out = argv[++i];
            return true;
        };
        XText v;
        if (a == "--render-engine-dir") { if (!value(args.Capture.RenderEngineDir)) return false; }
        else if (a == "--driver") { if (!value(v)) return false; args.Capture.Driver = atoi(v.CStr()); args.DriverSpecified = true; }
        else if (a == "--rasterizer") {
            if (!value(args.Capture.Rasterizer)) return false;
            if (args.Capture.Rasterizer != "sdlgpu" && args.Capture.Rasterizer != "opengl" && args.Capture.Rasterizer != "webgpu" && args.Capture.Rasterizer != "null") return false;
        }
        else if (a == "--hold-ms") {
            if (!value(v)) return false;
            char *end = NULL;
            const long duration = strtol(v.CStr(), &end, 10);
            if (v.IsEmpty() || *end || duration < 0 || duration > 600000) return false;
            args.Capture.HoldMilliseconds = (int)duration;
        }
        else if (a == "--scene") { if (!value(args.Scene)) return false; }
        else if (a == "--frames") { if (!value(v)) return false; args.Capture.Frames = atoi(v.CStr()); }
        else if (a == "--frame-delay-ms") {
            if (!value(v)) return false;
            char *end = NULL;
            errno = 0;
            const long delay = strtol(v.CStr(), &end, 10);
            if (v.IsEmpty() || *end || errno == ERANGE || delay < 0 || delay > 1000) return false;
            args.Capture.FrameDelayMilliseconds = (int)delay;
        }
        else if (a == "--capture-frames") {
            if (!value(v) || v.IsEmpty()) return false;
            const char *next = v.CStr();
            while (*next) {
                char *end = NULL;
                errno = 0;
                const long frame = strtol(next, &end, 10);
                if (end == next || errno == ERANGE || frame < 1 || frame > 1000000 || (*end && *end != ',')) return false;
                args.Capture.CaptureFrames.PushBack((int)frame);
                if (!*end) break;
                next = end + 1;
                if (!*next) return false;
            }
        }
        else if (a == "--size") {
            if (!value(v)) return false;
            if (sscanf(v.CStr(), "%dx%d", &args.Capture.Width, &args.Capture.Height) != 2 ||
                args.Capture.Width <= 0 || args.Capture.Height <= 0) {
                fprintf(stderr, "bad --size %s\n", v.CStr());
                return false;
            }
        }
        else if (a == "--cube-mip-trilinear") args.Capture.CubeMipTrilinear = true;
        else if (a == "--export-sprite-text") args.Capture.ExportSpriteText = true;
        else if (a == "--sprite-text-input") {
            if (!value(args.Capture.SpriteTextInput) || args.Capture.SpriteTextInput.IsEmpty()) return false;
        }
        else if (a == "--out") { if (!value(args.OutDir)) return false; }
        else if (a == "--caps-json") { if (!value(args.CapsJson)) return false; }
        else if (a == "--profile-json") {
            if (!value(args.Capture.ProfileJson) || args.Capture.ProfileJson.IsEmpty()) return false;
        }
        else if (a == "--profile-warmup") {
            if (!value(v)) return false;
            char *end = NULL;
            errno = 0;
            const long count = strtol(v.CStr(), &end, 10);
            if (v.IsEmpty() || *end || errno == ERANGE || count < 0 || count >= 1000000) {
                fprintf(stderr, "--profile-warmup must be an integer from 0 to 999999\n");
                return false;
            }
            args.Capture.ProfileWarmup = (int)count;
            args.ProfileWarmupSpecified = true;
        }
        else if (a == "--profile-interactive-start") args.Capture.ProfileInteractiveStart = true;
        else if (a == "--native-window-handle") args.Capture.NativeWindowHandle = true;
        else if (a == "--hidden") args.Capture.HiddenWindow = true;
        else if (a == "--no-present-last") args.Capture.PresentLastFrame = false;
        else if (a == "--settings-ini") { if (!value(args.Capture.SettingsIni)) return false; }
        else if (a == "--compare") { if (!value(args.CompareDir)) return false; }
        else if (a == "--compare-only") args.CompareOnly = true;
        else if (a == "--pixel-pairs") { if (!value(args.PixelPairs)) return false; }
        else if (a == "--mask-dir") { if (!value(args.MaskDir)) return false; }
        else if (a == "--threshold") {
            if (!value(v)) return false;
            char *end = NULL;
            errno = 0;
            const long threshold = strtol(v.CStr(), &end, 10);
            if (v.IsEmpty() || *end || errno == ERANGE || threshold < 0 || threshold > 255) {
                fprintf(stderr, "--threshold must be an integer from 0 to 255\n");
                return false;
            }
            args.Threshold = (int)threshold;
        }
        else if (a == "--min-pass") {
            if (!value(v)) return false;
            char *end = NULL;
            errno = 0;
            const float minPass = strtof(v.CStr(), &end);
            if (v.IsEmpty() || *end || errno == ERANGE || !(minPass > 0.0 && minPass <= 1.0)) {
                fprintf(stderr, "--min-pass must be greater than zero and at most one\n");
                return false;
            }
            args.MinPass = minPass;
        }
        else if (a == "--require-all") args.RequireAll = true;
        else if (a == "--skip") {
            if (!value(v)) return false;
            size_t start = 0;
            while (start <= v.Size()) {
                size_t comma = v.Find(',', start);
                if (comma == XText::NPos) comma = v.Size();
                if (comma > start) args.Skip.PushBack(v.Substring(start, comma - start));
                start = comma + 1;
            }
        }
        else if (a == "--list-scenes") args.ListScenes = true;
        else if (a == "--verbose") args.Capture.Verbose = true;
        else if (a == "--single") args.Single = true;
        else if (a == "--help" || a == "-h") args.Help = true;
        else {
            fprintf(stderr, "unknown option %s\n", a.CStr());
            return false;
        }
    }
    if (args.Capture.ExportSpriteText || !args.Capture.SpriteTextInput.IsEmpty()) {
        if (args.Scene != "sprites_text" || args.CompareOnly || args.ListScenes ||
            (args.Capture.ExportSpriteText && !args.Capture.SpriteTextInput.IsEmpty())) {
            fprintf(stderr, "choose one surface transfer option with --scene sprites_text when rendering\n");
            return false;
        }
        if (!args.Capture.SpriteTextInput.IsEmpty()) {
            if (args.Capture.Frames < 2) {
                fprintf(stderr, "--sprite-text-input requires at least two frames\n");
                return false;
            }
            for (int frame : args.Capture.CaptureFrames) {
                if (frame == 1) {
                    fprintf(stderr, "frame 1 precedes --sprite-text-input replay\n");
                    return false;
                }
            }
        }
    }
    if (args.DriverSpecified && !args.Capture.Rasterizer.IsEmpty()) {
        fprintf(stderr, "--driver and --rasterizer are mutually exclusive\n");
        return false;
    }
    for (int frame : args.Capture.CaptureFrames) {
        if (frame > args.Capture.Frames || !args.Capture.PresentLastFrame) {
            fprintf(stderr, "--capture-frames requires presented frames within --frames\n");
            return false;
        }
    }
    args.Capture.CaptureFrameDirectory = args.OutDir;
    if (args.Capture.HoldMilliseconds && (args.Capture.HiddenWindow || !args.Capture.PresentLastFrame)) {
        fprintf(stderr, "--hold-ms requires a visible, presented window\n");
        return false;
    }
    if (args.ProfileWarmupSpecified && args.Capture.ProfileJson.IsEmpty()) {
        fprintf(stderr, "--profile-warmup requires --profile-json\n");
        return false;
    }
    if (args.Capture.ProfileInteractiveStart && args.Capture.ProfileJson.IsEmpty()) {
        fprintf(stderr, "--profile-interactive-start requires --profile-json\n");
        return false;
    }
    if (!args.Capture.ProfileJson.IsEmpty()) {
        if (args.Capture.FrameDelayMilliseconds) {
            fprintf(stderr, "--frame-delay-ms cannot be combined with profiling\n");
            return false;
        }
        if (args.Capture.HiddenWindow || !args.Capture.PresentLastFrame) {
            fprintf(stderr, "--profile-json requires a visible window presented on every frame\n");
            return false;
        }
        if (args.Capture.Frames <= args.Capture.ProfileWarmup || args.Capture.Frames > 1000000) {
            fprintf(stderr, "--profile-json requires --frames greater than --profile-warmup, up to 1000000 frames\n");
            return false;
        }
    }
    if (args.CompareOnly) {
        if (args.CompareDir.IsEmpty() || args.Single || !args.CapsJson.IsEmpty() ||
            !args.Capture.ProfileJson.IsEmpty() || !args.Skip.IsEmpty()) {
            fprintf(stderr, "--compare-only requires --compare and cannot render, profile or exclude scenes\n");
            return false;
        }
        args.RequireAll = true;
    }
    return true;
}

XText JoinPath(const XText &dir, const XText &file)
{
    if (dir.IsEmpty() || dir == ".")
        return file;
    const char last = dir[dir.Size() - 1];
    return (last == '/' || last == '\\') ? dir + file : dir + "/" + file;
}

bool FileExists(const XText &path)
{
    FILE *f = fopen(path.CStr(), "rb");
    if (!f)
        return false;
    fclose(f);
    return true;
}

bool WriteTextFile(const XText &path, const char *text)
{
    FILE *f = fopen(path.CStr(), "wb");
    if (!f)
        return false;
    fputs(text, f);
    fclose(f);
    return true;
}

// Runs one scene in this process. Returns an ExitCode.
int RunSingle(const Args &args, const SceneDef &scene)
{
    CaptureApp app;
    if (!app.Boot(args.Capture))
        return EXIT_BOOT;
    if (!args.CapsJson.IsEmpty() && !app.WriteCapsJson(args.CapsJson))
        return EXIT_BOOT;
    printf("[%s] engine=%s driver=%s\n", scene.Name, app.RenderEngineDll().CStr(), app.DriverName().CStr());
    RgbaImage image;
    if (!app.CaptureScene(scene, image)) {
        if (app.Cancelled()) return EXIT_CANCELLED;
        return app.Error().Find("failed to build") != XText::NPos ? EXIT_SCENE : EXIT_CAPTURE;
    }
    XText error;
    const XText outPath = JoinPath(args.OutDir, XText(scene.Name) + ".png");
    if (!WritePng(outPath, image, error)) {
        fprintf(stderr, "cannot write %s: %s\n", outPath.CStr(), error.CStr());
        return EXIT_CAPTURE;
    }
    printf("[%s] wrote %s (%dx%d)\n", scene.Name, outPath.CStr(), image.Width, image.Height);
    fflush(stdout);
    app.HoldVisibleFrame();
    app.Shutdown();
    return EXIT_OK;
}

// Only the caps JSON: boot, write, exit.
int RunCapsOnly(const Args &args)
{
    CaptureApp app;
    if (!app.Boot(args.Capture))
        return EXIT_BOOT;
    if (!app.WriteCapsJson(args.CapsJson))
        return EXIT_BOOT;
    printf("wrote %s (engine=%s driver=%s)\n", args.CapsJson.CStr(), app.RenderEngineDll().CStr(), app.DriverName().CStr());
    return EXIT_OK;
}

int RunChild(const Args &args, const SceneDef &scene, const XText &settingsIni)
{
    XBuffer<XText> argsOut;
    argsOut.PushBack(args.Raw[0]);
    // Forward everything except --scene / --caps-json / --compare options,
    // which the parent handles.
    for (size_t i = 1; i < args.Raw.Size(); ++i) {
        const XText &a = args.Raw[i];
        if (a == "--scene" || a == "--caps-json" || a == "--profile-json" || a == "--compare" || a == "--pixel-pairs" || a == "--mask-dir" ||
            a == "--threshold" || a == "--min-pass" || a == "--settings-ini") {
            ++i;
            continue;
        }
        if (a == "--require-all" || a == "--list-scenes" || a == "--single")
            continue;
        argsOut.PushBack(a);
    }
    argsOut.PushBack("--single");
    argsOut.PushBack("--scene");
    argsOut.PushBack(scene.Name);
    if (!args.Capture.ProfileJson.IsEmpty()) {
        std::filesystem::path profile = args.Capture.ProfileJson.CStr();
        if (args.Scene == "all") {
            const XText extension = profile.has_extension() ? XPathText(profile.extension()) : ".json";
            profile = profile.parent_path() / (XPathText(profile.stem()) + "." + scene.Name + extension).CStr();
        }
        argsOut.PushBack("--profile-json");
        argsOut.PushBack(XPathText(profile));
    }
    if (!settingsIni.IsEmpty()) {
        argsOut.PushBack("--settings-ini");
        argsOut.PushBack(settingsIni);
    }
    XBuffer<const char *> argv;
    for (const XText &s : argsOut)
        argv.PushBack(s.CStr());
    argv.PushBack(NULL);

    SDL_Process *process = SDL_CreateProcess(argv.Data(), false);
    if (!process) {
        fprintf(stderr, "[%s] cannot start child process: %s\n", scene.Name, SDL_GetError());
        return EXIT_CAPTURE;
    }
    int exitCode = EXIT_CAPTURE;
    if (!SDL_WaitProcess(process, true, &exitCode))
        exitCode = EXIT_CAPTURE;
    SDL_DestroyProcess(process);
    if (exitCode != EXIT_OK && exitCode != EXIT_CANCELLED)
        fprintf(stderr, "[%s] child exited with code %d\n", scene.Name, exitCode);
    // Windows exception statuses have the sign bit set. Keep them from
    // disappearing when the parent selects the largest scene exit code.
    return exitCode < EXIT_OK ? EXIT_SCENE : exitCode;
}

struct CompareSummary {
    int Compared = 0;
    int Passed = 0;
    int Missing = 0;
    int Failed = 0;
    int ImageErrors = 0;
};

// Software rasterizers can round a reflection to opposite sides of a texel
// boundary. Accept only a recorded, directional pair. Never skip a pixel.
unsigned PixelRgba(const uint8_t *pixel)
{
    return (unsigned(pixel[0]) << 24) | (unsigned(pixel[1]) << 16) | (unsigned(pixel[2]) << 8) | pixel[3];
}

bool ApplyPixelPairs(const Args &args, const XText &label, const RgbaImage &captured, RgbaImage &reference)
{
    FILE *file = fopen(args.PixelPairs.CStr(), "r");
    if (!file)
        return false;
    char name[128];
    int x, y, count = 0;
    unsigned before, after;
    int fields;
    while ((fields = fscanf(file, "%127s %d %d %x %x", name, &x, &y, &before, &after)) == 5) {
        if (label != name)
            continue;
        if (x < 0 || x >= reference.Width || y < 0 || y >= reference.Height)
            break;
        uint8_t *original = reference.Row(y) + 4 * x;
        const uint8_t *actual = captured.Row(y) + 4 * x;
        if (PixelRgba(original) == before && PixelRgba(actual) == after) {
            memcpy(original, actual, 4);
            ++count;
        }
    }
    const bool valid = fields == EOF && !ferror(file);
    fclose(file);
    if (count)
        printf("[%s] exact software pixel pairs: %d\n", label.CStr(), count);
    return valid;
}

void CompareSceneImage(const Args &args, const SceneDef &scene, CompareSummary &summary, const XText &suffix)
{
    const XText label = XText(scene.Name) + suffix;
    const XText capturedPath = JoinPath(args.OutDir, label + ".png");
    const XText referencePath = JoinPath(args.CompareDir, label + ".png");
    if (!FileExists(referencePath)) {
        ++summary.Missing;
        printf("[%s] no reference image (%s)%s\n", label.CStr(), referencePath.CStr(),
               args.RequireAll ? " FAIL" : " skipped");
        if (args.RequireAll) {
            ++summary.Failed;
            ++summary.ImageErrors;
        }
        return;
    }
    RgbaImage captured, reference, mask;
    XText error;
    if (!ReadPng(capturedPath, captured, error)) {
        printf("[%s] cannot read %s: %s FAIL\n", label.CStr(), capturedPath.CStr(), error.CStr());
        ++summary.Failed;
        ++summary.ImageErrors;
        return;
    }
    if (!ReadPng(referencePath, reference, error)) {
        printf("[%s] cannot read %s: %s FAIL\n", label.CStr(), referencePath.CStr(), error.CStr());
        ++summary.Failed;
        ++summary.ImageErrors;
        return;
    }
    if (!args.PixelPairs.IsEmpty() && captured.Width == reference.Width && captured.Height == reference.Height &&
        !ApplyPixelPairs(args, suffix.IsEmpty() ? label + ".frame-" + XNumberText(args.Capture.Frames) : label,
                         captured, reference)) {
        printf("[%s] invalid pixel pairs file %s FAIL\n", label.CStr(), args.PixelPairs.CStr());
        ++summary.Failed;
        ++summary.ImageErrors;
        return;
    }
    const RgbaImage *maskPtr = NULL;
    if (!args.MaskDir.IsEmpty()) {
        XText maskPath = JoinPath(args.MaskDir, label + ".mask.png");
        if (label != scene.Name && !FileExists(maskPath))
            maskPath = JoinPath(args.MaskDir, XText(scene.Name) + ".mask.png");
        if (FileExists(maskPath) && ReadPng(maskPath, mask, error))
            maskPtr = &mask;
    }
    const int threshold = args.Threshold >= 0 ? args.Threshold : scene.Threshold;
    const float minPass = args.MinPass >= 0.0f ? args.MinPass : scene.MinPass;
    RgbaImage diff;
    const CompareResult result = CompareImages(captured, reference, threshold, maskPtr, &diff);
    ++summary.Compared;
    if (result.SizeMismatch) {
        printf("[%s] size mismatch %dx%d vs %dx%d FAIL\n", label.CStr(), captured.Width, captured.Height,
               reference.Width, reference.Height);
        ++summary.Failed;
        ++summary.ImageErrors;
        return;
    }
    const XText diffPath = JoinPath(args.OutDir, label + ".diff.png");
    WritePng(diffPath, diff, error);
    const bool pass = result.PassRatio() >= minPass;
    printf("[%s] pass %.6f%% (threshold %d, min %.2f%%, max diff %d, failed pixels %lld, masked %lld) %s\n", label.CStr(),
           result.PassRatio() * 100.0, threshold, minPass * 100.0f, result.MaxChannelDiff,
           result.ComparedPixels - result.PassingPixels, result.MaskedPixels, pass ? "OK" : "FAIL");
    if (pass)
        ++summary.Passed;
    else
        ++summary.Failed;
}

void CompareScene(const Args &args, const SceneDef &scene, CompareSummary &summary)
{
    CompareSceneImage(args, scene, summary, "");
    for (int frame : args.Capture.CaptureFrames)
        CompareSceneImage(args, scene, summary, ".frame-" + XNumberText(frame));
}

} // namespace

int main(int argc, char **argv)
{
    Args args;
    if (!ParseArgs(argc, argv, args)) {
        PrintUsage();
        return EXIT_USAGE;
    }
    if (args.Help) {
        PrintUsage();
        return EXIT_OK;
    }
    if (args.ListScenes) {
        for (int i = 0; i < GetSceneCount(); ++i) {
            const SceneDef &s = GetScene(i);
            printf("%-24s oracle=%s threshold=%d min-pass=%.2f  %s\n", s.Name, s.HasOracle ? "yes" : "no ",
                   s.Threshold, s.MinPass, s.Description);
        }
        return EXIT_OK;
    }
    if (!args.CompareOnly && args.Capture.RenderEngineDir.IsEmpty()) {
        fprintf(stderr, "--render-engine-dir is required\n");
        PrintUsage();
        return EXIT_USAGE;
    }
    {
        // Captures, diff images and per-scene ini overrides all land in --out.
        std::error_code ec;
        std::filesystem::create_directories(args.OutDir.CStr(), ec);
    }
    if (!args.Capture.ProfileJson.IsEmpty()) {
        const auto directory = std::filesystem::path(args.Capture.ProfileJson.CStr()).parent_path();
        if (!directory.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(directory, ec);
            if (ec) {
                fprintf(stderr, "cannot create profile directory %s: %s\n", XPathText(directory).CStr(), XErrorText(ec).CStr());
                return EXIT_CAPTURE;
            }
        }
    }

    XBuffer<const SceneDef *> scenes;
    if (args.Scene == "all") {
        for (int i = 0; i < GetSceneCount(); ++i) {
            const SceneDef &scene = GetScene(i);
            bool skipped = false;
            for (const XText &name : args.Skip)
                if (name == scene.Name)
                    skipped = true;
            if (skipped)
                printf("[%s] skipped (--skip)\n", scene.Name);
            else
                scenes.PushBack(&scene);
        }
    } else {
        const SceneDef *scene = FindScene(args.Scene.CStr());
        if (!scene) {
            fprintf(stderr, "unknown scene '%s' (see --list-scenes)\n", args.Scene.CStr());
            return EXIT_USAGE;
        }
        scenes.PushBack(scene);
    }

    if (args.Single) {
        if (scenes.Size() != 1) {
            fprintf(stderr, "--single needs exactly one scene\n");
            return EXIT_USAGE;
        }
        return RunSingle(args, *scenes[0]);
    }

    int worst = EXIT_OK;
    if (!args.CapsJson.IsEmpty()) {
        const int rc = RunCapsOnly(args);
        if (rc != EXIT_OK)
            return rc;
    }

    // One child process per scene.
    if (!SDL_Init(0)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return EXIT_BOOT;
    }
    XBuffer<int> results(scenes.Size(), EXIT_OK);
    for (size_t i = 0; i < scenes.Size(); ++i) {
        if (args.CompareOnly)
            continue;
        const SceneDef &scene = *scenes[i];
        XText settingsIni;
        if (scene.IniOverrides) {
            settingsIni = JoinPath(args.OutDir, XText(scene.Name) + ".CK2_3D.ini");
            if (!WriteTextFile(settingsIni, scene.IniOverrides)) {
                fprintf(stderr, "[%s] cannot write %s\n", scene.Name, settingsIni.CStr());
                results[i] = EXIT_CAPTURE;
                if (results[i] > worst)
                    worst = results[i];
                continue;
            }
        }
        results[i] = RunChild(args, scene, settingsIni);
        if (results[i] == EXIT_CANCELLED) {
            SDL_Quit();
            return EXIT_CANCELLED;
        }
        if (results[i] > worst)
            worst = results[i];
    }
    SDL_Quit();

    if (!args.CompareDir.IsEmpty()) {
        CompareSummary summary;
        for (size_t i = 0; i < scenes.Size(); ++i) {
            if (results[i] != EXIT_OK) {
                printf("[%s] not captured (exit %d) FAIL\n", scenes[i]->Name, results[i]);
                ++summary.Failed;
                continue;
            }
            CompareScene(args, *scenes[i], summary);
        }
        printf("compare: %d compared, %d passed, %d failed, %d without reference\n", summary.Compared,
               summary.Passed, summary.Failed, summary.Missing);
        if (summary.ImageErrors > 0 || summary.Compared == 0)
            return EXIT_CAPTURE;
        if (summary.Failed > 0)
            return EXIT_COMPARE;
    }
    return worst;
}
