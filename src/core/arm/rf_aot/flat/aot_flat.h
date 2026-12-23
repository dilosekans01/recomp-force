// Copyright 2026 Samus Returns port
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// What the Nintendo Switch's recompiled code uses instead of some of aot_runtime.h's helpers (generate.py FLAT,
// build_module.py --target switch-arm64). The program keeps the 3DS's memory in one block there (native/runtime/dispatch.cpp:
// every page's pointer is the block plus the page's address), so an access goes straight to it, without the page table and
// its two checks; and it sets FPCR's default-NaN bit with the guest's, so no result is looked at for a NaN. Same results,
// and the same Ctx: a library made so and one made for Android both run in the Switch's program (2026-12-22: Federation
// Force's own code took 14.5 ms of a frame on the Switch's processor in its heaviest mission).

#pragma once

#include "aot_runtime.h"

namespace RfAot {

template <typename T>
RF_AOT_INLINE T LoadFlat(const u8* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}
template <typename T>
RF_AOT_INLINE void StoreFlat(u8* p, T v) {
    std::memcpy(p, &v, sizeof(T));
}
RF_AOT_INLINE u8 R8F(const u8* mem0, u32 a) { return mem0[a]; }
RF_AOT_INLINE u16 R16F(const u8* mem0, u32 a) { return LoadFlat<u16>(mem0 + a); }
RF_AOT_INLINE u32 R32F(const u8* mem0, u32 a) { return LoadFlat<u32>(mem0 + a); }
RF_AOT_INLINE void W8F(u8* mem0, u32 a, u32 v) { mem0[a] = static_cast<u8>(v); }
RF_AOT_INLINE void W16F(u8* mem0, u32 a, u32 v) { StoreFlat<u16>(mem0 + a, static_cast<u16>(v)); }
RF_AOT_INLINE void W32F(u8* mem0, u32 a, u32 v) { StoreFlat<u32>(mem0 + a, v); }
/// The k-th word of a run (LDM, STM, FLDM...): one base for all, so the compiler can take them in pairs.
RF_AOT_INLINE u32 RunR32(const u8* run, u32 k) { return LoadFlat<u32>(run + std::size_t{k} * 4); }
RF_AOT_INLINE void RunW32(u8* run, u32 k, u32 v) { StoreFlat<u32>(run + std::size_t{k} * 4, v); }

/// The time slice's end, read anew each time: another thread ends the slice early (kernel.c take_token).
RF_AOT_INLINE u64 Budget(const Ctx& c) { return *const_cast<const volatile u64*>(&c.budget); }

/// FPCR's default-NaN bit with the guest's (dispatch.cpp GuestMxcsr sets it when the code is entered)
RF_AOT_INLINE void SetFpscrFlat(Ctx& c, u32 value) {
    SetFpscr(c, value);
#if defined(__aarch64__)
    if (value & FpscrDn) rf_a64_set_fpcr(rf_a64_fpcr() | 1ull << 25);
#endif
}

} // namespace RfAot
