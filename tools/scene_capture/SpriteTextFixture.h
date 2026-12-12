#ifndef CKRE_SCENE_CAPTURE_SPRITETEXTFIXTURE_H
#define CKRE_SCENE_CAPTURE_SPRITETEXTFIXTURE_H

#include "ImageIO.h"

namespace SpriteTextFixture {

inline constexpr char Caption[] = "NeMo2 0123456789 CK2_3D";
inline constexpr int FontPixels = 24;
inline constexpr int Weight = 700;
inline constexpr int Threshold = 4;
inline constexpr float MinPass = 0.97f;
inline constexpr int Left = 20;
inline constexpr int BottomOffset = 72;
inline constexpr int Width = 400;
inline constexpr int Height = 48;
inline constexpr int RowBytes = Width * 4;
inline constexpr int SurfaceBytes = RowBytes * Height;

// This part of the scene has a dark background. The native font can change
// glyph advances and coverage, but the line must be present and fit the sprite.
inline bool CaptionFits(const RgbaImage &image)
{
    const int top = image.Height - BottomOffset;
    if (!image.Valid() || top < 0 || image.Width < Left + Width)
        return false;

    bool start = false, end = false;
    for (int y = 0; y < Height; ++y) {
        const uint8_t *row = image.Row(top + y) + Left * 4;
        for (int x = 0; x < Width; ++x) {
            const uint8_t *pixel = row + x * 4;
            if (pixel[0] < 192 || pixel[1] < 192 || pixel[2] < 192)
                continue;
            if (x == Width - 1 || y == Height - 1)
                return false;
            if (x < FontPixels)
                start = true;
            if (x >= Width / 2)
                end = true;
        }
    }
    return start && end;
}

} // namespace SpriteTextFixture

#endif
