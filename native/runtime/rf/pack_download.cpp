// Texture packs offered for download in the TEXTURES tab (2026-12-15, the user: "include downloads to both HD and 4k
// such that they can be downloaded and installed directly from the launcher"). The packs are the project's AI upscales
// of the game's own textures (work/texture-packs: the 2x for 1080p and the Steam Deck, the 4x for 1440p and 4K), kept on
// archive.org (item fedforce4k). One download at a time, on its own thread:
//   1. the zip into <user>/rf/pack-download/ (curl, with progress; Android: the app's HTTP),
//   2. checked against its SHA-256 (the file the project put there, nothing else),
//   3. unpacked with zlib beside it, then renamed into the packs folder (a pack half unpacked never shows in the list);
//      only entries under the pack's own folder are taken (no "..", no absolute paths),
//   4. the zip deleted; the other AI pack switched off (the same textures at another size: one is enough), so the new one
//      is what the next start loads.
// The menu (src/rf/overlay.cpp) reads the offers and the state through the rf_packs_* calls; overlay_host.cpp refreshes
// the pack list once one is installed.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef RF_HAVE_ZLIB
#include <zlib.h>
#endif

#include "mods.h"

namespace fs = std::filesystem;

std::string RfDownload(const std::string& url, const fs::path& path, std::uint64_t size, const std::atomic<bool>& cancel,
                       const std::function<void(float)>& progress);   // launcher.cpp
std::string RfSha256(const fs::path& path);

namespace {

struct Offer {
    const char* name;     // its folder in the packs folder, as the zip has it
    const char* note;
    const char* file;
    const char* url;
    std::uint64_t size;
    const char* sha256;
};
constexpr Offer Offers[] = {
    {"AI Upscale 2x (1080p)", "Twice the 3DS's detail: for 1080p screens and the Steam Deck.", "fedforce1080.zip",
     "https://archive.org/download/fedforce4k/fedforce1080.zip", 137628181,
     "1dc63ab9be4cc40a19211a74bb2b490ecd2ecbe07c046a9dbc1a70ba438dbfc4"},
    {"AI Upscale 4x", "Four times the 3DS's detail: for 1440p and 4K screens.", "fedforce4k.zip",
     "https://archive.org/download/fedforce4k/fedforce4k.zip", 503995447,
     "4ba288bf59a702359d3b3acfa1cc7b35456b21dfce25f9ef4d41ede2cca768d5"},
};
constexpr int OfferCount = static_cast<int>(sizeof Offers / sizeof Offers[0]);

enum Stage { Idle, Downloading, Checking, Unpacking };
std::mutex m;
int active = -1;
Stage stage = Idle;
float progress = 0.f;
std::string message;            // the last outcome, for the menu ("" while none)
std::atomic<bool> cancel{false};
std::thread worker;

fs::path U8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
fs::path Folder() {   // the packs folder (<user>/mods/textures)
    fs::path f = U8(NativeMods::TexturePackFolder());
    return f.filename().empty() ? f.parent_path() : f;
}
fs::path Work() { return Folder().parent_path().parent_path() / "rf" / "pack-download"; }   // (outside it: not a pack)
std::atomic<int> installed_index{-1};   // the pack just installed: switched on (and the other off) on the menu's thread

void Set(Stage s, float p) {
    std::scoped_lock lock{m};
    stage = s;
    progress = p;
}

std::uint32_t Le32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<std::uint32_t>(p[3]) << 24; }
std::uint16_t Le16(const unsigned char* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }

