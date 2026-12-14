#ifndef CKFF_TEXTUREDATA_H
#define CKFF_TEXTUREDATA_H

#include "VxMath.h"
#include "XArray.h"

// Decodes DXT1-5 to tightly packed BGRA8. DXT2/4 premultiplied colors are
// converted to straight alpha for the existing shader and blending paths.
// The public descriptor remains compressed; auto-mipped textures use filterable storage.
bool CKFFDecodeDXT(const VxImageDescEx &image, XArray<unsigned char> &pixels);

void CKFFUnpackBump(const VxImageDescEx &data, ptrdiff_t sourcePitch, XArray<XBYTE> &pixels);

// DX8 reduces each uploaded cube face separately. VxGenerateMipMap truncates
// the byte-channel averages at every level (a black/white check becomes 127).
// The caller supplies a tightly packed power-of-two BGRA8 or RGBA8 face.
template <class Upload>
bool CKFFGenerateCubeMips(XArray<XBYTE> &base, int size, int levels, Upload upload)
{
    VxImageDescEx src;
    VxPixelFormat2ImageDesc(_32_ARGB8888, src);
    src.Image = base.Begin();
    XArray<XBYTE> storage[2];
    for (int mip = 1; mip < levels; ++mip) {
        src.Width = src.Height = size;
        src.BytesPerLine = size * 4;
        XArray<XBYTE> &next = storage[mip & 1];
        size /= 2;
        next.Resize(size * size * 4);
        VxGenerateMipMap(src, next.Begin());
        if (!upload(mip, size, next))
            return false;
        src.Image = next.Begin();
    }
    return true;
}

#endif
