#ifndef CKBUILTINSHADERIDENTITY_H
#define CKBUILTINSHADERIDENTITY_H

#include "CKRasterizerContextEnums.h"
#include "CKTypes.h"

// Identifies the fixed-function shader data consumed by CKFFPLib. Concrete
// rasterizer adapters use these values to reject stale generated artifacts.
static const CKDWORD CKFF_SHADER_ABI_VERSION = 16u;
static const CKDWORD CKFF_SHADER_INTERFACE_HASH = 0x2ee45669u;
static const CKDWORD CKFF_SHADER_SAMPLER_SLOT_COUNT = 16u;

constexpr CKDWORD CKFFHashLayout(const char *layout, CKDWORD hash)
{
    return *layout ? CKFFHashLayout(layout + 1, (hash ^ static_cast<CKBYTE>(*layout)) * 16777619u) : hash;
}

constexpr CKDWORD CKFFNativeInterfaceHash()
{
    return CKFFHashLayout(
#define CKFF_NATIVE_BLOCK(Stage, Slot, Block) "block:" #Stage ":" #Slot ":" #Block ";"
#define CKFF_NATIVE_METADATA(Stage, Slot, Count) "metadata:" #Stage ":" #Slot ":" #Count ";"
#include "CKFFNativeLayout.def"
#undef CKFF_NATIVE_BLOCK
#undef CKFF_NATIVE_METADATA
        , CKFF_SHADER_INTERFACE_HASH);
}

static constexpr CKDWORD CKFF_SHADER_NATIVE_INTERFACE_HASH = CKFFNativeInterfaceHash();

#endif
