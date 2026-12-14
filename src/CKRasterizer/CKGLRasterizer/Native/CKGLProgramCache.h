#ifndef CKGLPROGRAMCACHE_H
#define CKGLPROGRAMCACHE_H

#include "XArray.h"

#include <SDL3/SDL.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Program binaries are driver-local. A different byte order, old cache
// version or mismatched source hash must miss before calling the driver.
namespace CKGLProgramCache {
constexpr size_t MaxBytes = 64 * 1024 * 1024;

struct Header {
    uint64_t Key;
    uint32_t Version;
    uint32_t Format;
    uint32_t Length;
    uint32_t Checksum;
};

static_assert(sizeof(Header) == 24, "Unexpected program cache header padding");
constexpr uint32_t Version = 0x43474c01;

inline uint32_t Checksum(const Header &header, const unsigned char *payload)
{
    const auto crc = SDL_crc32(0, &header, offsetof(Header, Checksum));
    return SDL_crc32(crc, payload, header.Length);
}

inline void Seal(XArray<unsigned char> &data, uint64_t key, uint32_t format)
{
    Header header{key, Version, format, uint32_t(data.Size() - sizeof(Header)), 0};
    header.Checksum = Checksum(header, data.Begin() + sizeof(Header));
    std::memcpy(data.Begin(), &header, sizeof(header));
}

inline bool Validate(const XArray<unsigned char> &data, uint64_t key, Header &header)
{
    if (data.Size() <= sizeof(Header) || data.Size() > sizeof(Header) + MaxBytes)
        return false;
    std::memcpy(&header, data.Begin(), sizeof(header));
    return header.Version == Version && header.Key == key &&
           header.Length == data.Size() - sizeof(Header) &&
           header.Checksum == Checksum(header, data.Begin() + sizeof(Header));
}
}

#endif // CKGLPROGRAMCACHE_H
