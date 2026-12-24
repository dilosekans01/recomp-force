// A texture pack in one file, textures.bc7 (tools/textures/make_bc7_pack.py has its layout): every texture compressed to BC7
// with its smaller levels, ready for the graphics chip. Made for the Switch, where unpacking PNGs while playing took the
// processor's time and four times the memory; read on every system (decoded where the renderer takes no BC7).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifndef BCDEC_BC7_COMPRESSED_SIZE
#include "bcdec.h"
#endif

struct Bc7Pack {
    struct Entry {
        std::uint64_t at;
        std::uint32_t size;
        std::uint16_t w, h, own_w, own_h;
        std::uint8_t levels;
    };
    std::FILE* file = nullptr;
    std::mutex lock;
    std::unordered_map<std::uint64_t, Entry> entries;   // by the texture's hash, as the PNGs are named

    bool Open(const std::filesystem::path& path) {
#ifdef _WIN32
        file = _wfopen(path.c_str(), L"rb");
#else
        file = std::fopen(path.c_str(), "rb");
#endif
        if (!file) return false;
        std::error_code ec;
        const std::uint64_t total = std::filesystem::file_size(path, ec);
        std::uint8_t head[16];
        if (std::fread(head, 1, sizeof head, file) != sizeof head || std::memcmp(head, "PWRTEXBC", 8) != 0 || Le(head + 8, 4) != 1) return false;
        const std::uint64_t count = Le(head + 12, 4);
        if (16 + count * 32 > total) return false;
        std::vector<std::uint8_t> index(static_cast<std::size_t>(count) * 32);
        if (std::fread(index.data(), 1, index.size(), file) != index.size()) return false;
        entries.reserve(static_cast<std::size_t>(count));
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint8_t* p = index.data() + i * 32;
            const Entry e{Le(p + 8, 8), static_cast<std::uint32_t>(Le(p + 16, 4)), static_cast<std::uint16_t>(Le(p + 20, 2)),
                          static_cast<std::uint16_t>(Le(p + 22, 2)), static_cast<std::uint16_t>(Le(p + 24, 2)),
                          static_cast<std::uint16_t>(Le(p + 26, 2)), p[28]};
            if (!e.w || !e.h || !e.levels || e.at > total || e.size > total - e.at || LevelsSize(e.w, e.h, e.levels) != e.size) continue;
            entries.emplace(Le(p, 8), e);
        }
        return true;
    }
    bool Read(const Entry& e, std::vector<std::uint8_t>& out) {
        out.resize(e.size);
        std::lock_guard<std::mutex> guard(lock);
#ifdef _WIN32
        if (_fseeki64(file, static_cast<long long>(e.at), SEEK_SET)) return false;
#else
        if (fseeko(file, static_cast<off_t>(e.at), SEEK_SET)) return false;
#endif
        return std::fread(out.data(), 1, out.size(), file) == out.size();
    }

    static std::uint32_t LevelSize(std::uint32_t w, std::uint32_t h) { return ((w + 3) / 4) * ((h + 3) / 4) * 16; }
    static std::uint32_t LevelsSize(std::uint32_t w, std::uint32_t h, int levels) {
        std::uint32_t n = 0;
        for (int l = 0; l < levels; ++l) n += LevelSize(w >> l ? w >> l : 1, h >> l ? h >> l : 1);
        return n;
    }
    // The first level's pixels (RGBA8), for what needs them: another renderer, the suit's colors, the button icons
    static void Decode(const std::uint8_t* blocks, std::uint32_t w, std::uint32_t h, std::uint8_t* rgba) {
        for (std::uint32_t y = 0; y < h; y += 4) {
            for (std::uint32_t x = 0; x < w; x += 4, blocks += 16) {
                if (x + 4 <= w && y + 4 <= h) {
                    bcdec_bc7(blocks, rgba + (std::size_t{y} * w + x) * 4, static_cast<int>(w * 4));
                } else {
                    std::uint8_t b[64];
                    bcdec_bc7(blocks, b, 16);
                    for (std::uint32_t j = 0; j < 4 && y + j < h; ++j)
                        for (std::uint32_t i = 0; i < 4 && x + i < w; ++i) std::memcpy(rgba + (std::size_t{y + j} * w + x + i) * 4, b + (j * 4 + i) * 4, 4);
                }
            }
        }
    }

private:
    static std::uint64_t Le(const std::uint8_t* p, int n) {
        std::uint64_t v = 0;
        for (int i = n; i-- > 0;) v = v << 8 | p[i];
        return v;
    }
};
