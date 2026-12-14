#include "XBuffer.h"
#include "XText.h"
#include "ImageIO.h"
#include "SpriteTextFixture.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>

static int CheckSpritesTextReference(const XText &frames)
{
    using namespace SpriteTextFixture;
    RgbaImage dx8;
    XText error;
    if (!ReadPng(frames + "/oracle/sprites_text.png", dx8, error) ||
        dx8.Width != 640 || dx8.Height != 480 || !CaptionFits(dx8)) {
        std::cerr << "Missing, empty or clipped DX8 caption: " << error << '\n';
        return 1;
    }
    // The DX8 sprite uses a transparent black color key and point sampling.
    // Verify that the input is a glyph layer paired with this exact capture.
    std::ifstream input((frames + "/../inputs/sprites_text.bgra").CStr(), std::ios::binary);
    XBuffer<uint8_t> pixels(SurfaceBytes);
    if (!input.read(reinterpret_cast<char *>(pixels.Data()), SurfaceBytes) || input.peek() != EOF) {
        std::cerr << "Expected a 400x48 BGRA sprite text surface\n";
        return 1;
    }
    const int top = dx8.Height - BottomOffset;
    for (int y = 0; y < Height; ++y) {
        for (int x = 0; x < Width; ++x) {
            const auto *bgra = pixels.Data() + y * RowBytes + x * 4;
            const auto *rgb = dx8.Row(top + y) + (Left + x) * 4;
            const bool ink = bgra[3] == 255 && bgra[2] == rgb[0] && bgra[1] == rgb[1] && bgra[0] == rgb[2];
            const bool clear = !(bgra[0] | bgra[1] | bgra[2] | bgra[3]) &&
                               (rgb[0] < 192 || rgb[1] < 192 || rgb[2] < 192);
            if (!ink && !clear) {
                std::cerr << "DX8 caption input differs at " << x << ',' << y << '\n';
                return 1;
            }
        }
    }
    for (const char *platform : {"darwin", "linux", "windows"}) {
        RgbaImage native;
        if (!ReadPng(frames + "/golden/" + platform + "/sprites_text.png", native, error) ||
            native.Width != dx8.Width || native.Height != dx8.Height || !CaptionFits(native)) {
            std::cerr << platform << " invalid sprite text reference: " << error << '\n';
            return 1;
        }
        // Keep the full-frame contract and additionally catch composition
        // changes that could otherwise hide in the native font allowance.
        const CompareResult result = CompareImages(native, dx8, Threshold, nullptr, nullptr);
        if (result.PassRatio() < MinPass) {
            std::cerr << platform << " sprites_text DX8 pass ratio: " << result.PassRatio() << '\n';
            return 1;
        }
        for (int y = 0; y < dx8.Height; ++y) {
            for (int x = 0; x < dx8.Width; ++x) {
                if (x >= Left && x < Left + Width && y >= top && y < top + Height)
                    continue;
                for (int c = 0; c < 3; ++c) {
                    const int i = x * 4 + c;
                    if (std::abs(native.Row(y)[i] - dx8.Row(y)[i]) > 2) {
                        std::cerr << platform << " sprite composition differs at " << x << ',' << y << '\n';
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && XText(argv[1]) == "--sprites-text")
        return CheckSpritesTextReference(argv[2]);
    const char *path = "scene_capture_image_roundtrip.png";
    RgbaImage original, decoded;
    original.Allocate(7, 5);
    for (size_t i = 0; i < original.Pixels.Size(); ++i)
        original.Pixels[i] = static_cast<uint8_t>((i * 37) & 255);
    XText error;
    const bool roundtrip = WritePng(path, original, error) && ReadPng(path, decoded, error) &&
        original.Width == decoded.Width && original.Height == decoded.Height && original.Pixels == decoded.Pixels;
    std::remove(path);
    RgbaImage invalid;
    if (!roundtrip || WritePng(path, invalid, error) || ReadPng(path, decoded, error)) {
        std::cerr << "PNG RGBA/alpha roundtrip or invalid-input check failed: " << error << '\n';
        return 1;
    }
    return 0;
}