#ifdef RF_HAVE_ZLIB
// The zip's entries under `top`/ into `out` (stored or deflated; no zip64: the packs are far below 4 GB). "" when done.
std::string Unzip(const fs::path& zip, const std::string& top, const fs::path& out) {
    std::ifstream f(zip, std::ios::binary);
    if (!f) return "The downloaded file could not be opened.";
    f.seekg(0, std::ios::end);
    const std::uint64_t total = static_cast<std::uint64_t>(f.tellg());
    // the end of central directory record: in the last 64 KB + 22 bytes
    const std::uint64_t tail = std::min<std::uint64_t>(total, 65557);
    std::vector<unsigned char> end(tail);
    f.seekg(static_cast<std::streamoff>(total - tail));
    f.read(reinterpret_cast<char*>(end.data()), static_cast<std::streamsize>(tail));
    std::int64_t eocd = -1;
    for (std::int64_t i = static_cast<std::int64_t>(tail) - 22; i >= 0; --i)
        if (Le32(&end[static_cast<std::size_t>(i)]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) return "The downloaded file is not a zip.";
    const unsigned char* e = &end[static_cast<std::size_t>(eocd)];
    const std::uint32_t entries = Le16(e + 10), cd_size = Le32(e + 12), cd_at = Le32(e + 16);
    if (cd_at == 0xFFFFFFFFu || static_cast<std::uint64_t>(cd_at) + cd_size > total) return "The zip's directory is not readable.";
    std::vector<unsigned char> cd(cd_size);
    f.seekg(cd_at);
    f.read(reinterpret_cast<char*>(cd.data()), cd_size);
    if (!f) return "The zip's directory is not readable.";
    std::uint64_t done = 0, all = 0;
    for (std::size_t at = 0, n = 0; n < entries && at + 46 <= cd.size(); ++n) {   // (the total, for the progress)
        all += Le32(&cd[at + 20]);
        at += 46 + Le16(&cd[at + 28]) + Le16(&cd[at + 30]) + Le16(&cd[at + 32]);
    }
    std::vector<unsigned char> in(1 << 18), outbuf(1 << 18);
    const std::string prefix = top + "/";
    std::size_t at = 0;
    for (std::uint32_t n = 0; n < entries; ++n) {
        if (cancel) return "Canceled.";
        if (at + 46 > cd.size() || Le32(&cd[at]) != 0x02014b50) return "The zip's directory is damaged.";
        const unsigned char* c = &cd[at];
        const std::uint16_t method = Le16(c + 10), name_len = Le16(c + 28);
        const std::uint32_t crc = Le32(c + 16), comp = Le32(c + 20), plain = Le32(c + 24), local = Le32(c + 42);
        if (at + 46 + name_len > cd.size()) return "The zip's directory is damaged.";
        std::string name(reinterpret_cast<const char*>(c + 46), name_len);
        at += 46 + name_len + Le16(c + 30) + Le16(c + 32);
        for (char& ch : name) if (ch == '\\') ch = '/';
        // only the pack's own folder, nothing that climbs out of it
        if (name.rfind(prefix, 0) != 0 || name.find("..") != std::string::npos || name.find(':') != std::string::npos) continue;
        const std::string rel = name.substr(prefix.size());
        if (rel.empty()) continue;
        const fs::path target = out / U8(rel);
        std::error_code ec;
        if (name.back() == '/') { fs::create_directories(target, ec); continue; }
        fs::create_directories(target.parent_path(), ec);
        unsigned char lh[30];
        f.seekg(local);
        f.read(reinterpret_cast<char*>(lh), 30);
        if (!f || Le32(lh) != 0x04034b50) return "The zip is damaged (" + rel + ").";
        f.seekg(static_cast<std::streamoff>(local) + 30 + Le16(lh + 26) + Le16(lh + 28));
        std::ofstream o(target, std::ios::binary | std::ios::trunc);
        if (!o) return "Could not write " + rel + ".";
        std::uint32_t left = comp;
        uLong sum = crc32(0L, Z_NULL, 0);
        if (method == 0) {
            while (left) {
                const std::uint32_t k = std::min<std::uint32_t>(left, static_cast<std::uint32_t>(in.size()));
                f.read(reinterpret_cast<char*>(in.data()), k);
                if (!f) return "The zip is damaged (" + rel + ").";
                o.write(reinterpret_cast<const char*>(in.data()), k);
                sum = crc32(sum, in.data(), k);
                left -= k;
            }
        } else if (method == 8) {
            z_stream z{};
            if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return "Could not unpack " + rel + ".";
            int r = Z_OK;
            while (r != Z_STREAM_END) {
                if (!z.avail_in) {
                    if (!left) break;
                    const std::uint32_t k = std::min<std::uint32_t>(left, static_cast<std::uint32_t>(in.size()));
                    f.read(reinterpret_cast<char*>(in.data()), k);
                    if (!f) break;
                    left -= k;
                    z.next_in = in.data();
                    z.avail_in = k;
                }
                z.next_out = outbuf.data();
                z.avail_out = static_cast<uInt>(outbuf.size());
                r = inflate(&z, Z_NO_FLUSH);
                if (r != Z_OK && r != Z_STREAM_END) break;
                const std::size_t got = outbuf.size() - z.avail_out;
                o.write(reinterpret_cast<const char*>(outbuf.data()), static_cast<std::streamsize>(got));
                sum = crc32(sum, outbuf.data(), static_cast<uInt>(got));
            }
            const uLong produced = z.total_out;
            inflateEnd(&z);
            if (r != Z_STREAM_END || produced != plain) return "The zip is damaged (" + rel + ").";
        } else {
            return "The zip packs " + rel + " in a way this can't unpack.";
        }
        o.close();
        if (!o || sum != crc) return "The zip is damaged (" + rel + ").";
        done += plain;
        if (all) Set(Unpacking, static_cast<float>(done) / static_cast<float>(all));
    }
    return {};
}
#endif

void Run(int index) {
    const Offer& offer = Offers[index];
    std::error_code ec;
    const fs::path folder = Folder(), downloads = Work(), zip = downloads / offer.file;
    const fs::path staging = downloads / offer.name, final_folder = folder / U8(offer.name);
    std::string why;
    fs::create_directories(downloads, ec);
    fs::create_directories(folder, ec);
    std::fprintf(stderr, "rf: texture pack download: %s (%.0f MB)\n", offer.name, offer.size / 1048576.0);
    Set(Downloading, 0.f);
    why = RfDownload(offer.url, zip, offer.size, cancel, [](float p) { Set(Downloading, p); });
    if (why.empty()) {
        Set(Checking, -1.f);
        const std::string sum = RfSha256(zip);
        if (sum != offer.sha256) why = "The download is not the expected file (SHA-256 " + sum.substr(0, 16) + "...). Try again later.";
    }
#ifdef RF_HAVE_ZLIB
    if (why.empty() && !cancel) {
        Set(Unpacking, 0.f);
        fs::remove_all(staging, ec);
        fs::create_directories(staging, ec);
        why = Unzip(zip, offer.name, staging);
        if (why.empty()) {
            fs::remove_all(final_folder, ec);   // (an earlier copy: replaced)
            fs::rename(staging, final_folder, ec);
            if (ec) why = "The pack could not be put in place: " + ec.message();
        }
        if (!why.empty()) fs::remove_all(staging, ec);
    }
#else
    if (why.empty()) why = "This build can't unpack texture packs.";
#endif
    fs::remove_all(downloads, ec);
    if (why.empty()) installed_index = index;
    std::fprintf(stderr, "rf: texture pack download: %s %s\n", offer.name, why.empty() ? "installed" : ("not installed: " + why).c_str());
    std::scoped_lock lock{m};
    message = why.empty() ? std::string(offer.name) + " is installed. It loads when the game starts." : why;
    stage = Idle;
    active = -1;
    progress = 0.f;
}

} // namespace

