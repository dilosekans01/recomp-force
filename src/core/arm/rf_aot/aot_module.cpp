// Copyright 2026 Samus Returns port
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Compiled with the generated code: the registry as one Module. A library built from the
// player's dump (RF_AOT_SHARED, tools/rf/recomp/build_module.py) exports it; a recompiled
// build links it in. RF_AOT_RUNTIME_SHA256 is the hash of aot_runtime.h (see aot_generated.h).

#include "aot_generated.h"

#ifndef RF_AOT_RUNTIME_SHA256
#error "RF_AOT_RUNTIME_SHA256 must be defined (the SHA-256 of aot_runtime.h)"
#endif

#if defined(RF_AOT_SHARED) && defined(_WIN32)
#define RF_AOT_EXPORT __declspec(dllexport)
#elif defined(RF_AOT_SHARED)
#define RF_AOT_EXPORT __attribute__((visibility("default")))
#else
#define RF_AOT_EXPORT
#endif

extern "C" RF_AOT_EXPORT const RfAot::Module* rf_aot_module() {
    // Filled on each call rather than initialized once: no guard variable, so the library
    // needs nothing from the C++ runtime.
    static RfAot::Module module;
    module = RfAot::Module{
        RfAot::kModuleVersion,
        static_cast<RfAot::u32>(sizeof(RfAot::Ctx)),
        RF_AOT_RUNTIME_SHA256,
        RfAot::kShards,
        RfAot::kShardCount,
        RfAot::kCodeSha256,
        RfAot::kTextBase,
        RfAot::kTextSize,
        RfAot::kPatchable,
        RfAot::kPatchableCount,
    };
    return &module;
}

#ifdef RF_AOT_SHARED
// Not part of Module, so libraries built before it still load: recomp-force looks this up when a game mod changes
// the code, and asks for a rebuild without it. (A recompiled build links code generated earlier, without spans.)
extern "C" RF_AOT_EXPORT const RfAot::RegionSpan* rf_aot_region_spans(RfAot::u32* count) {
    *count = RfAot::kRegionSpanCount;
    return RfAot::kRegionSpans;
}
#endif
