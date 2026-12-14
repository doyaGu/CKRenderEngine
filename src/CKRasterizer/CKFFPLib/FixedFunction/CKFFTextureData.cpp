#include "CKFFTextureData.h"
#include <algorithm>
#include <cstdint>
#include <cstring>

bool CKFFDecodeDXT(const VxImageDescEx &image, XArray<unsigned char> &pixels)
{
    const auto format = VxImageDesc2PixelFormat(image);
    if (!image.Image || image.Width <= 0 || image.Height <= 0 ||
        (format != _DXT1 && format != _DXT2 && format != _DXT3 && format != _DXT4 && format != _DXT5))
        return false;
    const bool explicitAlpha = format == _DXT2 || format == _DXT3;
    const bool interpolatedAlpha = format == _DXT4 || format == _DXT5;
    const bool premultiplied = format == _DXT2 || format == _DXT4;
    const unsigned width = image.Width, height = image.Height, blockBytes = format == _DXT1 ? 8 : 16;
    const uint64_t blocksX = (uint64_t(width) + 3) / 4, blocksY = (uint64_t(height) + 3) / 4;
    const uint64_t sourceSize = blocksX * blocksY * blockBytes, size = uint64_t(width) * height * 4;
    if (size > 0x7fffffffu || sourceSize > UINT32_MAX ||
        (image.TotalImageSize > 0 && uint64_t(image.TotalImageSize) < sourceSize))
        return false;
    pixels.Resize((int)size);
    const auto word = [](const unsigned char *p) { return unsigned(p[0]) | (unsigned(p[1]) << 8); };
    for (unsigned by = 0; by < blocksY; ++by)
        for (unsigned bx = 0; bx < blocksX; ++bx) {
            const auto *block = image.Image + (size_t(by) * size_t(blocksX) + bx) * blockBytes;
            const auto *colors = block + (format == _DXT1 ? 0 : 8);
            const unsigned c0 = word(colors), c1 = word(colors + 2);
            unsigned char palette[4][4] = {};
            for (unsigned i = 0; i < 2; ++i) {
                const unsigned value = i ? c1 : c0;
                const unsigned b = value & 31, g = (value >> 5) & 63, r = value >> 11;
                palette[i][0] = (b << 3) | (b >> 2);
                palette[i][1] = (g << 2) | (g >> 4);
                palette[i][2] = (r << 3) | (r >> 2);
                palette[i][3] = 255;
            }
            const bool transparent = format == _DXT1 && c0 <= c1;
            for (unsigned c = 0; c < 3; ++c) {
                palette[2][c] = transparent ? (palette[0][c] + palette[1][c]) / 2
                                            : (2 * palette[0][c] + palette[1][c]) / 3;
                palette[3][c] = transparent ? 0 : (palette[0][c] + 2 * palette[1][c]) / 3;
            }
            palette[2][3] = 255;
            palette[3][3] = transparent ? 0 : 255;
            unsigned alpha[8] = {block[0], block[1]};
            uint64_t alphaIndices = 0;
            if (interpolatedAlpha) {
                const unsigned count = alpha[0] > alpha[1] ? 7 : 5;
                for (unsigned i = 1; i < count; ++i)
                    alpha[i + 1] = ((count - i) * alpha[0] + i * alpha[1]) / count;
                if (count == 5) {
                    alpha[6] = 0;
                    alpha[7] = 255;
                }
                for (unsigned i = 0; i < 6; ++i)
                    alphaIndices |= uint64_t(block[2 + i]) << (i * 8);
            }
            for (unsigned y = 0; y < 4 && by * 4 + y < height; ++y)
                for (unsigned x = 0; x < 4 && bx * 4 + x < width; ++x) {
                    const unsigned index = y * 4 + x;
                    const auto *color = palette[(colors[4 + y] >> (x * 2)) & 3];
                    unsigned char *dest = pixels.Begin() + (size_t(by * 4 + y) * width + bx * 4 + x) * 4;
                    for (unsigned c = 0; c < 4; ++c)
                        dest[c] = color[c];
                    if (explicitAlpha)
                        dest[3] = ((block[index / 2] >> ((index & 1) * 4)) & 15) * 17;
                    if (interpolatedAlpha)
                        dest[3] = (unsigned char)alpha[(alphaIndices >> (index * 3)) & 7];
                    if (premultiplied) {
                        const unsigned a = dest[3];
                        for (unsigned c = 0; c < 3; ++c) {
                            const unsigned straight = a ? (unsigned(dest[c]) * 255u + a / 2u) / a : 0u;
                            dest[c] = (unsigned char)(straight > 255u ? 255u : straight);
                        }
                    }
                }
        }
    return true;
}

void CKFFUnpackBump(const VxImageDescEx &data, ptrdiff_t sourcePitch, XArray<XBYTE> &pixels)
{
    const unsigned w = data.Width, h = data.Height, rowBytes = w * 4;
    pixels.Resize(rowBytes * h);
    const auto sourceFormat = VxImageDesc2PixelFormat(data);
    const unsigned sourceBytes = sourceFormat == _16_L6V5U5 ? 2 : 4;
    for (unsigned row = 0; row < h; ++row)
        for (unsigned col = 0; col < w; ++col) {
            XDWORD packed = 0;
            memcpy(&packed, data.Image + ptrdiff_t(row) * sourcePitch + col * sourceBytes, sourceBytes);
            int u, v, l, scale;
            if (sourceBytes == 2) {
                u = int(packed & 31);
                v = int((packed >> 5) & 31);
                if (u & 16)
                    u -= 32;
                if (v & 16)
                    v -= 32;
                l = int((packed >> 10) & 63) * 255 / 63;
                scale = 15;
            } else {
                u = int(static_cast<signed char>(packed));
                v = int(static_cast<signed char>(packed >> 8));
                l = (packed >> 16) & 255;
                scale = 127;
            }
            XBYTE *dst = pixels.Begin() + row * rowBytes + col * 4;
            dst[0] = XBYTE(std::clamp(int((float(u) / scale * 0.5f + 0.5f) * 255 + 0.5f), 0, 255));
            dst[1] = XBYTE(std::clamp(int((float(v) / scale * 0.5f + 0.5f) * 255 + 0.5f), 0, 255));
            dst[2] = XBYTE(l);
            dst[3] = 255;
        }
}