extern "C" void rf_packs_stop(void);

// ---- the menu's calls (src/rf/overlay.cpp)
extern "C" int rf_packs_offer_count(void) {
    static bool swept = false;   // (once: what a download cut short by the program's end left)
    if (!swept) {
        swept = true;
        std::scoped_lock lock{m};
        std::error_code ec;
        if (active < 0) fs::remove_all(Work(), ec);
    }
#ifdef RF_HAVE_ZLIB
    return OfferCount;
#else
    return 0;
#endif
}
// offer i: its name, what it is for, its size in MB, whether its folder is in the packs folder
extern "C" int rf_packs_offer(int i, const char** name, const char** note, double* mb, int* installed) {
    if (i < 0 || i >= OfferCount) return 0;
    std::error_code ec;
    *name = Offers[i].name;
    *note = Offers[i].note;
    *mb = Offers[i].size / 1048576.0;
    *installed = fs::is_directory(Folder() / U8(Offers[i].name), ec) ? 1 : 0;
    return 1;
}
// the download under way (index, 0 idle / 1 downloading / 2 checking / 3 unpacking, progress 0..1 or -1), and the last
// outcome's words ("" when none)
extern "C" int rf_packs_state(int* index, float* p, char* msg, std::size_t n) {
    std::scoped_lock lock{m};
    *index = active;
    *p = progress;
    if (n) std::snprintf(msg, n, "%s", message.c_str());
    return stage;
}
extern "C" void rf_packs_download(int i) {
    if (i < 0 || i >= OfferCount) return;
    std::scoped_lock lock{m};
    if (active >= 0) return;
    if (worker.joinable()) worker.join();   // (the last one, already done)
    static bool stop_at_exit = (std::atexit([] { rf_packs_stop(); }), true);   // (a thread left running ends the program)
    (void)stop_at_exit;
    active = i;
    stage = Downloading;
    progress = 0.f;
    message.clear();
    cancel = false;
    worker = std::thread(Run, i);
}
extern "C" void rf_packs_cancel(void) { cancel = true; }
// (overlay_host.cpp, the menu's thread) a pack installed since the last call: it on, the other AI pack off (the same
// textures at another size: one is enough); 1: the pack list is to be read again
extern "C" int rf_packs_take_installed(void) {
    const int index = installed_index.exchange(-1);
    if (index < 0) return 0;
    std::error_code ec;
    for (int i = 0; i < OfferCount; ++i)
        if (i != index && fs::is_directory(Folder() / U8(Offers[i].name), ec)) NativeMods::SetPackEnabled(Offers[i].name, false);
    NativeMods::SetPackEnabled(Offers[index].name, true);
    return 1;
}
// (at exit) a download under way stopped and waited for
extern "C" void rf_packs_stop(void) {
    cancel = true;
    if (worker.joinable()) worker.join();
}
