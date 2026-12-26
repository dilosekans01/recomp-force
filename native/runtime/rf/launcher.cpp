// recomp-force's launcher: what the program shows when it is started on its own (no options). It is the settings menu
// (src/rf/overlay.cpp, the same as in play) with Play, the game file and the native code on its Game tab:
//   - the game file: the player's decrypted Federation Force dump (USA, Europe or Japan), typed in or chosen with the system's file dialog,
//     kept in user/rf/game-path.txt;
//   - the native code: the game's code recompiled from that dump (tools/rf/recomp/build_module.py, shipped in recomp/),
//     built once into user/rf/recomp/. The build tools (Python on Windows, or on Linux when the system has none; Zig;
//     capstone) are downloaded on the first build with curl, pinned by SHA-256, into user/rf/recomp-kit/, as the
//     emulator-based build's launcher does (its rf_recomp.cpp);
//   - Play: this program again, with --play and the display settings (settings.ini [native]), in the same folder; the
//     launcher hides until it ends and starts it again when its menu's Restart asks (exit code 75);
//   - updates: a newer release on GitHub, offered when the launcher starts and put in place of this installation's own
//     files (the updates section below);
//   - the direct start: once the native code is built, recomp-force-direct.exe beside the program (recomp-force-direct.sh
//     beside the AppImage, recomp-force-direct.app beside recomp-force.app) starts the game without the launcher (the
//     direct start section below);
//   - saves: Import saves... brings the player's saves from a 3DS backup or another emulator's folder, in place of the
//     ones here (the saves section below).
// The user folder: beside the program (Windows, a portable folder; Linux when a user/ folder is there, also beside the
// AppImage; macOS when a user/ folder is beside recomp-force.app), else the system's (%LOCALAPPDATA%\recomp-force,
// ~/.local/share/recomp-force, ~/Library/Application Support/recomp-force); RF_NATIVE_HOME overrides it.
// macOS (Apple Silicon): the program is recomp-force.app (tools/package/macos.sh), the recompiler in its
// Contents/Resources/recomp/; the build tools are downloaded as on Linux, Python always (the system's python3 may be
// only the stub that asks to install Apple's developer tools).
// The Android app (native/android): the user folder is the app's on the shared storage (Android/data/<app>/files/user),
// which a PC reaches over USB. Nothing is built there: the PC's launcher builds the Android native code (Build for
// Android: build_module.py --target android-arm64, into user/rf/recomp-android/), which the player copies into the
// same folder of the app's, with the game file (found in the user folder). Both can be chosen with
// the system's pickers, which copy them there (the file picks section). Play starts the app again as the game
// (android.c); there are no folders to open or direct start there, and a newer
// release is only offered: its APK is installed from its page. On an Adreno GPU it has a GPU
// driver for the game (the GPU driver section below).
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <SDL.h>
#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <SDL_syswm.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifdef __ANDROID__
#include <jni.h>
#include "android.h"
#include "user_move.h"
#endif
#ifdef __SWITCH__
#include "android.h"
#include "nx.h"
#endif
#include "dump.h"
#include "ini.h"
#include "mods.h"
#include "rf.h"
#include "rf/overlay.h"

#ifndef RF_NATIVE_VERSION
#define RF_NATIVE_VERSION "dev"
#endif
#ifndef RF_UPDATE_REPO
#define RF_UPDATE_REPO "gminustwo/recomp-force"
#endif
#ifndef RF_REPORT_CLIENT_ID
#define RF_REPORT_CLIENT_ID ""
#endif
#ifndef RF_DISCORD_INVITE
#define RF_DISCORD_INVITE ""
#endif

extern "C" {
int video_init(int scale);
void video_explain(const char* log);
int video_frame(void);
void video_shutdown(void);
void video_show(int on);
SDL_Window* video_window(void);
int video_option(const char* name, const char* value);
void rf_overlay_start(int fullscreen, int resolution, int vsync, int volume, int aniso, int fsr, int power_saving);
void rf_overlay_launcher(int on);
#ifdef __SWITCH__
void rf_overlay_launcher_done(void);
void video_keep_open(void);
#endif
void rf_overlay_reload(void);
void rf_mods_init(const char* user, const char* settings, const char* exe);
void video_keep_crashed_log(const char* log);
unsigned video_gpu_vendor(void);
const char* log_path(void);   // (log.c: this session's log in the game, "" in the launcher)
#ifdef __ANDROID__
int video_game_ended_opening(void);
void video_forget_ended_opening(void);
#endif
}

namespace {

namespace fs = std::filesystem;
using Snapshot = MSR::LauncherSnapshot;
using Code = Snapshot::Code;

#ifdef _WIN32
constexpr const char* Library = "rf_aot.dll";
#elif defined(__APPLE__)
constexpr const char* Library = "librf_aot.dylib";
#else
constexpr const char* Library = "librf_aot.so";
#endif

// ---- text and paths ----
std::string Utf8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
fs::path FromUtf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
#ifdef _WIN32
std::wstring Wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
#endif
std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return s;
}
std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
    s.erase(0, i);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);   // pasted with quotes
    return s;
}
std::string ReadText(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
bool WriteText(const fs::path& p, const std::string& text) {
    std::error_code e;
    fs::create_directories(p.parent_path(), e);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << text;
    return static_cast<bool>(f);
}
// "key": "value" or "key": number in a flat JSON file
std::string JsonValue(const std::string& text, const char* key) {
    const auto at = text.find(std::string("\"") + key + "\"");
    if (at == std::string::npos) return {};
    auto v = text.find(':', at);
    if (v == std::string::npos) return {};
    v = text.find_first_not_of(" \t\r\n", v + 1);
    if (v == std::string::npos) return {};
    if (text[v] == '"') {
        const auto end = text.find('"', v + 1);
        return end == std::string::npos ? std::string{} : text.substr(v + 1, end - v - 1);
    }
    const auto end = text.find_first_of(",}\r\n", v);
    return Trim(text.substr(v, end == std::string::npos ? std::string::npos : end - v));
}
std::string JsonEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out;
}

fs::path ExePath() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return fs::path(std::wstring(buf, n));
#elif defined(__APPLE__)
    char buf[4096];
    std::uint32_t n = sizeof buf;
    if (_NSGetExecutablePath(buf, &n) != 0) return {};
    std::error_code e;
    const fs::path p = fs::canonical(fs::path(buf), e);
    return e ? fs::path(buf) : p;
#else
    std::error_code e;
    return fs::read_symlink("/proc/self/exe", e);
#endif
}

#ifdef __APPLE__
// The app bundle this program is in (<name>.app, from its Contents/MacOS/), or empty when it is not in one (a build)
fs::path AppBundle() {
    const fs::path bundle = ExePath().parent_path().parent_path().parent_path();
    std::error_code e;
    return bundle.extension() == ".app" && fs::is_directory(bundle / "Contents", e) ? bundle : fs::path{};
}
#endif

bool Writable(const fs::path& dir) {
    std::error_code e;
    fs::create_directories(dir, e);
    const fs::path probe = dir / ".recomp-force-write-test";
    { std::ofstream f(probe); if (!f) return false; }
    fs::remove(probe, e);
    return true;
}

// The folder that holds user/ (and that the game runs in)
fs::path DataRoot() {
    if (const char* home = std::getenv("RF_NATIVE_HOME"); home && *home) return FromUtf8(home);
#ifdef __ANDROID__
    return FromUtf8(rf_android_root());   // Android/data/<app>/files: reachable from a PC over USB
#endif
    const fs::path exe_dir = ExePath().parent_path();
#ifdef __APPLE__
    {
        std::error_code e;
        const fs::path bundle = AppBundle();
        const fs::path beside = bundle.empty() ? exe_dir : bundle.parent_path();
        if (fs::is_directory(beside / "user", e)) return beside;   // portable: a user/ folder beside the app
        const char* h = std::getenv("HOME");
        return FromUtf8(h ? h : ".") / "Library" / "Application Support" / "recomp-force";
    }
#endif
#ifdef _WIN32
    if (Writable(exe_dir / "user")) return exe_dir;   // portable, as the zip unpacks
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    return n ? fs::path(std::wstring(buf, n)) / "recomp-force" : exe_dir;
#else
    std::error_code e;
    if (const char* image = std::getenv("APPIMAGE"); image && *image) {
        const fs::path beside = FromUtf8(image).parent_path();
        if (fs::is_directory(beside / "user", e)) return beside;   // portable: a user/ folder beside the AppImage
    } else if (fs::is_directory(exe_dir / "user", e)) {
        return exe_dir;
    }
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) return FromUtf8(xdg) / "recomp-force";
    const char* h = std::getenv("HOME");
    return FromUtf8(h ? h : ".") / ".local" / "share" / "recomp-force";
#endif
}

// The recompiler shipped with the program: recomp/ beside it (Windows), ../share/recomp-force/recomp (the AppImage),
// ../Resources/recomp (the macOS app), the source tree above a build folder (development), or RF_RECOMP_SCRIPTS
fs::path Scripts() {
    const fs::path rel = fs::path("tools") / "rf" / "recomp" / "build_module.py";
    const fs::path exe_dir = ExePath().parent_path();
    std::vector<fs::path> roots;
    if (const char* dev = std::getenv("RF_RECOMP_SCRIPTS"); dev && *dev) roots.push_back(FromUtf8(dev));
    roots.push_back(exe_dir / "recomp");
    roots.push_back(exe_dir / ".." / "share" / "recomp-force" / "recomp");
    roots.push_back(exe_dir / ".." / "Resources" / "recomp");
    roots.push_back(exe_dir / "..");
    std::error_code e;
    for (const auto& r : roots)
        if (fs::is_regular_file(r / rel, e)) return fs::weakly_canonical(r / rel, e);
    return {};
}

// ---- SHA-256 (FIPS 180-4), for the downloads ----
std::string Sha256(const fs::path& path) {
    static constexpr std::uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const auto rotr = [](std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    const auto block = [&](const unsigned char* p) {
        std::uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = std::uint32_t{p[4 * i]} << 24 | std::uint32_t{p[4 * i + 1]} << 16 | std::uint32_t{p[4 * i + 2]} << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; i++) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            const std::uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const std::uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    std::vector<unsigned char> buf(1 << 20);
    std::uint64_t total = 0;
    unsigned char tail[128];
    std::size_t pending = 0;
    while (file) {
        file.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        std::size_t n = static_cast<std::size_t>(file.gcount()), i = 0;
        total += n;
        if (pending) {
            const std::size_t take = std::min(n, 64 - pending);
            std::memcpy(tail + pending, buf.data(), take);
            pending += take; i = take;
            if (pending == 64) { block(tail); pending = 0; }
        }
        for (; i + 64 <= n; i += 64) block(buf.data() + i);
        if (i < n) { std::memcpy(tail + pending, buf.data() + i, n - i); pending += n - i; }
    }
    tail[pending++] = 0x80;
    if (pending > 56) { std::memset(tail + pending, 0, 64 - pending); block(tail); pending = 0; }
    std::memset(tail + pending, 0, 56 - pending);
    for (int i = 0; i < 8; i++) tail[56 + i] = static_cast<unsigned char>((total * 8) >> (56 - 8 * i));
    block(tail);
    char out[65];
    for (int i = 0; i < 8; i++) std::snprintf(out + 8 * i, 9, "%08x", h[i]);
    return out;
}

// ---- child processes: the tools (no console, output read line by line or to a file) and the game ----
struct Child {
#ifdef _WIN32
    HANDLE process = nullptr, out = nullptr;
#else
    pid_t pid = -1;
    int out = -1;
#endif
};

#ifdef _WIN32
std::wstring Quote(const std::string& arg) {   // CommandLineToArgvW's rules
    std::wstring w = Wide(arg), q = L"\"";
    if (!w.empty() && w.find_first_of(L" \t\"") == std::wstring::npos) return w;
    std::size_t slashes = 0;
    for (wchar_t c : w) {
        if (c == L'\\') { slashes++; continue; }
        if (c == L'"') q.append(slashes * 2 + 1, L'\\');
        else q.append(slashes, L'\\');
        slashes = 0;
        q += c;
    }
    q.append(slashes * 2, L'\\');
    return q + L"\"";
}
#endif

// capture: stdout and stderr to a pipe (read with ReadLines); else to `log` (appended), or nowhere
bool Spawn(const std::vector<std::string>& argv, const fs::path& cwd, bool capture, const fs::path& log, bool tool,
           Child& child) {
#ifdef _WIN32
    std::wstring cmd;
    for (const auto& a : argv) { if (!cmd.empty()) cmd += L' '; cmd += Quote(a); }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (capture) {
        if (!CreatePipe(&read, &write, &sa, 0)) return false;
        SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    } else if (!log.empty()) {
        write = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (write == INVALID_HANDLE_VALUE) write = nullptr;
    }
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = si.hStdError = write ? write : nul;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, tool ? CREATE_NO_WINDOW : 0, nullptr,
                                   cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    if (write) CloseHandle(write);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { if (read) CloseHandle(read); return false; }
    CloseHandle(pi.hThread);
    child.process = pi.hProcess;
    child.out = read;
    return true;
#elif defined(__SWITCH__)
    (void)argv; (void)cwd; (void)capture; (void)log; (void)tool; (void)child;
    return false;   // no other programs on the Switch (Play starts the .nro again: rf_android_relaunch)
#else
    int fds[2] = {-1, -1};
    if (capture && pipe(fds)) return false;
    const pid_t pid = fork();
    if (pid < 0) { if (capture) { close(fds[0]); close(fds[1]); } return false; }
    if (pid == 0) {
        int out = -1;
        if (capture) out = fds[1];
        else if (!log.empty()) out = open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (out < 0) out = open("/dev/null", O_WRONLY);
        const int in = open("/dev/null", O_RDONLY);
        dup2(in, 0); dup2(out, 1); dup2(out, 2);
        if (capture) close(fds[0]);
        if (!cwd.empty() && chdir(cwd.c_str())) _exit(127);
        if (tool) unsetenv("LD_LIBRARY_PATH");   // the AppImage's libraries are not the tools'
        std::vector<char*> args;
        for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
        args.push_back(nullptr);
        execvp(args[0], args.data());
        _exit(127);
    }
    if (capture) close(fds[1]);
    child.pid = pid;
    child.out = capture ? fds[0] : -1;
    return true;
#endif
}

// the captured output, a line at a time, until the process closes it
void ReadLines(Child& c, const std::function<void(const std::string&)>& line) {
    std::string pending;
    char buf[4096];
    for (;;) {
#ifdef _WIN32
        DWORD n = 0;
        if (!c.out || !ReadFile(c.out, buf, sizeof buf, &n, nullptr) || !n) break;
#else
        const ssize_t n = c.out >= 0 ? read(c.out, buf, sizeof buf) : -1;
        if (n <= 0) break;
#endif
        pending.append(buf, static_cast<std::size_t>(n));
        std::size_t end;
        while ((end = pending.find('\n')) != std::string::npos) {
            line(Trim(pending.substr(0, end)));
            pending.erase(0, end + 1);
        }
    }
    if (!pending.empty()) line(Trim(pending));
}

// -1 while running; the exit code once it ended. The process stays (its handle, its zombie) until Close, so Kill
// never reaches another process.
int Poll(Child& c, bool wait) {
#ifdef _WIN32
    if (!c.process) return -2;
    if (WaitForSingleObject(c.process, wait ? INFINITE : 0) != WAIT_OBJECT_0) return -1;
    DWORD code = 1;
    GetExitCodeProcess(c.process, &code);
    return static_cast<int>(code);
#elif defined(__SWITCH__)
    (void)c; (void)wait;
    return -2;
#else
    if (c.pid < 0) return -2;
    siginfo_t info{};
    if (waitid(P_PID, static_cast<id_t>(c.pid), &info, WEXITED | WNOWAIT | (wait ? 0 : WNOHANG)) != 0) return -2;
    if (info.si_pid == 0) return -1;
    return info.si_code == CLD_EXITED ? info.si_status : 128 + info.si_status;
#endif
}

void Close(Child& c) {
#ifdef _WIN32
    if (c.process) CloseHandle(c.process);
    if (c.out) CloseHandle(c.out);
    c.process = c.out = nullptr;
#elif defined(__SWITCH__)
    (void)c;
#else
    if (c.pid > 0) waitpid(c.pid, nullptr, 0);
    if (c.out >= 0) close(c.out);
    c.pid = -1;
    c.out = -1;
#endif
}

void Kill(Child& c) {
#ifdef _WIN32
    if (c.process) TerminateProcess(c.process, 1);
#elif defined(__SWITCH__)
    (void)c;
#else
    if (c.pid > 0) kill(c.pid, SIGTERM);
#endif
}

// ---- the build tools: each from its own project, pinned by SHA-256 (as rf_recomp.cpp) ----
struct Download {
    const char* what;
    const char* url;
    const char* sha256;
    std::uint64_t size;   // for the progress; 0 when unknown
    const char* file;
};
constexpr int KitVersion = 2;   // 2: Zig keeps the Android app's C headers (build_module.py ZIG_HEADERS_ANDROID)
#ifdef _WIN32
constexpr Download Downloads[] = {
    {"Python 3.12", "https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip",
     "4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3", 11133606, "python.zip"},
    {"Zig 0.15.2", "https://ziglang.org/download/0.15.2/zig-x86_64-windows-0.15.2.zip",
     "3a0ed1e8799a2f8ce2a6e6290a9ff22e6906f8227865911fb7ddedc3cc14cb0c", 92614574, "zig.zip"},
    {"capstone 5.0.9",
     "https://files.pythonhosted.org/packages/50/e6/6f06fdb6a9ed32b2f7cd9c036b92d5324112c3ef7080f2c71efc367d40dd/capstone-5.0.9-py3-none-win_amd64.whl",
     "732cedbbb56d42e723f14d7af6387f1454194a820b4b96b56d1e53f865ef85d0", 1273459, "capstone.whl"},
};
constexpr const char* ZigArchive = "zig.zip";
#elif defined(__APPLE__)
constexpr Download Downloads[] = {   // Apple Silicon
    {"Python 3.12",
     "https://github.com/astral-sh/python-build-standalone/releases/download/20261009/cpython-3.12.15%2B20261009-aarch64-apple-darwin-install_only_stripped.tar.gz",
     "233f8e15255b3e1d1fd47ea5dd5230dfed803f371138e896e54d98c60ae19f6f", 25030095, "python.tar.gz"},
    {"Zig 0.15.2", "https://ziglang.org/download/0.15.2/zig-aarch64-macos-0.15.2.tar.xz",
     "3cc2bab367e185cdfb27501c4b30b1b0653c28d9f73df8dc91488e66ece5fa6b", 50635984, "zig.tar.xz"},
    {"capstone 5.0.9",
     "https://files.pythonhosted.org/packages/42/9a/4eecfbc94961cda70301fd13de69042be1943bee456e37bc1369840601b1/capstone-5.0.9-py3-none-macosx_11_0_arm64.whl",
     "fc269c5082e17d7f9f265cd6980e2fdc6ab572df913951d76db0357e06b8001d", 1202361, "capstone.whl"},
};
constexpr const char* ZigArchive = "zig.tar.xz";
#elif defined(__aarch64__)
constexpr Download Downloads[] = {   // AArch64 Linux
    // only when the system has no Python 3.8 or newer
    {"Python 3.12",
     "https://github.com/astral-sh/python-build-standalone/releases/download/20261009/cpython-3.12.15%2B20261009-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
     "2e1ba0e7f22e01c534caebf7f09e7820322bc0d055271d3434af671e8400f96f", 0, "python.tar.gz"},
    {"Zig 0.15.2", "https://ziglang.org/download/0.15.2/zig-aarch64-linux-0.15.2.tar.xz",
     "958ed7d1e00d0ea76590d27666efbf7a932281b3d7ba0c6b01b0ff26498f667f", 49471996, "zig.tar.xz"},
    {"capstone 5.0.9",
     "https://files.pythonhosted.org/packages/45/d9/dbeadb9fcd461e608ce79b1cb647fed6baa812fa6e1c68b0ba5ef81291af/capstone-5.0.9-py3-none-manylinux_2_17_aarch64.manylinux2014_aarch64.whl",
     "41772ad0c71aa5d3e97d541e802593c2e71fb94ac7e20d4202f97ce2a3eb8ed5", 1461016, "capstone.whl"},
};
constexpr const char* ZigArchive = "zig.tar.xz";
#else
constexpr Download Downloads[] = {
    // only when the system has no Python 3.8 or newer (SteamOS and most desktops have one)
    {"Python 3.12",
     "https://github.com/astral-sh/python-build-standalone/releases/download/20261009/cpython-3.12.15%2B20261009-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
     "ffa8f85f1b56e88b687f08d743d817015524b86a9365fd921243132b80f1a36d", 0, "python.tar.gz"},
    {"Zig 0.15.2", "https://ziglang.org/download/0.15.2/zig-x86_64-linux-0.15.2.tar.xz",
     "02aa270f183da276e5b5920b1dac44a63f1a49e55050ebde3aecc9eb82f93239", 53733924, "zig.tar.xz"},
    {"capstone 5.0.9",
     "https://files.pythonhosted.org/packages/d1/39/17747862222bb062e86b501f1f148d5ff589b77908b080d30f7f085cbfb7/capstone-5.0.9-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl",
     "273fd8d747d2e35c88f91450be51a603ecfaafb00d96d9f315dcb8689c86193e", 1485316, "capstone.whl"},
};
constexpr const char* ZigArchive = "zig.tar.xz";
#endif

std::string SystemTool(const char* name) {
#ifdef _WIN32
    wchar_t dir[MAX_PATH];
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);   // curl.exe and tar.exe come with Windows 10 and 11
    const fs::path p = fs::path(std::wstring(dir, n)) / (std::string(name) + ".exe");
    std::error_code e;
    return fs::is_regular_file(p, e) ? Utf8(p) : std::string{};
#else
    return name;   // found in PATH by execvp
#endif
}

// ---- the launcher's state ----
struct State {
    std::mutex lock;
    fs::path root, user, settings;
    std::string game, game_note;
    char game_region = 0;            // (CheckGame: E USA, P Europe, J Japan)
    Code code = Code::Missing;
    std::string code_note;
    float progress = -1.f;
    bool building = false, cancel = false;
    std::thread worker;
    Child tool;           // the build's current process
    bool playing = false;
    Child game_process;
    bool quit = false;
    bool dirty = true;    // the overlay's snapshot needs updating
    // a newer release (the updates section below)
    Snapshot::Update update = Snapshot::Update::None;
    std::string update_version, update_note, update_page, update_url, update_sha256;
    std::uint64_t update_size = 0;
    float update_progress = -1.f;
    bool update_installable = false;
    std::thread update_checker, update_worker;
    Child update_tool;       // the update's current process (curl, tar): stopped when the launcher closes
    fs::path restart_into;   // after the window closes: this program's new version (an update)
    std::string direct;      // the direct start's program, written beside this one (its file name), or empty
    Code code_before = Code::Missing;   // the native code's state before it, shown again after it
    std::string elsewhere_note;   // a build for Android or the Switch: where it is, or what failed
    // save import (the saves section below)
    Snapshot::Saves saves = Snapshot::Saves::Idle;
    fs::path saves_from;          // the saves found, waiting for the player's confirmation
    std::string saves_detail, saves_note;
    std::thread saves_worker;     // the search
#ifdef __ANDROID__
    // the game's GPU driver (the GPU driver section below)
    bool gpu_driver_option = false;       // an Adreno GPU: the choice is offered
    std::vector<std::pair<std::string, std::string>> gpu_drivers;   // installed: folder name, name shown
    std::string gpu_driver;               // the chosen one's folder name; empty: the system's
    std::string gpu_driver_note;          // an install's or a removal's result, or why the game went back to the system's
    bool gpu_driver_bad = false;          // the note is a failure
    bool installed = false;               // RfActivity finished an install (or the picker was closed): installed_id, _note
    std::string installed_id, installed_note;
    // the game file or the native code chosen with the system's picker (the file picks section below)
    int pick = 0;                         // being copied in: 1 the game file, 2 the native code, 0 none
    float pick_progress = -1.f;
    std::string pick_note[2];             // what came of the last one, of each
    bool pick_bad[2] = {};
    int picked = 0;                       // RfActivity is done with it (1, 2): picked_path, or picked_note why not
    std::string picked_path, picked_note;
    bool game_ended_opening = false;      // the last start was the game's and ended while opening the graphics (Setup)
    // the user folder's place (the user folder's place section below)
    std::string place_sd;                 // the SD card's folder for the app, empty when there is none
    Snapshot::Place place = Snapshot::Place::Idle;
    std::string place_note;
    bool place_bad = false;
    float place_progress = -1.f;
    std::thread place_worker;             // the move
    bool place_restart = false;           // moved: the launcher starts again, in the new place
#endif
    // bug reports (the bug reports section below)
    std::vector<Snapshot::SessionLog> report_logs;
    Snapshot::Report report = Snapshot::Report::Idle;
    std::string report_code, report_code_page, report_note, report_issue;
    std::string report_token;     // the GitHub sign-in's, in memory only: never written to a file or a log
    std::map<std::string, std::string> report_gists;   // logs uploaded this session: their gists' pages (a retry's)
    bool report_cancel = false;
    std::thread report_worker;
    Child report_tool;            // the request under way (curl): stopped when the launcher closes
    bool in_game = false;         // the game's process (rf_report_game_start): its menu has the REPORT tab
} S;

void WriteDirect();   // the direct start section

// The native code: recomp/ here, recomp-android/ in the Android app (the PC's Build for Android makes that folder,
// which the player copies over with its module.json), recomp-switch/ on the Switch (Build for Switch), which runs the
// Android app's too, slower: that one where its own is missing or was built for another version
#ifdef __SWITCH__
bool SwitchCodeFits(const fs::path& rf) {
    std::error_code e;
    return fs::is_regular_file(rf / "recomp-switch" / Library, e) &&
           JsonValue(ReadText(rf / "recomp-switch" / "module.json"), "runtime_sha256") == RF_AOT_RUNTIME_SHA256;
}
const char* CodeFolderNow() {
    std::error_code e;
    const fs::path rf = S.user / "rf";
    return SwitchCodeFits(rf) || !fs::is_regular_file(rf / "recomp-android" / Library, e) ? "recomp-switch" : "recomp-android";
}
#define CodeFolder CodeFolderNow()
#elif defined(__ANDROID__)
constexpr const char* CodeFolder = "recomp-android";
#else
constexpr const char* CodeFolder = "recomp";
#endif
fs::path KitFolder() { return S.user / "rf" / "recomp-kit"; }
fs::path LibraryPath() { return S.user / "rf" / CodeFolder / Library; }

void Log(const std::string& text) {
    std::ofstream f(S.user / "rf" / "recomp-build.log", std::ios::binary | std::ios::app);
    f << text;
}

void Status(const std::string& note, float progress = -1.f) {
    std::scoped_lock lock{S.lock};
    S.code_note = note;
    S.progress = progress;
    S.dirty = true;
}

// The game file's problems (none: "")
std::string CheckGame(const std::string& path, char* of_region = nullptr) {   // (of_region: E USA, P Europe, J Japan)
    if (of_region) *of_region = 0;
    if (path.empty()) return {};
    std::error_code e;
    const fs::path p = FromUtf8(path);
    if (!fs::is_regular_file(p, e)) return "There is no file there.";
    if (fs::file_size(p, e) < (16u << 20)) return "This file is too small to be the game.";
    DumpFile* d = dump_open(path.c_str());   // a compressed one (.zcci) must be whole: its frames' table is at the end
    if (!d) return "This file cannot be read (a compressed game file that is damaged or incomplete?).";
    // (which game, by its header: the USA, the European and the Japanese release have the same code)
    unsigned char h[0x200];
    std::string wrong;
    const auto le = [&h](int at, int n) { std::uint64_t v = 0; while (n--) v = v << 8 | h[at + n]; return v; };
    bool read = !dump_read(d, 0, h, sizeof h);
    if (read && !std::memcmp(h + 0x100, "NCSD", 4)) read = !dump_read(d, le(0x120, 4) * 0x200, h, sizeof h);
    if (read && !std::memcmp(h + 0x100, "NCCH", 4)) {
        const std::uint64_t id = le(0x118, 8);
        if (id == RF_PROGRAM_USA || id == RF_PROGRAM_EUR || id == RF_PROGRAM_JPN) {
            if (of_region) *of_region = id == RF_PROGRAM_JPN ? 'J' : id == RF_PROGRAM_EUR ? 'P' : 'E';
        } else {
            wrong = std::memcmp(h + 0x150, "CTR-P-BCA", 9) ? "This is another 3DS game: Recomp Force takes Metroid Prime: Federation Force (USA, Europe or Japan)."
                                                           : "This is another release of the game: Recomp Force takes the USA, European and Japanese ones.";
        }
    }
    dump_close(d);
    return wrong;
}

// A compressed game file (.zcci, .zcxi: Azahar's Z3DS) for the recompiler, which reads the image itself and has no
// zstd: the start of the image, decompressed, up to the end of its ExeFS (the headers, the exheader and the game's
// code: a few MB), written to `out`. "" when done.
std::string WriteImageStart(DumpFile* d, const fs::path& out) {
    constexpr std::uint64_t Media = 0x200;
    unsigned char h[0x200];
    std::uint64_t ncch = 0;
    const auto le32 = [](const unsigned char* p) { return std::uint32_t{p[0]} | std::uint32_t{p[1]} << 8 | std::uint32_t{p[2]} << 16 | std::uint32_t{p[3]} << 24; };
    if (dump_read(d, 0, h, sizeof h)) return "The compressed game file cannot be read.";
    if (!std::memcmp(h + 0x100, "NCSD", 4)) {
        ncch = le32(h + 0x120) * Media;
        if (dump_read(d, ncch, h, sizeof h)) return "The compressed game file cannot be read.";
    }
    if (std::memcmp(h + 0x100, "NCCH", 4)) return "The compressed file is not a 3DS game.";
    const std::uint64_t end = ncch + std::max<std::uint64_t>(0x200 + 0x800, std::uint64_t{le32(h + 0x1A0)} * Media + std::uint64_t{le32(h + 0x1A4)} * Media);
    if (end > dump_size(d) || end > (256u << 20)) return "The compressed game file is damaged.";
    std::ofstream f(out, std::ios::binary | std::ios::trunc);
    std::vector<char> buf(1 << 20);
    for (std::uint64_t at = 0; at < end && f; at += buf.size()) {
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), end - at));
        if (dump_read(d, at, buf.data(), n)) return "The compressed game file cannot be read.";
        f.write(buf.data(), static_cast<std::streamsize>(n));
    }
    return f ? std::string{} : "Could not write " + Utf8(out) + ".";
}

#ifdef __ANDROID__
// #58: on an Odin 3 (Android 13), a recomp-android folder copied in from a PC stayed "Not built yet" in 2.0.8, and the
// player's file manager needed root to open it, though not user/rf. A folder made by a PC's copy can belong to
// another owner than this app, while a file copied into a folder of the app's own (the game file, in user/) can be
// read. So the app makes the folder itself, and a PC's copy of the folder goes into that one (Windows merges a folder
// into one of the same name); a copy dropped inside it (recomp-android/recomp-android) is moved up. Whether the native
// code can be read; what was found goes to launcher.log once for each change, and `note` says what to do when Android
// doesn't let the app read it.
bool CodeReadable(std::string& note) {
    std::error_code e;
    const fs::path dir = S.user / "rf" / CodeFolder, inner = dir / CodeFolder;
    if (!fs::exists(dir, e)) fs::create_directories(dir, e);
    if (fs::is_regular_file(inner / Library, e) && !fs::exists(LibraryPath(), e)) {
        for (const char* name : {Library, "module.json"}) {
            std::error_code m;
            fs::rename(inner / name, dir / name, m);
            if (m) fs::copy_file(inner / name, dir / name, fs::copy_options::overwrite_existing, m);
            std::fprintf(stderr, "launcher: %s moved up from %s%s\n", name, Utf8(inner).c_str(), m ? (": " + m.message()).c_str() : "");
        }
    }
    const std::string lib = Utf8(LibraryPath()), folder = Utf8(dir);
    std::string seen;
    struct stat ls{}, ds{};
    bool denied = false;
    if (!stat(lib.c_str(), &ls) && S_ISREG(ls.st_mode) && !access(lib.c_str(), R_OK)) {}
    else if (stat(folder.c_str(), &ds)) seen = "no " + folder + " (" + std::strerror(errno) + ")";
    else {
        const int err = stat(lib.c_str(), &ls) ? errno : S_ISREG(ls.st_mode) && access(lib.c_str(), R_OK) ? errno : 0;
        char who[96];
        std::snprintf(who, sizeof who, "owner %u, mode %03o; this app is %u", static_cast<unsigned>(ds.st_uid),
                      static_cast<unsigned>(ds.st_mode & 0777), static_cast<unsigned>(getuid()));
        seen = std::string(Library) + ": " + (err ? std::strerror(err) : "not a file") + " (the folder's " + who + "; in it:";
        std::error_code l;
        int n = 0;
        for (fs::directory_iterator it(dir, l), end; !l && it != end && n < 8; it.increment(l), n++) seen += " " + Utf8(it->path().filename());
        seen += l ? " cannot be listed, " + l.message() + ")" : n ? ")" : " nothing)";
        denied = err == EACCES || err == EPERM || l == std::errc::permission_denied || l == std::errc::operation_not_permitted;
    }
    static std::string told = "-";
    if (seen != told) {
        if (!seen.empty()) std::fprintf(stderr, "launcher: native code: %s\n", seen.c_str());
        told = seen;
    }
    if (denied)
        note = "Android doesn't let recomp-force read the recomp-android folder copied in. From the PC, delete that folder: "
               "recomp-force then makes an empty one of its own in its place (press F5 on the PC to see it). Copy the two "
               "files from the PC's recomp-android folder, librf_aot.so and module.json, into that one.";
    return seen.empty();
}
#endif

// The native code's state, from module.json beside it
void CheckCode() {
    std::error_code e;
    Code code = Code::Missing;
    std::string note;
#ifdef __ANDROID__
    const bool readable = CodeReadable(note);
#else
    const bool readable = true;
#endif
    if (readable && fs::is_regular_file(LibraryPath(), e)) {
        const std::string json = ReadText(S.user / "rf" / CodeFolder / "module.json");
        const std::string runtime = JsonValue(json, "runtime_sha256"), built = JsonValue(json, "built");
        code = runtime == RF_AOT_RUNTIME_SHA256 ? Code::Ready : Code::Outdated;
        if (!built.empty()) note = "Built " + built + (code == Code::Ready ? "." : " for another version of recomp-force.");
    }
#if !defined(__ANDROID__) && !defined(__SWITCH__)
    if (code == Code::Ready) WriteDirect();   // the game can start: the program that starts it without the launcher
#endif
    std::scoped_lock lock{S.lock};
    if (S.building) return;
    if (S.code != Code::Failed || code == Code::Ready) {
        S.code = code;
        S.code_note = note;
    }
    S.dirty = true;
}

#ifdef __ANDROID__
// ---- the game's GPU driver (the Android app on an Adreno GPU) ----
// Driver packages as Azahar, Eden and other emulators take them (a .zip with meta.json and the driver's libraries: Mesa's
// Turnip and the like, #58, #66), chosen with the system's file picker. RfActivity unpacks one into the app's private
// folder (files/gpu_drivers/<name>/: Android loads code only from there) and tells rf_gpu_driver_installed; Play gives
// the game --gpu-driver=<name>, and the game loads it with libadrenotools (vk_load.c). settings.ini [native] gpu_driver:
// that folder's name, empty for the system's driver. The launcher's own window always takes the system's, so a driver
// that fails cannot keep the player from choosing another. A game that ended while opening the graphics with one, or
// fell back to the system's (user/rf/gpu-driver-failed.txt, video.c), goes back to the system's, with a note why.
fs::path GpuDriverRoot() { return FromUtf8(rf_android_gpu_drivers()); }

// The folder name of an installed driver (no path in it)
bool GpuDriverId(const std::string& id) {
    return !id.empty() && id != "." && id != ".." && id.find('/') == std::string::npos && id[0] != '.';
}

std::string GpuDriverName(const std::string& id) {
    for (const auto& d : S.gpu_drivers)
        if (d.first == id) return d.second;
    return id;
}

// The drivers installed, each a folder with meta.json and the library it names; the choice kept only if still there
void ScanGpuDrivers() {
    std::vector<std::pair<std::string, std::string>> list;
    std::error_code e;
    for (fs::directory_iterator it(GpuDriverRoot(), e), end; !e && it != end; it.increment(e)) {
        std::error_code d;
        const std::string id = Utf8(it->path().filename());
        if (!GpuDriverId(id) || !it->is_directory(d)) continue;   // (.installing: an install under way)
        const std::string json = ReadText(it->path() / "meta.json");
        const std::string lib = JsonValue(json, "libraryName");
        if (lib.empty() || lib.find('/') != std::string::npos || !fs::is_regular_file(it->path() / FromUtf8(lib), d)) continue;
        std::string name = Trim(JsonValue(json, "name"));
        const std::string version = Trim(JsonValue(json, "driverVersion"));
        if (name.empty()) name = id;
        if (!version.empty() && name.find(version) == std::string::npos) name += " (" + version + ")";
        list.emplace_back(id, name);
    }
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return Lower(a.second) < Lower(b.second); });
    std::scoped_lock lock{S.lock};
    S.gpu_drivers = std::move(list);
    S.dirty = true;
}

// The game's driver from now on (empty: the system's), kept in settings.ini
void SetGpuDriver(const std::string& id) {
    {
        std::scoped_lock lock{S.lock};
        if (S.gpu_driver == id) return;
        S.gpu_driver = id;
        S.dirty = true;
    }
    RfIni::File file(Utf8(S.settings));
    file.SetString("native", "gpu_driver", id);
    if (!file.Save()) std::fprintf(stderr, "launcher: could not save the GPU driver setting\n");
    std::fprintf(stderr, "launcher: GPU driver for the game: %s\n", id.empty() ? "the system's" : id.c_str());
}

void GpuDriverNote(const std::string& note, bool bad) {
    std::scoped_lock lock{S.lock};
    S.gpu_driver_note = note;
    S.gpu_driver_bad = bad;
    S.dirty = true;
}

// When the launcher starts: the setting, what is installed, and what became of the game's last start with a driver
void ReadGpuDriver() {
    ScanGpuDrivers();
    std::string id = RfIni::File(Utf8(S.settings)).String("native", "gpu_driver", "");
    std::string name;
    {
        std::scoped_lock lock{S.lock};
        name = GpuDriverName(id);
        bool there = false;
        for (const auto& d : S.gpu_drivers) there = there || d.first == id;
        if (!there) id.clear();   // removed (or never installed): the system's
        S.gpu_driver = id;
    }
    const fs::path failed = S.user / "rf" / "gpu-driver-failed.txt";
    std::error_code e;
    if (fs::exists(failed, e)) {   // the game could not use it and took the system's (video.c)
        const std::string text = ReadText(failed);
        const auto nl = text.find('\n');
        const std::string which = Trim(text.substr(0, nl)), why = nl == std::string::npos ? "" : Trim(text.substr(nl + 1));
        fs::remove(failed, e);
        std::fprintf(stderr, "launcher: the game's last start could not use the GPU driver %s: %s\n", which.c_str(), why.c_str());
        if (!which.empty() && which == id) {
            SetGpuDriver("");
            GpuDriverNote("The game could not use " + name + " (" + why + ") and started with the system driver.", true);
            id.clear();   // (an end while opening the graphics after that was the system driver's: its safe level)
        }
    }
    if (S.game_ended_opening && !id.empty()) {   // ended inside the driver, as likely as not: no safe level for the system's
        video_forget_ended_opening();
        std::fprintf(stderr, "launcher: the game ended while opening the graphics with the GPU driver %s: the system's\n", id.c_str());
        SetGpuDriver("");
        GpuDriverNote("The game closed while opening the graphics with " + name + ", so it is back on the system driver.", true);
    }
}

// RfActivity's install, applied on the launcher's thread: the new driver chosen, or what went wrong
void ApplyInstalled() {
    std::string id, note;
    {
        std::scoped_lock lock{S.lock};
        if (!S.installed) return;
        S.installed = false;
        id = S.installed_id;
        note = S.installed_note;
    }
    if (id.empty()) {
        if (!note.empty()) GpuDriverNote(note, true);
        if (!note.empty()) std::fprintf(stderr, "launcher: GPU driver not installed: %s\n", note.c_str());
        return;
    }
    ScanGpuDrivers();
    std::string name;
    bool there = false;
    {
        std::scoped_lock lock{S.lock};
        name = GpuDriverName(id);
        for (const auto& d : S.gpu_drivers) there = there || d.first == id;
    }
    if (!there) {
        GpuDriverNote("That driver package could not be read after it was unpacked.", true);
        return;
    }
    std::fprintf(stderr, "launcher: GPU driver installed: %s (%s)\n", id.c_str(), name.c_str());
    SetGpuDriver(id);
    GpuDriverNote("Installed " + name + ". The game uses it from its next start.", false);
}

void RemoveGpuDriver(const std::string& id) {
    if (!GpuDriverId(id)) return;
    std::string name;
    {
        std::scoped_lock lock{S.lock};
        name = GpuDriverName(id);
    }
    std::error_code e;
    fs::remove_all(GpuDriverRoot() / FromUtf8(id), e);
    std::fprintf(stderr, "launcher: GPU driver %s removed%s\n", id.c_str(), e ? (": " + e.message()).c_str() : "");
    bool chosen;
    {
        std::scoped_lock lock{S.lock};
        chosen = S.gpu_driver == id;
    }
    if (chosen) SetGpuDriver("");
    ScanGpuDrivers();
    GpuDriverNote(e ? "Could not remove " + name + ": " + e.message() + "." : "Removed " + name + ".", static_cast<bool>(e));
}
#endif

#ifdef __ANDROID__
// ---- the user folder's place (#39, 2026-11-20: "a custom user folder to have the rom and the textures in the SD card
// instead of the internal storage") ----
// The Android app keeps user/ in its own folder on the phone's storage, or on the SD card once the player moves it
// there (android.c rf_android_root: the place chosen, read when the process starts). A move copies everything over
// with a progress bar, checks it, records the new place, removes the old copy, and starts the launcher again there
// (user_move.cpp); one that fails leaves everything where it was.
namespace UserMove = MSR::UserMove;

bool OnSd() {
    std::error_code e;
    const fs::path phone = FromUtf8(rf_android_phone_root());
    const bool same = fs::equivalent(S.root, phone, e);
    return e ? S.root.lexically_normal() != phone.lexically_normal() : !same;
}

std::string SizeText(std::uint64_t bytes) {
    char text[32];
    if (bytes >= (1ull << 30)) std::snprintf(text, sizeof text, "%.1f GB", bytes / 1073741824.0);
    else std::snprintf(text, sizeof text, "%.0f MB", bytes / 1048576.0 + 0.5);
    return text;
}

// at the launcher's start (its thread: the SD card's folder comes from Java)
void ReadPlace() {
    char sd[4096];
    rf_android_sd_root(sd, sizeof sd);
    const std::string missing = rf_android_root_missing();
    std::fprintf(stderr, "launcher: the user folder is on %s; SD card: %s%s%s\n", OnSd() ? "the SD card" : "the phone's storage",
                 sd[0] ? sd : "none", missing.empty() ? "" : "; the place chosen before is not there: ", missing.c_str());
    std::scoped_lock lock{S.lock};
    S.place_sd = sd;
    if (!missing.empty()) {
        S.place_note = "The SD card that held your user folder (" + missing + ") is not there, so the phone's storage is in "
                       "use. Put the card back and start the app again.";
        S.place_bad = true;
    }
    S.dirty = true;
}

// Move...: how much it is, then the player's confirmation
void AskPlace() {
    const bool sd = OnSd();
    {
        std::scoped_lock lock{S.lock};
        if (S.playing || S.place == Snapshot::Place::Moving || (!sd && S.place_sd.empty())) return;
    }
    const UserMove::Size size = UserMove::Measure(S.root);
    std::scoped_lock lock{S.lock};
    S.place = Snapshot::Place::Confirm;
    S.place_bad = false;
    S.place_note = "Move the user folder (" + SizeText(size.bytes) + ") to " + (sd ? "the phone's storage" : "the SD card") +
                   "? Your game file, native code, saves, settings and texture packs go with it. The launcher starts again "
                   "when it is done.";
    S.dirty = true;
}

void CancelPlace() {
    std::scoped_lock lock{S.lock};
    if (S.place != Snapshot::Place::Confirm) return;
    S.place = Snapshot::Place::Idle;
    S.place_note.clear();
    S.dirty = true;
}

void MovePlace() {
    const fs::path from = S.root;
    fs::path to;
    {
        std::scoped_lock lock{S.lock};
        if (S.playing || S.place != Snapshot::Place::Confirm) return;
        to = OnSd() ? FromUtf8(rf_android_phone_root()) : FromUtf8(S.place_sd);
        S.place = Snapshot::Place::Moving;
        S.place_progress = 0.f;
        S.place_note = "Copying...";
        S.dirty = true;
    }
    rf_settings_save();   // as they are now: they go with it, and nothing is written to the old place after
    std::fprintf(stderr, "launcher: moving the user folder from %s to %s\n", Utf8(from).c_str(), Utf8(to).c_str());
    if (S.place_worker.joinable()) S.place_worker.join();
    S.place_worker = std::thread([from, to] {
        fs::path aside;
        std::string error = UserMove::Move(from, to, [](std::uint64_t done, std::uint64_t total) {
            std::scoped_lock lock{S.lock};
            S.place_progress = total ? static_cast<float>(static_cast<double>(done) / static_cast<double>(total)) : 0.f;
            S.place_note = "Copying: " + SizeText(done) + " of " + SizeText(total) + ".";
            S.dirty = true;
        }, &aside);
        if (error.empty() && rf_android_set_root(Utf8(to).c_str()) != 0) {
            UserMove::Undo(to, aside);
            error = "The new place could not be recorded, so the user folder stays where it was.";
        }
        std::string left;
        if (error.empty()) left = UserMove::Remove(from);
        std::fprintf(stderr, "launcher: the move %s%s%s%s\n", error.empty() ? "is done" : "failed: ", error.c_str(),
                     aside.empty() ? "" : ("; a user folder already there was set aside as " + Utf8(aside)).c_str(),
                     left.empty() ? "" : ("; " + left).c_str());
        std::scoped_lock lock{S.lock};
        S.dirty = true;
        S.place_progress = -1.f;
        if (!error.empty()) {
            S.place = Snapshot::Place::Failed;
            S.place_note = error;
            S.place_bad = true;
            return;
        }
        S.place_restart = true;   // the window closes and the launcher starts again, in the new place
        S.quit = true;
    });
}
#endif

#ifdef __ANDROID__
void SetGame(const std::string& path);
// ---- file picks ----
// the game file and the recomp-android folder a PC made, chosen with the system's pickers wherever they are on the
// phone; RfActivity copies them in (FilePicks.java), as many phones' file managers don't show Android/data, where
// they had to be put by hand. The game file comes as <name>.part, named once it is known to be the game.
void PickFiles(int which) {
    {
        std::scoped_lock lock{S.lock};
        if (S.pick || S.picked || S.playing || S.place == Snapshot::Place::Moving) return;
        S.pick_note[which - 1].clear();
        S.dirty = true;
    }
    const std::string into = Utf8(which == 2 ? S.user / "rf" / CodeFolder : S.user);
    rf_android_pick_files(which + 1, into.c_str());
}
void ApplyPicked() {   // (on the launcher's thread)
    int which;
    std::string path, note;
    {
        std::scoped_lock lock{S.lock};
        if (!(which = S.picked)) return;
        S.picked = S.pick = 0;
        S.pick_progress = -1.f;
        path = S.picked_path;
        note = S.picked_note;
        S.dirty = true;
        if (path.empty() && note.empty()) return;   // (closed without a choice)
    }
    bool bad = path.empty();
    if (!bad && which == 1) {
        const fs::path part = FromUtf8(path), file = part.parent_path() / part.stem();   // (<name>.part)
        const std::string name = Utf8(file.filename()), problem = CheckGame(path);
        std::error_code e;
        if (!problem.empty()) {
            fs::remove(part, e);
            note = name + ": " + problem;
            bad = true;
        } else {
            fs::rename(part, file, e);
            note = e ? "Could not name the copy " + name + ": " + e.message() + "." : name + " is copied into the user folder.";
            bad = static_cast<bool>(e);
        }
        if (!bad) SetGame(Utf8(file));
    } else if (!bad) {
        CheckCode();
        note = "The native code is copied into the user folder.";
    }
    std::fprintf(stderr, "launcher: %s chosen: %s\n", which == 1 ? "a game file" : "the native code's folder", note.c_str());
    std::scoped_lock lock{S.lock};
    S.pick_note[which - 1] = note;
    S.pick_bad[which - 1] = bad;
    S.dirty = true;
}
#endif

void SetGame(const std::string& path) {
    const std::string p = Trim(path);
    WriteText(S.user / "rf" / "game-path.txt", p + "\n");
    std::scoped_lock lock{S.lock};
    S.game = p;
    S.game_note = CheckGame(p, &S.game_region);
    S.dirty = true;
}

// ---- the build (a worker thread) ----
bool RunTool(const std::vector<std::string>& argv, const std::function<void(const std::string&)>& line = {},
             const fs::path& watch = {}, std::uint64_t watch_total = 0, const std::string& what = {}) {
    std::string cmd;
    for (const auto& a : argv) cmd += (cmd.empty() ? "" : " ") + a;
    Log("\n> " + cmd + "\n");
    Child c;
    const bool captured = !watch.empty() ? false : true;
    if (!Spawn(argv, KitFolder(), captured, captured ? fs::path{} : S.user / "rf" / "recomp-build.log", true, c)) {
        Log("could not start\n");
        return false;
    }
    {
        std::scoped_lock lock{S.lock};
        S.tool = c;
    }
    int code;
    if (captured) {
        ReadLines(c, [&](const std::string& text) {
            if (text.rfind("@progress", 0) != 0) Log(text + "\n");
            if (line) line(text);
        });
        code = Poll(c, true);
    } else {   // a download: its size as the progress
        while ((code = Poll(c, false)) == -1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            std::error_code e;
            const std::uint64_t size = fs::exists(watch, e) ? fs::file_size(watch, e) : 0;
            if (watch_total) Status("Downloading " + what + ": " + std::to_string(size >> 20) + " of " +
                                    std::to_string(watch_total >> 20) + " MB", static_cast<float>(size) / static_cast<float>(watch_total));
            else Status("Downloading " + what + ": " + std::to_string(size >> 20) + " MB");
        }
    }
    {
        std::scoped_lock lock{S.lock};
        S.tool = Child{};
    }
    Close(c);
    Log("(exit " + std::to_string(code) + ")\n");
    return code == 0;
}

bool Canceled() {
    std::scoped_lock lock{S.lock};
    return S.cancel;
}

std::string SystemPython() {
#if defined(_WIN32) || defined(__APPLE__)
    return {};   // macOS: /usr/bin/python3 may be the stub that asks to install the developer tools
#else
    for (const char* name : {"python3", "python"}) {
        Child c;
        if (!Spawn({name, "-I", "-c", "import sys, lzma, zipfile, tarfile, concurrent.futures; sys.exit(0 if sys.version_info >= (3, 8) else 1)"},
                   {}, false, {}, true, c)) continue;
        const int code = Poll(c, true);
        Close(c);
        if (code == 0) return name;
    }
    return {};
#endif
}

bool KitReady(std::string& python) {
    const std::string kit = ReadText(KitFolder() / "kit.json");
    python = JsonValue(kit, "python");
    std::error_code e;
#ifdef _WIN32
    const fs::path zig = KitFolder() / "zig" / "zig.exe";
    if (!python.empty() && !fs::is_regular_file(FromUtf8(python), e)) return false;
#else
    const fs::path zig = KitFolder() / "zig" / "zig";
#endif
    return JsonValue(kit, "kit") == std::to_string(KitVersion) && !python.empty() && fs::is_regular_file(zig, e) &&
           fs::is_directory(KitFolder() / "site" / "capstone", e);
}

enum class Target { Here, Android, Switch };   // what a build is for: this PC's recomp-force, the Android app, the Switch

std::string Fail(const std::string& why) {
    Log("\n=== failed: " + why + "\n");
    return why;
}

// downloads the kit if needed, then runs build_module.py; "" when it succeeded, else what failed. For the Android app
// (--target android-arm64, into user/rf/recomp-android/) or the Switch (switch-arm64, recomp-switch/), the PC's own is
// left as it is.
std::string Build(const std::string& game, Target target) {
    const fs::path scripts = Scripts();
    if (scripts.empty()) return Fail("The recompiler is missing from this installation (the recomp folder).");
    std::error_code e;
    fs::create_directories(KitFolder(), e);
    Log("\n=== recomp-force " RF_NATIVE_VERSION ": the native code from " + game + "\n");
    std::string python;
    if (!KitReady(python)) {
        const fs::path downloads = KitFolder() / "downloads";
        fs::create_directories(downloads, e);
        python = SystemPython();
        for (const Download& d : Downloads) {
            const bool is_python = std::strncmp(d.file, "python", 6) == 0;
            if (is_python && !python.empty()) continue;   // the system's will do (Linux)
            const fs::path file = downloads / d.file;
            if (!(fs::exists(file, e) && Sha256(file) == d.sha256)) {
                const std::string curl = SystemTool("curl");
                if (curl.empty()) return Fail("Downloading needs curl, which this system does not have.");
                fs::remove(file, e);
                Status(std::string("Downloading ") + d.what, d.size ? 0.f : -1.f);
                if (!RunTool({curl, "-sSfL", "--retry", "2", "--connect-timeout", "30", "-o", Utf8(file), d.url}, {},
                             file, d.size, d.what)) {
                    if (Canceled()) return "Canceled.";
                    return Fail(std::string("The ") + d.what + " download failed. Check the internet connection.");
                }
                const std::string actual = Sha256(file);
                if (actual != d.sha256) {
                    fs::remove(file, e);
                    return Fail(std::string("The ") + d.what + " download is not the expected file (SHA-256 " + actual.substr(0, 16) + "...).");
                }
            }
            if (Canceled()) return "Canceled.";
            if (is_python) {
                const fs::path target = KitFolder() / "python";
                fs::remove_all(target, e);
                if (e) Log("python: the old folder could not be removed: " + e.message() + " (is a python.exe from it still running?)\n");
                fs::create_directories(target, e);
                const std::string tar = SystemTool("tar");
                if (tar.empty()) return Fail("Unpacking needs tar, which this system does not have.");
                Status("Unpacking Python");
                std::vector<std::string> args{tar, "-xf", Utf8(file), "-C", Utf8(target)};
#ifndef _WIN32
                args.push_back("--strip-components=1");
#endif
                bool unpacked = RunTool(args);
#ifdef _WIN32
                // #47: Windows' tar.exe failing where the zip is sound and PowerShell's Expand-Archive unpacks it (tar
                // reads its arguments in the system's code page: a folder name outside it reaches it mangled). Expand-Archive
                // takes them as they are. Its output and tar's are in recomp-build.log.
                const std::string ps = SystemTool("WindowsPowerShell\\v1.0\\powershell");
                if (!unpacked && !ps.empty() && !Canceled()) {
                    auto quoted = [](std::string s) {   // a PowerShell single-quoted string
                        for (std::size_t i = 0; (i = s.find('\'', i)) != std::string::npos; i += 2) s.insert(i, 1, '\'');
                        return "'" + s + "'";
                    };
                    Status("Unpacking Python (again, with PowerShell)");
                    unpacked = RunTool({ps, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command",
                                        "$ProgressPreference = 'SilentlyContinue'; $ErrorActionPreference = 'Stop'; Expand-Archive -LiteralPath " +
                                            quoted(Utf8(file)) + " -DestinationPath " + quoted(Utf8(target)) + " -Force"});
                }
#endif
                if (!unpacked) return Fail("Python could not be unpacked.");
#ifdef _WIN32
                python = Utf8(target / "python.exe");
#else
                python = Utf8(target / "bin" / "python3");
#endif
            }
        }
        Status("Unpacking the build tools");
        if (!RunTool({python, "-I", "-B", Utf8(scripts), "--setup-kit", Utf8(KitFolder()), "--zig-archive",
                      Utf8(downloads / ZigArchive), "--wheel", Utf8(downloads / "capstone.whl")}))
            return Fail("The build tools could not be unpacked.");
        WriteText(KitFolder() / "kit.json", "{\n \"kit\": " + std::to_string(KitVersion) + ",\n \"python\": \"" + JsonEscape(python) + "\"\n}\n");
        fs::remove_all(downloads, e);
    }
    if (Canceled()) return "Canceled.";
    Status("Starting the recompiler");
    std::string dump = game;   // a compressed game file: the start of its image, decompressed (WriteImageStart)
    const fs::path image_start = S.user / "rf" / "recomp-image-start.cci";
    fs::remove(image_start, e);
    if (DumpFile* d = dump_open(game.c_str())) {
        std::string error;
        if (dump_compressed(d)) {
            Status("Reading the compressed game file");
            error = WriteImageStart(d, image_start);
            dump = Utf8(image_start);
        }
        dump_close(d);
        if (!error.empty()) return Fail(error);
    }
    struct Remove {
        fs::path p;
        ~Remove() { std::error_code ignored; fs::remove(p, ignored); }
    } remove_after{image_start};
    unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
    if (const char* j = std::getenv("RF_BUILD_JOBS"); j && std::atoi(j) > 0) jobs = static_cast<unsigned>(std::atoi(j));
    std::vector<std::string> args{python, "-I", "-B", Utf8(scripts), "--dump", dump, "--user", Utf8(S.user), "--kit",
                                  Utf8(KitFolder()), "--jobs", std::to_string(jobs), "--port-version", RF_NATIVE_VERSION};
    if (target != Target::Here) {
        args.push_back("--target");
        args.push_back(target == Target::Switch ? "switch-arm64" : "android-arm64");
    }
    for (const auto& entry : fs::directory_iterator(S.user / "rf", e)) {   // code an earlier run had to interpret
        const std::string name = Utf8(entry.path().filename());
        if (name.rfind("recomp-jit-entries-core", 0) == 0 && name.size() > 4 && name.compare(name.size() - 4, 4, ".txt") == 0) {
            args.push_back("--extra");
            args.push_back(Utf8(entry.path()));
        }
    }
    std::string error;
    const bool ok = RunTool(args, [&](const std::string& line) {
        int a, b;
        char text[512];
        if (std::sscanf(line.c_str(), "@step %d %d %511[^\n]", &a, &b, text) == 3) {
            Status("Step " + std::to_string(a) + " of " + std::to_string(b) + ": " + text);
        } else if (std::sscanf(line.c_str(), "@progress %d %d", &a, &b) == 2 && b > 0) {
            Status("Step 4 of 5: Compiling, " + std::to_string(a) + " of " + std::to_string(b) + " files",
                   static_cast<float>(a) / static_cast<float>(b));
        } else if (line.rfind("@error ", 0) == 0) {
            error = line.substr(7);
        }
    });
    if (Canceled()) return "Canceled.";
    if (!ok) return Fail(error.empty() ? "The recompiler stopped with an error: see user/rf/recomp-build.log." : error);
    Log("\n=== done\n");
    return {};
}

void StartBuild(Target target) {
#if defined(__ANDROID__) || defined(__SWITCH__)
    return;   // built on a PC (Build for Android, Build for Switch there)
#endif
    const bool elsewhere = target != Target::Here;
    std::string game;
    {
        std::scoped_lock lock{S.lock};
        if (S.building || S.game.empty() || !S.game_note.empty() || S.update == Snapshot::Update::Working) return;
        S.building = true;
        S.cancel = false;
        S.code_before = S.code;
        S.code = Code::Building;
        S.code_note = target == Target::Android ? "Starting the Android build" : target == Target::Switch ? "Starting the Switch build" : "Starting";
        S.progress = -1.f;
        S.dirty = true;
        game = S.game;
    }
    if (S.worker.joinable()) S.worker.join();
    S.worker = std::thread([game, target, elsewhere] {
        const auto started = std::chrono::steady_clock::now();
        const std::string error = Build(game, target);
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
        const std::string took = std::to_string(seconds / 60) + " min " + std::to_string(seconds % 60) + " s";
        {
            std::scoped_lock lock{S.lock};
            S.building = false;
            S.progress = -1.f;
            if (elsewhere) {   // the PC's native code as it was; this build's result below the buttons
                S.code = S.code_before;
                S.code_note.clear();
                const bool nx = target == Target::Switch;
                S.elsewhere_note = !error.empty() ? std::string(nx ? "The Switch build failed: " : "The Android build failed: ") + error
                    : nx ? "Built in " + took + ": copy the folder user/rf/recomp-switch to the SD card's " +
                               "switch/recomp-force/user/rf folder, with your game file in switch/recomp-force/user."
                         : "Built in " + took + ": copy the folder user/rf/recomp-android into the Android app's user/rf folder.";
            } else {
                S.code = error.empty() ? Code::Ready : Code::Failed;
                S.code_note = error.empty() ? "Built in " + took + "." : error;
            }
            S.dirty = true;
        }
        if (error.empty() || elsewhere) CheckCode();
    });
}

void CancelBuild() {
    std::scoped_lock lock{S.lock};
    if (!S.building) return;
    S.cancel = true;
    Kill(S.tool);
}

// ---- the file dialog ----
bool CanBrowse() {
#if defined(_WIN32) || defined(__APPLE__)
    return true;
#elif defined(__ANDROID__)
    return true;   // the system's picker (PickFiles); a game file put in the user folder is found there too (FindGame)
#elif defined(__SWITCH__)
    return false;   // the game file is found in the user folder (FindGame)
#else
    return std::system("command -v zenity >/dev/null 2>&1 || command -v kdialog >/dev/null 2>&1") == 0;
#endif
}

#ifdef _WIN32
HWND DialogOwner() {   // the launcher's window, so the dialog stays in front of it
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    return video_window() && SDL_GetWindowWMInfo(video_window(), &info) ? info.info.win.window : nullptr;
}
#endif

std::string Browse(const std::string& current) {
#ifdef _WIN32
    wchar_t file[4096] = L"";
    const std::wstring start = Wide(current);
    if (!start.empty() && start.size() < 4095) std::wcscpy(file, start.c_str());
    OPENFILENAMEW of{};
    of.lStructSize = sizeof of;
    of.hwndOwner = DialogOwner();
    of.lpstrFilter = L"3DS game dumps (*.3ds, *.cci, *.cxi, *.zcci, *.zcxi)\0*.3ds;*.cci;*.cxi;*.zcci;*.zcxi\0All files\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = 4096;
    of.lpstrTitle = L"Metroid Prime: Federation Force (USA, Europe or Japan), decrypted";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&of) ? Narrow(file) : std::string{};
#elif defined(__APPLE__)
    // the system's open panel, through AppleScript (osascript comes with macOS); empty when canceled
    const auto quote = [](const std::string& text) {   // an AppleScript string literal
        std::string q = "\"";
        for (char c : text) q += c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
        return q + "\"";
    };
    std::string script = "POSIX path of (choose file with prompt " + quote("Metroid Prime: Federation Force (USA, Europe or Japan), decrypted") +
                         " of type {\"3ds\", \"cci\", \"cxi\", \"zcci\", \"zcxi\"}";
    std::error_code e;
    const fs::path folder = FromUtf8(current).parent_path();
    if (!current.empty() && fs::is_directory(folder, e)) script += " default location (POSIX file " + quote(Utf8(folder)) + ")";
    script += ")";
    Child c;
    if (!Spawn({"/usr/bin/osascript", "-e", script}, {}, true, {}, true, c)) return {};
    std::string out;
    ReadLines(c, [&](const std::string& line) { if (out.empty()) out = line; });
    const int code = Poll(c, true);
    Close(c);
    return code == 0 ? Trim(out) : std::string{};
#elif defined(__SWITCH__)
    (void)current;
    return {};   // no file dialog on the Switch: the game file is found in the user folder (FindGame)
#else
    (void)current;
    const char* cmd = std::system("command -v zenity >/dev/null 2>&1") == 0
        ? "env -u LD_LIBRARY_PATH zenity --file-selection --title='Metroid Prime: Federation Force (USA, Europe or Japan), decrypted' "
          "--file-filter='3DS game dumps | *.3ds *.cci *.cxi *.zcci *.zcxi' --file-filter='All files | *' 2>/dev/null"
        : "env -u LD_LIBRARY_PATH kdialog --getopenfilename . '*.3ds *.cci *.cxi *.zcci *.zcxi' 2>/dev/null";
    FILE* p = popen(cmd, "r");
    if (!p) return {};
    char buf[4096];
    std::string out;
    while (std::fgets(buf, sizeof buf, p)) out += buf;
    pclose(p);
    return Trim(out);
#endif
}

// A folder, chosen with the system's dialog ("" when canceled). Windows: the shell's folder picker (COM, on this
// thread: SDL's window thread, already a single-threaded apartment); macOS: AppleScript's choose folder; Linux: zenity
// or kdialog, as Browse.
std::string BrowseFolder(const char* title) {
#ifdef _WIN32
    std::string out;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                   reinterpret_cast<void**>(&dialog)))) {
        FILEOPENDIALOGOPTIONS options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
        const std::wstring wide = Wide(title);
        dialog->SetTitle(wide.c_str());
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->Show(DialogOwner())) && SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                out = Narrow(path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
        dialog->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return out;
#elif defined(__APPLE__)
    // the system's folder panel, through AppleScript, as Browse; empty when canceled
    std::string script = "POSIX path of (choose folder with prompt \"";
    for (const char* c = title; *c; ++c) script += *c == '"' || *c == '\\' ? std::string("\\") + *c : std::string(1, *c);
    script += "\")";
    Child c;
    if (!Spawn({"/usr/bin/osascript", "-e", script}, {}, true, {}, true, c)) return {};
    std::string out;
    ReadLines(c, [&](const std::string& line) { if (out.empty()) out = line; });
    const int code = Poll(c, true);
    Close(c);
    return code == 0 ? Trim(out) : std::string{};
#elif defined(__SWITCH__)
    (void)title;
    return {};
#else
    const std::string t = title;
    const std::string cmd = std::system("command -v zenity >/dev/null 2>&1") == 0
        ? "env -u LD_LIBRARY_PATH zenity --file-selection --directory --title='" + t + "' 2>/dev/null"
        : "env -u LD_LIBRARY_PATH kdialog --title '" + t + "' --getexistingdirectory ~ 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return {};
    char buf[4096];
    std::string out;
    while (std::fgets(buf, sizeof buf, p)) out += buf;
    pclose(p);
    return Trim(out);
#endif
}

void OpenFolder(const fs::path& dir) {
    std::error_code e;
    fs::create_directories(dir, e);
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__ANDROID__) || defined(__SWITCH__)
    (void)dir;   // the overlay shows the folder instead
#else
    Child c;
#ifdef __APPLE__
    if (Spawn({"/usr/bin/open", Utf8(dir)}, {}, false, {}, true, c)) std::thread([c]() mutable { Poll(c, true); Close(c); }).detach();
#else
    if (Spawn({"xdg-open", Utf8(dir)}, {}, false, {}, true, c)) std::thread([c]() mutable { Poll(c, true); Close(c); }).detach();
#endif
#endif
}

// ---- saves: brought from a 3DS backup or another emulator ----
// Samus Returns keeps its three files (A, B, C) in one save archive: profile0, profile1 and profile2, each holding
// samus.bmssv, common.bmssv and pkprfl.bmssv. They are the game's own files, kept as they are everywhere: Azahar,
// Citra and Lime3DS in sdmc/Nintendo 3DS/<0...>/<0...>/title/00040000/001bb200/data/00000001/ (beside a
// 00000001.metadata, the archive's format, which is not needed here), Checkpoint and JKSM in their backups' folders,
// and the game here in <user>/native-save/recomp-force/savedata/ (fs.c, $PWR_SAVE_DIR). Import saves... looks under the folder the
// player chooses for one holding profileN folders, 12 folders deep at most (a worker thread), and offers the first:
// this game's title folder first, then an installation's saves before its save-backups, then the newest; when there
// are none there, the user folder it is in is searched (an emulator's empty save folder in recomp-force 1.x, whose saves
// were in its native-save folder). Once the player confirms, a copy of that folder takes the place of
// the saves here, which go to <user>/rf/save-backups/<date-time>/ first. Only before the game starts (the launcher is
// hidden while it runs), as the emulator-based build's launcher did (its src/rf/saves.cpp).
struct FoundSave {
    fs::path folder;                 // holds the profileN folders
    int files = 0;                   // profileN folders with the game's files
    fs::file_time_type modified = fs::file_time_type::min();   // the newest file (libstdc++'s file_clock starts in
                                                               // 2174: today is negative, below a zero time_point)
    bool this_game = false;          // under the game's title folder (OwnTitles)
    bool backup = false;             // in a launcher's save-backups folder: saves an import replaced
};

// the game's title folder, in lower case: an emulator's and Checkpoint's, of the USA, the European and the Japanese release (the saves are alike)
constexpr const char* OwnTitles[] = {"0016e300", "00175200", "0016ce00", "0x016e3", "0x01752", "0x016ce"};

fs::path SaveFolder() {   // where the game keeps its saves, from the same working folder (main.c, fs.c)
    const char* dir = std::getenv("PWR_SAVE_DIR");
    std::error_code e;
    return fs::absolute((dir && *dir ? FromUtf8(dir) : fs::path(rf_save_default())) / "savedata", e);
}

// A path to compare: whole, with the system's separators (and in lower case on Windows), no separator at the end
std::string PathKey(const fs::path& p) {
    std::error_code e;
    fs::path full = fs::weakly_canonical(p, e);
    if (e || full.empty()) full = fs::absolute(p, e);
    std::string s = Utf8(full.make_preferred());
#ifdef _WIN32
    s = Lower(s);
#endif
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    return s;
}
bool Inside(const fs::path& p, const fs::path& dir) {
    const std::string a = PathKey(p), b = PathKey(dir);
    return a == b || (a.size() > b.size() && !a.compare(0, b.size(), b) && (a[b.size()] == '/' || a[b.size()] == '\\'));
}

std::string LocalTime(std::time_t t, const char* format) {
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    return std::strftime(buf, sizeof buf, format, &tm) ? buf : "";
}
std::time_t TimeOf(fs::file_time_type t) {   // file_clock to the system's (file_clock::to_sys is not everywhere yet)
    using namespace std::chrono;
    return system_clock::to_time_t(system_clock::now() +
                                   duration_cast<system_clock::duration>(t - fs::file_time_type::clock::now()));
}

// The save in `folder`: the game's profile1.sav to profile3.sav there (files 0: none). (Until 0.0.3 this looked for Samus
// Returns' files, from the port this one started as, so an import never found any.)
bool OwnSaveFile(const std::string& name) {   // (in lower case)
    return name.size() == 12 && !name.compare(0, 7, "profile") && std::isdigit(static_cast<unsigned char>(name[7])) && !name.compare(8, 4, ".sav");
}
FoundSave SaveAt(const fs::path& folder) {
    FoundSave save{folder};
    constexpr auto skip = fs::directory_options::skip_permission_denied;
    std::error_code e;
    for (fs::directory_iterator it(folder, skip, e), end; !e && it != end; it.increment(e)) {
        std::error_code r;
        if (!OwnSaveFile(Lower(Utf8(it->path().filename()))) || !it->is_regular_file(r)) continue;
        save.files++;
        save.modified = std::max(save.modified, it->last_write_time(r));
    }
    return save;
}

// Samus Returns saves under `start`, at any depth up to 12 folders (20000 folders at most, so choosing a whole drive
// cannot take long): this game's title first, then saves in use before backups, then the newest. Never the saves here.
std::vector<FoundSave> FindSaves(const fs::path& start) {
    constexpr int MaxFolders = 20000, MaxDepth = 12;
    const fs::path own = SaveFolder().parent_path();   // native-save/recomp-force: the saves here, and an import's leftovers there
    std::vector<FoundSave> found;
    const auto add = [&](FoundSave save) {
        if (Inside(save.folder, own)) return;
        const std::string where = Lower(Utf8(save.folder));
        save.this_game = std::any_of(std::begin(OwnTitles), std::end(OwnTitles), [&](const char* id) { return where.find(id) != std::string::npos; });
        save.backup = where.find("save-backups") != std::string::npos;
        found.push_back(std::move(save));
    };
    std::vector<std::pair<fs::path, int>> pending{{start, 0}};
    for (int visited = 0; !pending.empty() && visited < MaxFolders; ++visited) {
        const auto [folder, depth] = pending.back();
        pending.pop_back();
        if (FoundSave save = SaveAt(folder); save.files > 0) {
            add(std::move(save));
            continue;   // a save holds no other saves
        }
        if (depth >= MaxDepth) continue;
        std::error_code e;
        for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied, e), end; !e && it != end;
             it.increment(e)) {
            std::error_code d;
            if (it->is_directory(d) && !it->is_symlink(d)) pending.emplace_back(it->path(), depth + 1);
        }
    }
    if (found.empty()) {   // a folder inside a save (profile0, as the dialog left it chosen): the save around it
        fs::path folder = start;
        for (int level = 0; level < 3 && folder.has_relative_path(); ++level) {
            folder = folder.parent_path();
            if (FoundSave save = SaveAt(folder); save.files > 0) {
                add(std::move(save));
                break;
            }
        }
    }
    std::stable_sort(found.begin(), found.end(), [](const FoundSave& a, const FoundSave& b) {
        if (a.this_game != b.this_game) return a.this_game;
        if (a.backup != b.backup) return b.backup;   // backups keep their files' times: a test file can be the newest
        return a.modified > b.modified;
    });
    return found;
}

// The user folder `folder` is in: the nearest folder above it with an sdmc folder (an emulator's, recomp-force 1.x's) or a
// native-save folder (recomp-force's) in it; empty when there is none
fs::path UserFolderOf(const fs::path& folder) {
    fs::path at = folder;
    for (int level = 0; level < 12 && at.has_relative_path(); ++level) {
        at = at.parent_path();
        std::error_code e, f;
        if (fs::is_directory(at / "sdmc", e) || fs::is_directory(at / "native-save", f)) return at;
    }
    return {};
}

// Import saves...'s search: under `start`; when none are there, in the user folder `start` is in, which `around` then
// names. An emulator's save folder can be empty while its installation keeps the saves elsewhere: recomp-force 1.x running
// without the emulator kept them in user/native-save/savedata, not in user/sdmc/.../001bb200/data/00000001.
std::vector<FoundSave> SavesFor(const fs::path& start, fs::path& around) {
    around.clear();
    std::vector<FoundSave> found = FindSaves(start);
    if (found.empty()) {
        if (const fs::path user = UserFolderOf(start); !user.empty() && !(found = FindSaves(user)).empty()) around = user;
    }
    return found;
}

// A copy of the saves in `from` in place of the ones here. The current ones go to <user>/rf/save-backups/<date-time>/
// first (`backup`: that folder, empty when there were none). "" when done; on failure the saves stay as they were.
std::string ImportSaves(const fs::path& from, fs::path& backup) {
    backup.clear();
    const fs::path target = SaveFolder();
    fs::path staging = target, previous = target;
    staging += ".import";
    previous += ".previous";
    std::error_code e;
    fs::remove_all(staging, e);
    fs::remove_all(previous, e);
    // copied beside the saves first, so a failed copy changes nothing
    e.clear();
    fs::create_directories(staging, e);
    if (!e) fs::copy(from, staging, fs::copy_options::recursive, e);
    if (e) {
        const std::string why = e.message();
        fs::remove_all(staging, e);
        return "Could not copy the saves (" + why + ").";
    }
    bool current = false;   // saves here (the folder may be there, empty)
    if (fs::is_directory(target, e)) current = fs::directory_iterator(target, e) != fs::directory_iterator();
    if (current) {
        const fs::path backups = S.user / "rf" / "save-backups";
        const std::string stamp = LocalTime(std::time(nullptr), "%Y-%m-%d_%H-%M-%S");
        backup = backups / stamp;
        for (int n = 2; fs::exists(backup, e); ++n) backup = backups / (stamp + "_" + std::to_string(n));
        e.clear();
        fs::create_directories(backup, e);
        if (!e) fs::copy(target, backup / "savedata", fs::copy_options::recursive, e);
        if (e) {
            const std::string why = e.message();
            fs::remove_all(staging, e);
            backup.clear();
            return "Could not back up the current saves (" + why + ").";
        }
        fs::rename(target, previous, e);
        if (e) {
            fs::remove_all(staging, e);
            return "Could not replace the saves in " + Utf8(fs::path(target).make_preferred()) +
                   ". Is a window open on that folder?";
        }
    } else {
        fs::remove(target, e);   // an empty folder, if any
    }
    e.clear();
    fs::create_directories(target.parent_path(), e);
    e.clear();
    fs::rename(staging, target, e);
    if (e) {
        std::error_code r;
        if (current) fs::rename(previous, target, r);
        fs::remove_all(staging, r);
        return "Could not move the imported saves into place (" + e.message() + ").";
    }
    fs::remove_all(previous, e);
    return {};
}

// Import saves...: the folder dialog, then the search on a worker thread; the overlay asks for the confirmation
void ChooseSaves() {
    {
        std::scoped_lock lock{S.lock};
        if (S.playing || S.saves == Snapshot::Saves::Searching) return;
    }
    const std::string chosen = BrowseFolder("Select the folder with your Federation Force saves");
    if (chosen.empty()) return;
    std::fprintf(stderr, "launcher: saves: looking in %s\n", chosen.c_str());
    {
        std::scoped_lock lock{S.lock};
        S.saves = Snapshot::Saves::Searching;
        S.saves_from.clear();
        S.saves_detail.clear();
        S.saves_note = "Looking for saves in " + chosen + "...";
        S.dirty = true;
    }
    if (S.saves_worker.joinable()) S.saves_worker.join();
    S.saves_worker = std::thread([chosen] {
        fs::path around;
        const std::vector<FoundSave> found = SavesFor(FromUtf8(chosen), around);
        std::scoped_lock lock{S.lock};
        S.dirty = true;
        if (found.empty()) {
            std::fprintf(stderr, "launcher: saves: none found\n");
            S.saves = Snapshot::Saves::Failed;
            S.saves_note = "No Federation Force saves were found in " + chosen + ". Choose a Checkpoint or JKSM backup "
                           "of the game, or the folder of a 3DS emulator (Citra, Lime3DS, Azahar) that has played it.";
            return;
        }
        const FoundSave& save = found.front();
        std::fprintf(stderr, "launcher: saves: %d in %s (%zu found)\n", save.files, Utf8(save.folder).c_str(), found.size());
        S.saves = Snapshot::Saves::Confirm;
        S.saves_from = save.folder;
        S.saves_note.clear();
        S.saves_detail = around.empty() ? std::string{}
            : "There are none in the folder you chose: these are from the user folder it is in, " +
                  Utf8(fs::path(around).make_preferred()) + ". ";
        S.saves_detail += std::to_string(save.files) + (save.files == 1 ? " save file" : " save files") +
                          ", last saved " + LocalTime(TimeOf(save.modified), "%Y-%m-%d %H:%M") + ".";
        if (found.size() == 2) {
            S.saves_detail += " Another save folder is there too: to import it instead, choose its folder.";
        } else if (found.size() > 2) {
            S.saves_detail += " " + std::to_string(found.size() - 1) +
                              " other save folders are there too: to import one of them, choose its folder.";
        }
    });
}

void ConfirmSaves() {
    fs::path from;
    {
        std::scoped_lock lock{S.lock};
        if (S.playing || S.saves != Snapshot::Saves::Confirm) return;
        from = S.saves_from;
    }
    fs::path backup;
    const std::string error = ImportSaves(from, backup);
    std::fprintf(stderr, "launcher: saves: import from %s: %s\n", Utf8(from).c_str(), error.empty() ? "done" : error.c_str());
    std::scoped_lock lock{S.lock};
    S.saves = error.empty() ? Snapshot::Saves::Done : Snapshot::Saves::Failed;
    S.saves_note = !error.empty() ? error
        : backup.empty()          ? "Saves imported."
                                  : "Saves imported. The previous ones are in " + Utf8(backup.make_preferred()) + ".";
    S.saves_from.clear();
    S.saves_detail.clear();
    S.dirty = true;
}

void CancelSaves() {
    std::scoped_lock lock{S.lock};
    if (S.saves != Snapshot::Saves::Confirm) return;
    S.saves = Snapshot::Saves::Idle;
    S.saves_from.clear();
    S.saves_detail.clear();
    S.saves_note.clear();
    S.dirty = true;
}

// ---- updates: a newer release, downloaded and put in place of this installation's own files ----
// The releases of RF_UPDATE_REPO on GitHub (native/CMakeLists.txt; public releases), each with the packages
// tools/package makes: recomp-force-<version>-windows-x64.zip (the program, its libraries and recomp/, in one folder),
// recomp-force-<version>-x86_64.AppImage, recomp-force-<version>-aarch64.AppImage and recomp-force-<version>-macos-arm64.zip (recomp-force.app). The launcher looks
// when it starts and offers the newest release above its own
// version that has this system's package (pre-releases too). Update downloads it, checks its SHA-256 against the
// release's digest, and then
//   - Windows: unpacks it (tar) into user/rf/update/; each file it has goes where the installation has it: the old one
//     renamed to <name>.updating-old (a running program and its libraries can be renamed, not overwritten), the new one
//     copied in; recomp/'s files the package no longer has are retired the same way; any failure puts the old files
//     back. The new program starts and deletes the old files.
//   - Linux: writes the new AppImage beside the running one and renames it over it (the same path: shortcuts, Steam's
//     too, keep working), then runs it in this process's place.
//   - macOS: unpacks the zip (ditto) into user/rf/update/, renames the running app to <name>.app.updating-old, moves
//     the new one to its place (the same path), then runs it in this process's place; it deletes the old app. Any
//     failure puts the old app back. An app macOS runs from a read-only copy (App Translocation: opened where the
//     download unpacked, not moved) cannot be updated: the release's page is offered instead.
// The user folder is never touched: saves, settings, mods, the game file and the native code built from it, which
// stays valid unless the new version changes aot_runtime.h (CheckCode then asks for a rebuild). RF_UPDATE_URL: another
// address for the release list (any curl URL, file:// for tests; "off": no check). The log: user/rf/update.log.
struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> members;
    const Json* Get(const char* key) const {
        for (const auto& [k, v] : members)
            if (k == key) return &v;
        return nullptr;
    }
    std::string Str(const char* key) const { const Json* v = Get(key); return v && v->type == String ? v->s : std::string{}; }
    bool Flag(const char* key) const { const Json* v = Get(key); return v && v->type == Bool && v->b; }
    double Num(const char* key) const { const Json* v = Get(key); return v && v->type == Number ? v->n : 0.; }
};
struct JsonReader {
    const std::string& t;
    std::size_t i = 0;
    bool ok = true;
    void Space() { while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) i++; }
    bool Word(const char* w) {
        const std::size_t n = std::strlen(w);
        if (t.compare(i, n, w) != 0) return false;
        i += n;
        return true;
    }
    std::string Text() {   // at the opening quote
        std::string out;
        for (i++; i < t.size() && t[i] != '"'; ) {
            const char c = t[i++];
            if (c != '\\' || i >= t.size()) { out += c; continue; }
            const char e = t[i++];
            if (e == 'n') out += '\n';
            else if (e == 't') out += '\t';
            else if (e == 'r') out += '\r';
            else if (e == 'b') out += '\b';
            else if (e == 'f') out += '\f';
            else if (e == 'u') {   // UTF-8 (a surrogate pair's halves each as they are: rare in release lists)
                unsigned cp = 0;
                for (int k = 0; k < 4 && i < t.size(); k++) {
                    const char h = t[i++];
                    cp = cp * 16 + static_cast<unsigned>(h >= '0' && h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                }
                if (cp < 0x80) out += static_cast<char>(cp);
                else if (cp < 0x800) { out += static_cast<char>(0xC0 | cp >> 6); out += static_cast<char>(0x80 | (cp & 0x3F)); }
                else { out += static_cast<char>(0xE0 | cp >> 12); out += static_cast<char>(0x80 | (cp >> 6 & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
            } else out += e;   // \" \\ \/
        }
        if (i >= t.size()) ok = false;
        else i++;
        return out;
    }
    Json Value(int depth = 0) {
        Json v;
        Space();
        if (i >= t.size() || depth > 64) { ok = false; return v; }
        const char c = t[i];
        if (c == '{' || c == '[') {
            const bool object = c == '{';
            v.type = object ? Json::Object : Json::Array;
            i++;
            Space();
            if (i < t.size() && t[i] == (object ? '}' : ']')) { i++; return v; }
            while (ok) {
                Space();
                if (object) {
                    if (i >= t.size() || t[i] != '"') { ok = false; break; }
                    std::string key = Text();
                    Space();
                    if (i >= t.size() || t[i] != ':') { ok = false; break; }
                    i++;
                    v.members.emplace_back(std::move(key), Value(depth + 1));
                } else {
                    v.items.push_back(Value(depth + 1));
                }
                Space();
                if (i < t.size() && t[i] == ',') { i++; continue; }
                if (i < t.size() && t[i] == (object ? '}' : ']')) { i++; break; }
                ok = false;
            }
        } else if (c == '"') {
            v.type = Json::String;
            v.s = Text();
        } else if (Word("true")) {
            v.type = Json::Bool;
            v.b = true;
        } else if (Word("false")) {
            v.type = Json::Bool;
        } else if (!Word("null")) {
            char* end = nullptr;
            v.type = Json::Number;
            v.n = std::strtod(t.c_str() + i, &end);
            const std::size_t used = static_cast<std::size_t>(end - (t.c_str() + i));
            if (!used) ok = false;
            i += used;
        }
        return v;
    }
};

// "v1.2.3", "1.2.3-test" -> {1, 2, 3}; empty when it is no version
std::vector<int> VersionOf(std::string s) {
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(0, 1);
    std::vector<int> parts;
    for (std::size_t i = 0; i < s.size() && s[i] >= '0' && s[i] <= '9';) {
        int n = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') n = n * 10 + (s[i++] - '0');
        parts.push_back(n);
        if (i < s.size() && s[i] == '.') i++;
        else break;
    }
    return parts;
}
bool Newer(const std::vector<int>& a, const std::vector<int>& b) {
    for (std::size_t k = 0; k < std::max(a.size(), b.size()); k++) {
        const int x = k < a.size() ? a[k] : 0, y = k < b.size() ? b[k] : 0;
        if (x != y) return x > y;
    }
    return false;
}

fs::path UpdateFolder() { return S.user / "rf" / "update"; }
void UpdateLog(const std::string& text) {
    std::error_code e;
    fs::create_directories(UpdateFolder().parent_path(), e);
    std::ofstream f(S.user / "rf" / "update.log", std::ios::binary | std::ios::app);
    f << text << "\n";
    std::fprintf(stderr, "launcher: update: %s\n", text.c_str());
}
void UpdateStatus(Snapshot::Update state, const std::string& note, float progress = -1.f) {
    std::scoped_lock lock{S.lock};
    S.update = state;
    S.update_note = note;
    S.update_progress = progress;
    S.dirty = true;
}
std::string Megabytes(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f MB", static_cast<double>(bytes) / (1 << 20));
    return buf;
}

// a tool for the update (curl, tar), waited for; with `file` and `total`, the file's growth as the progress
bool UpdateTool(const std::vector<std::string>& argv, const fs::path& file = {}, std::uint64_t total = 0) {
    std::string cmd;
    for (const auto& a : argv) cmd += (cmd.empty() ? "" : " ") + a;
    UpdateLog("> " + cmd);
    Child c;
    if (!Spawn(argv, {}, false, S.user / "rf" / "update.log", true, c)) { UpdateLog("could not start"); return false; }
    {
        std::scoped_lock lock{S.lock};
        S.update_tool = c;
    }
    int code;
    while ((code = Poll(c, false)) == -1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (file.empty() || !total) continue;
        std::error_code e;
        const std::uint64_t size = fs::exists(file, e) ? fs::file_size(file, e) : 0;
        UpdateStatus(Snapshot::Update::Working, "Downloading: " + Megabytes(size) + " of " + Megabytes(total),
                     static_cast<float>(std::min(size, total)) / static_cast<float>(total));
    }
    {
        std::scoped_lock lock{S.lock};
        S.update_tool = Child{};
    }
    Close(c);
    if (code) UpdateLog("(exit " + std::to_string(code) + ")");
    return code == 0;
}

// The package this system takes, and whether this installation can be updated in place (a release's: its recomp/
// beside the program, or an AppImage, in a folder it can write to; not a development build)
const char* PackageSuffix() {
#ifdef _WIN32
    return "-windows-x64.zip";
#elif defined(__APPLE__)
    return "-macos-arm64.zip";
#elif defined(__ANDROID__)
    return "-android-arm64.apk";
#elif defined(__aarch64__)
    return "-aarch64.AppImage";
#else
    return "-x86_64.AppImage";
#endif
}
bool Installable() {
    std::error_code e;
#ifdef _WIN32
    const fs::path dir = ExePath().parent_path();
    return fs::is_regular_file(dir / "recomp" / "tools" / "rf" / "recomp" / "build_module.py", e) && Writable(dir);
#elif defined(__APPLE__)
    const fs::path bundle = AppBundle();
    return !bundle.empty() && Utf8(bundle).find("/AppTranslocation/") == std::string::npos &&
           fs::is_regular_file(bundle / "Contents" / "Resources" / "recomp" / "tools" / "rf" / "recomp" / "build_module.py", e) &&
           Writable(bundle.parent_path()) && Writable(bundle / "Contents");
#else
    const char* image = std::getenv("APPIMAGE");
    return image && *image && fs::is_regular_file(FromUtf8(image), e) && Writable(FromUtf8(image).parent_path());
#endif
}

// the release list (a worker thread, when the launcher starts): the newest release above this version, if any
void CheckForUpdate() {
    std::string url = "https://api.github.com/repos/" RF_UPDATE_REPO "/releases?per_page=20";
    if (const char* u = std::getenv("RF_UPDATE_URL"); u && *u) url = u;
    if (url == "off") return;
    std::error_code e;
    fs::create_directories(UpdateFolder(), e);
    const fs::path list = UpdateFolder() / "releases.json";
    fs::remove(list, e);
#ifdef __ANDROID__   // no curl there: the app's own request
    const int status = rf_android_http("GET", url.c_str(), "Accept: application/vnd.github+json\nUser-Agent: recomp-force/" RF_NATIVE_VERSION "\n",
                                       "", Utf8(list).c_str());
    if (status < 200 || status >= 300) {
        UpdateLog("no release list from " + url + " (" + std::to_string(status) + ")");
        return;
    }
#else
    const std::string curl = SystemTool("curl");
    if (curl.empty()) return;
    if (!UpdateTool({curl, "-sSfL", "--max-time", "20", "--connect-timeout", "10", "-H", "Accept: application/vnd.github+json",
                     "-o", Utf8(list), url})) {
        UpdateLog("no release list from " + url);
        return;
    }
#endif
    const std::string text = ReadText(list);
    JsonReader reader{text};
    const Json releases = reader.Value();
    if (!reader.ok || releases.type != Json::Array) { UpdateLog("the release list could not be read"); return; }
    const std::vector<int> current = VersionOf(RF_NATIVE_VERSION);
    std::vector<int> best_version = current;
    const Json *best = nullptr, *best_asset = nullptr;
    for (const Json& r : releases.items) {
        if (r.type != Json::Object || r.Flag("draft")) continue;
        const std::vector<int> v = VersionOf(r.Str("tag_name"));
        if (v.empty() || !Newer(v, best_version)) continue;
        const Json* assets = r.Get("assets");
        if (!assets) continue;
        for (const Json& a : assets->items) {
            const std::string name = a.Str("name"), suffix = PackageSuffix();
            if (name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0 &&
                !a.Str("browser_download_url").empty()) {
                best = &r;
                best_asset = &a;
                best_version = v;
                break;
            }
        }
    }
    if (!best) { UpdateLog("recomp-force " RF_NATIVE_VERSION " is the newest"); return; }
    std::string version = best->Str("tag_name");
    if (!version.empty() && (version[0] == 'v' || version[0] == 'V')) version.erase(0, 1);
    std::string sha256 = best_asset->Str("digest");
    if (sha256.rfind("sha256:", 0) == 0) sha256.erase(0, 7);
    else sha256.clear();
    const bool installable = Installable();
    UpdateLog("offered: recomp-force " + version + " (" + best_asset->Str("name") + ")" + (installable ? "" : ", not here: the page"));
    std::scoped_lock lock{S.lock};
    S.update = Snapshot::Update::Available;
    S.update_version = version;
    S.update_page = best->Str("html_url");
    S.update_url = best_asset->Str("browser_download_url");
    S.update_sha256 = sha256;
    S.update_size = static_cast<std::uint64_t>(best_asset->Num("size"));
    S.update_installable = installable;
    S.update_note = installable ? "A " + Megabytes(S.update_size) + " download. Your saves, settings, mods and the native code stay."
#ifdef __ANDROID__
                                : std::string("Download the APK from its page and install it over this app. Your saves, settings and the game stay.");
#else
                                : std::string("Download it from its page.");
#endif
    S.dirty = true;
}

// the leftovers of an update: the old files (once the old program has ended) and the unpacked package
void CleanUpdate() {
    std::error_code e;
    fs::remove_all(UpdateFolder() / "unpacked", e);
    for (const auto& entry : fs::directory_iterator(UpdateFolder(), e))
        if (entry.path().extension() == ".zip") fs::remove(entry.path(), e);
#ifdef _WIN32
    const fs::path install = ExePath().parent_path();
    for (int attempt = 0; attempt < 40; attempt++) {   // 20 s: the old program may still be ending
        std::vector<fs::path> old;
        for (const auto& entry : fs::directory_iterator(install, e))
            if (Utf8(entry.path().filename()).find(".updating-old") != std::string::npos) old.push_back(entry.path());
        if (fs::is_directory(install / "recomp", e))
            for (const auto& entry : fs::recursive_directory_iterator(install / "recomp", e))
                if (Utf8(entry.path().filename()).find(".updating-old") != std::string::npos) old.push_back(entry.path());
        bool left = false;
        for (const auto& p : old) {
            fs::remove(p, e);
            left |= static_cast<bool>(e);
        }
        if (!left) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
#elif defined(__APPLE__)
    if (const fs::path bundle = AppBundle(); !bundle.empty()) {   // the old app (this process replaced its program)
        fs::path old = bundle;
        old += ".updating-old";
        if (fs::exists(old, e)) fs::remove_all(old, e);
    }
#endif
}

#ifdef _WIN32
// <path>.updating-old, or <path>.updating-old2... when an earlier one cannot be removed yet
fs::path OldName(const fs::path& p) {
    std::error_code e;
    for (int n = 1;; n++) {
        fs::path old = p;
        old += n == 1 ? std::string(".updating-old") : ".updating-old" + std::to_string(n);
        fs::remove(old, e);
        if (!fs::exists(old, e)) return old;
    }
}

// the unpacked package's files in place of this installation's (see above); "" when done
std::string InstallWindows(const fs::path& zip) {
    std::error_code e;
    const fs::path install = ExePath().parent_path(), unpacked = UpdateFolder() / "unpacked";
    fs::remove_all(unpacked, e);
    fs::create_directories(unpacked, e);
    const std::string tar = SystemTool("tar");
    if (tar.empty()) return "Unpacking needs tar, which this system does not have.";
    UpdateStatus(Snapshot::Update::Working, "Unpacking");
    if (!UpdateTool({tar, "-xf", Utf8(zip), "-C", Utf8(unpacked)})) return "The download could not be unpacked.";
    fs::path root;   // the package's folder: the one with recomp-force.exe
    if (fs::is_regular_file(unpacked / "recomp-force.exe", e)) root = unpacked;
    else
        for (const auto& entry : fs::directory_iterator(unpacked, e))
            if (fs::is_regular_file(entry.path() / "recomp-force.exe", e)) root = entry.path();
    if (root.empty() || !fs::is_regular_file(root / "recomp" / "tools" / "rf" / "recomp" / "build_module.py", e))
        return "The download is not an recomp-force package.";
    std::vector<fs::path> files;   // relative to the package
    for (const auto& entry : fs::recursive_directory_iterator(root, e))
        if (entry.is_regular_file(e)) files.push_back(fs::relative(entry.path(), root, e));
    UpdateStatus(Snapshot::Update::Working, "Putting the new files in place");
    struct Placed { fs::path dest, old; };
    std::vector<Placed> placed;
    const auto undo = [&] {
        std::error_code u;
        for (auto it = placed.rbegin(); it != placed.rend(); ++it) {
            fs::remove(it->dest, u);
            if (!it->old.empty()) fs::rename(it->old, it->dest, u);
        }
    };
    for (const auto& rel : files) {
        const fs::path dest = install / rel;
        fs::path old;
        if (fs::exists(dest, e)) {
            old = OldName(dest);
            fs::rename(dest, old, e);
            if (e) { undo(); return "Could not replace " + Utf8(rel) + " (" + e.message() + ")."; }
        }
        fs::create_directories(dest.parent_path(), e);
        fs::copy_file(root / rel, dest, e);
        placed.push_back({dest, old});
        if (e) { undo(); return "Could not write " + Utf8(rel) + " (" + e.message() + ")."; }
    }
    // the recompiler's files the new package no longer has: retired with the old ones (deleted by the new program)
    std::set<fs::path> fresh;
    for (const auto& rel : files) fresh.insert(install / rel);
    std::vector<fs::path> stale;
    for (const auto& entry : fs::recursive_directory_iterator(install / "recomp", e))
        if (entry.is_regular_file(e) && !fresh.count(entry.path()) &&
            Utf8(entry.path().filename()).find(".updating-old") == std::string::npos)
            stale.push_back(entry.path());
    for (const auto& p : stale) fs::rename(p, OldName(p), e);
    UpdateLog("installed " + std::to_string(files.size()) + " files into " + Utf8(install));
    S.restart_into = install / "recomp-force.exe";
    return {};
}
#elif defined(__APPLE__)
// the downloaded app in place of this one (see above); "" when done
std::string InstallMac(const fs::path& zip) {
    std::error_code e;
    const fs::path bundle = AppBundle(), unpacked = UpdateFolder() / "unpacked";
    if (bundle.empty()) return "This program is not in an app bundle.";
    fs::remove_all(unpacked, e);
    fs::create_directories(unpacked, e);
    UpdateStatus(Snapshot::Update::Working, "Unpacking");
    if (!UpdateTool({"/usr/bin/ditto", "-x", "-k", Utf8(zip), Utf8(unpacked)})) return "The download could not be unpacked.";
    const auto is_package = [&](const fs::path& app) {
        return app.extension() == ".app" &&
               fs::is_regular_file(app / "Contents" / "Resources" / "recomp" / "tools" / "rf" / "recomp" / "build_module.py", e) &&
               fs::is_regular_file(app / "Contents" / "MacOS" / "recomp-force", e);
    };
    fs::path app;   // the package's app: at the top or in its folder
    for (const auto& entry : fs::directory_iterator(unpacked, e)) {
        if (is_package(entry.path())) { app = entry.path(); break; }
        if (entry.is_directory(e))
            for (const auto& inner : fs::directory_iterator(entry.path(), e))
                if (is_package(inner.path())) { app = inner.path(); break; }
        if (!app.empty()) break;
    }
    if (app.empty()) return "The download is not an recomp-force package.";
    UpdateStatus(Snapshot::Update::Working, "Putting the new version in place");
    fs::path old = bundle;
    old += ".updating-old";
    fs::remove_all(old, e);
    fs::rename(bundle, old, e);
    if (e) return "Could not replace " + Utf8(bundle.filename()) + " (" + e.message() + ").";
    fs::rename(app, bundle, e);
    if (e) {
        const std::string why = e.message();
        std::error_code u;
        fs::rename(old, bundle, u);
        return "Could not put the new version in place (" + why + ").";
    }
    UpdateLog("installed " + Utf8(bundle));
    S.restart_into = bundle / "Contents" / "MacOS" / "recomp-force";
    return {};
}
#else
// the new AppImage over the running one (see above); "" when done
std::string InstallLinux(const fs::path& download) {
    std::error_code e;
    const fs::path image = FromUtf8(std::getenv("APPIMAGE"));
    if (chmod(download.c_str(), 0755)) return "The new AppImage could not be made executable.";
    fs::rename(download, image, e);
    if (e) return "Could not replace the AppImage (" + e.message() + ").";
    UpdateLog("installed " + Utf8(image));
    S.restart_into = image;
    return {};
}
#endif

// Update (a worker thread): download, check, put in place; the launcher then closes and the new version starts
void StartUpdate() {
    std::string url, sha256;
    std::uint64_t size;
    {
        std::scoped_lock lock{S.lock};
        if (!S.update_installable || S.update == Snapshot::Update::Working || S.update == Snapshot::Update::None ||
            S.building || S.playing)
            return;
        S.update = Snapshot::Update::Working;
        S.update_note = "Starting the download";
        S.update_progress = 0.f;
        S.dirty = true;
        url = S.update_url;
        sha256 = S.update_sha256;
        size = S.update_size;
    }
    if (S.update_worker.joinable()) S.update_worker.join();
    S.update_worker = std::thread([url, sha256, size] {
        const std::string error = [&]() -> std::string {
            const std::string curl = SystemTool("curl");
            if (curl.empty()) return "Downloading needs curl, which this system does not have.";
            std::error_code e;
            fs::create_directories(UpdateFolder(), e);
#if defined(_WIN32) || defined(__APPLE__)
            const fs::path file = UpdateFolder() / "recomp-force-update.zip";
#else
            fs::path file = FromUtf8(std::getenv("APPIMAGE"));
            file += ".download";
#endif
            fs::remove(file, e);
            if (!UpdateTool({curl, "-sSfL", "--retry", "2", "--connect-timeout", "30", "-o", Utf8(file), url}, file, size)) {
                fs::remove(file, e);
                return "The download failed. Check the internet connection.";
            }
            if (!sha256.empty()) {
                UpdateStatus(Snapshot::Update::Working, "Checking the download");
                const std::string actual = Sha256(file);
                if (actual != sha256) {
                    fs::remove(file, e);
                    UpdateLog("SHA-256 " + actual + ", expected " + sha256);
                    return "The download is not the release's file (its SHA-256 differs).";
                }
            }
#ifdef _WIN32
            return InstallWindows(file);
#elif defined(__APPLE__)
            return InstallMac(file);
#else
            return InstallLinux(file);
#endif
        }();
        if (!error.empty()) {
            UpdateLog("failed: " + error);
            UpdateStatus(Snapshot::Update::Failed, error);
            return;
        }
        UpdateStatus(Snapshot::Update::Working, "Starting the new version");
        std::scoped_lock lock{S.lock};
        S.quit = true;   // rf_launcher_main closes the window and starts it
    });
}

void OpenPage(const std::string& url) {
    if (url.rfind("https://", 0) != 0) return;
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", Wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__ANDROID__) || defined(__SWITCH__)
    rf_android_open_url(url.c_str());   // the system's browser (RfActivity; the Switch has none: nx.c)
#else
    Child c;
#ifdef __APPLE__
    if (Spawn({"/usr/bin/open", url}, {}, false, {}, true, c)) std::thread([c]() mutable { Poll(c, true); Close(c); }).detach();
#else
    if (Spawn({"xdg-open", url}, {}, false, {}, true, c)) std::thread([c]() mutable { Poll(c, true); Close(c); }).detach();
#endif
#endif
}

// ---- bug reports: the REPORT tab, sent to the repository's GitHub Issues with a play session's log ----
// The player chooses the log of the session where the problem happened (user/logs: one for each start of the game, the
// newest 10 kept, runtime/log.c), writes what happened and where, and ticks the two checks the repository's bug report
// form asks for (.github/ISSUE_TEMPLATE/bug_report.yml). Sending signs them in to GitHub with its device sign-in: a code
// shown here and entered on github.com/login/device (the page opens by itself; a phone works too), for the project's
// GitHub App (RF_REPORT_CLIENT_ID), which may open issues on the repository and make gists, nothing else. The report is
// the player's own, under their GitHub name, so they see the replies. The sign-in is kept in memory until the launcher
// closes, never written to a file or a log. The log goes up first, as a secret gist named as its file, and the issue
// links it: no report goes without its log. The issue follows the form's headings, with the log's own lines on the
// build, the game, the PC, the display and the controllers. Requests go through curl, as the updates do (the Android
// app's through RfActivity), each logged to user/rf/report.log by its address and status only. Without a client ID
// or curl, the tab opens the repository's form in the browser and the logs folder instead.
constexpr const char* ReportRepo = RF_UPDATE_REPO;   // (the releases' repository takes the reports)
fs::path ReportFolder() { return S.user / "rf" / "report"; }
fs::path LogsFolder() { return S.user / "logs"; }

void ReportLog(const std::string& text) {
    std::error_code e;
    fs::create_directories(S.user / "rf", e);
    std::ofstream f(S.user / "rf" / "report.log", std::ios::binary | std::ios::app);
    f << text << "\n";
    std::fprintf(stderr, "report: %s\n", text.c_str());
}

// The game's own session log ("recomp-force_2026-11-22_17-58-50.log"); "" in the launcher, which writes none
std::string CurrentLogName() {
    const char* path = log_path();
    return path && *path ? Utf8(FromUtf8(path).filename()) : std::string{};
}

void ReportStatus(Snapshot::Report state, const std::string& note) {
    std::scoped_lock lock{S.lock};
    S.report = state;
    S.report_note = note;
    if (state != Snapshot::Report::SigningIn) S.report_code.clear();
    S.dirty = true;
}

bool ReportCanceled() {
    std::scoped_lock lock{S.lock};
    return S.report_cancel;
}

bool ReportOption() {
#ifdef __ANDROID__
    return *RF_REPORT_CLIENT_ID != 0;
#elif defined(__SWITCH__)
    return false;   // nothing here to send one with: the log is copied from the SD card
#else
    static const bool curl = !SystemTool("curl").empty();
    return *RF_REPORT_CLIENT_ID != 0 && curl;
#endif
}

// A JSON string of any text: quotes, backslashes and control characters escaped, broken UTF-8 as U+FFFD
std::string JsonText(const std::string& s) {
    std::string out = "\"";
    out.reserve(s.size() + s.size() / 16 + 2);
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            if (c == '"') out += "\\\"";
            else if (c == '\\') out += "\\\\";
            else if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else if (c == '\t') out += "\\t";
            else if (c < 0x20 || c == 0x7F) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
            else out += static_cast<char>(c);
            i++;
            continue;
        }
        const std::size_t n = c >= 0xF5 ? 0 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 0;
        bool whole = n && i + n <= s.size();
        for (std::size_t k = 1; whole && k < n; k++) whole = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (whole) { out.append(s, i, n); i += n; }
        else { out += "\xEF\xBF\xBD"; i++; }
    }
    return out + "\"";
}

struct HttpReply {
    int status = 0;     // 0: no answer (no connection, stopped)
    std::string body;
};

// A request to GitHub: its status and body. `form`: the body is form fields, else JSON. With `signed_in`, the
// sign-in's token goes with it (a file curl reads its headers from, deleted at once: never on a command line).
HttpReply Http(const char* method, const std::string& url, const std::string& body, bool form, bool signed_in) {
    HttpReply r;
    std::error_code e;
    fs::create_directories(ReportFolder(), e);
    const fs::path request = ReportFolder() / "request.txt", headers = ReportFolder() / "headers.txt",
                   answer = ReportFolder() / "answer.txt", answer_head = ReportFolder() / "answer-headers.txt";
    std::string h = url.rfind("https://api.github.com/", 0) == 0
                        ? "Accept: application/vnd.github+json\nX-GitHub-Api-Version: 2022-11-28\n"
                        : "Accept: application/json\n";
    h += "User-Agent: recomp-force-launcher/" RF_NATIVE_VERSION "\n";
    if (!body.empty()) h += form ? "Content-Type: application/x-www-form-urlencoded\n" : "Content-Type: application/json\n";
    if (signed_in) {
        std::scoped_lock lock{S.lock};
        if (!S.report_token.empty()) h += "Authorization: Bearer " + S.report_token + "\n";
    }
    fs::remove(answer, e);
    fs::remove(answer_head, e);
    if (!body.empty() && !WriteText(request, body)) {
        ReportLog("could not write " + Utf8(request));
        return r;
    }
#ifdef __ANDROID__
    const std::string request_path = body.empty() ? std::string{} : Utf8(request), answer_path = Utf8(answer);
    r.status = std::max(0, rf_android_http(method, url.c_str(), h.c_str(), request_path.c_str(), answer_path.c_str()));
#else
    const std::string curl = SystemTool("curl");
    if (curl.empty() || !WriteText(headers, h)) {
        ReportLog("no curl, or the request's headers could not be written");
        fs::remove(headers, e);
        fs::remove(request, e);
        return r;
    }
    std::vector<std::string> argv{curl, "-sS", "--max-time", "300", "--connect-timeout", "20", "-X", method,
                                  "-H", "@" + Utf8(headers), "-D", Utf8(answer_head), "-o", Utf8(answer)};
    if (!body.empty()) {
        argv.push_back("--data-binary");
        argv.push_back("@" + Utf8(request));
    }
    argv.push_back(url);
    Child c;
    if (Spawn(argv, {}, false, S.user / "rf" / "report.log", true, c)) {
        {
            std::scoped_lock lock{S.lock};
            S.report_tool = c;
            if (S.report_cancel) Kill(S.report_tool);   // (stopped while it started: the game or the launcher closing)
        }
        while (Poll(c, false) == -1) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            std::scoped_lock lock{S.lock};
            S.report_tool = Child{};
        }
        Close(c);
        // the status: the last status line (a 100 Continue's or a redirect's come before it)
        const std::string head = ReadText(answer_head);
        for (std::size_t at = 0; (at = head.find("HTTP/", at)) != std::string::npos; at += 5)
            if (at == 0 || head[at - 1] == '\n') {
                const std::size_t space = head.find(' ', at);
                if (space != std::string::npos) r.status = std::atoi(head.c_str() + space + 1);
            }
    } else {
        ReportLog("curl could not start");
    }
    fs::remove(headers, e);   // (the token)
#endif
    fs::remove(request, e);
    r.body = ReadText(answer);
    fs::remove(answer, e);
    fs::remove(answer_head, e);
    ReportLog(std::string(method) + " " + url + ": " + (r.status ? std::to_string(r.status) : std::string("no answer")));
    return r;
}

// What a failed request's answer says, for the player: " (404: Not Found)", or that there was no answer
std::string Why(const HttpReply& r) {
    if (!r.status) return ": GitHub did not answer (check the internet connection)";
    JsonReader reader{r.body};
    const Json j = reader.Value();
    const std::string message = reader.ok ? j.Str("message") : std::string{};
    return " (" + std::to_string(r.status) + (message.empty() ? "" : ": " + message) + ")";
}

// GitHub's device sign-in: a code for the player to enter on GitHub's page, then the token once they allowed the app.
// false when it did not happen (the state then says why, or the player stopped it).
bool SignIn() {
    const HttpReply start = Http("POST", "https://github.com/login/device/code",
                                 "client_id=" RF_REPORT_CLIENT_ID "&scope=public_repo%20gist", true, false);
    JsonReader reader{start.body};
    const Json j = reader.Value();
    const std::string device = reader.ok ? j.Str("device_code") : std::string{};
    if (start.status != 200 || device.empty()) {
        ReportStatus(Snapshot::Report::Failed, "GitHub's sign-in could not start" + Why(start) + ". Nothing was sent.");
        return false;
    }
    int interval = std::max(5, static_cast<int>(j.Num("interval")));
    const int expires = j.Num("expires_in") > 0 ? static_cast<int>(j.Num("expires_in")) : 900;
    std::string page = j.Str("verification_uri");
    if (page.rfind("https://", 0) != 0) page = "https://github.com/login/device";
    {
        std::scoped_lock lock{S.lock};
        S.report = Snapshot::Report::SigningIn;
        S.report_code = j.Str("user_code");
        S.report_code_page = page;
        S.report_note.clear();
        S.dirty = true;
    }
    ReportLog("sign-in: waiting for the code to be entered on " + page);
    OpenPage(page);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(expires);
    while (std::chrono::steady_clock::now() < deadline) {
        for (int waited = 0; waited < interval * 10; waited++) {
            if (ReportCanceled()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const HttpReply r = Http("POST", "https://github.com/login/oauth/access_token",
                                 "client_id=" RF_REPORT_CLIENT_ID "&device_code=" + device +
                                     "&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code",
                                 true, false);
        if (ReportCanceled()) return false;
        JsonReader answer{r.body};
        const Json a = answer.Value();
        if (!r.status || !answer.ok) continue;   // no answer: asked again
        if (const std::string token = a.Str("access_token"); !token.empty()) {
            std::scoped_lock lock{S.lock};
            S.report_token = token;
            S.report_code.clear();
            S.dirty = true;
            ReportLog("sign-in: done");
            return true;
        }
        const std::string error = a.Str("error");
        if (error == "authorization_pending") continue;
        if (error == "slow_down") {
            interval = a.Num("interval") > 0 ? static_cast<int>(a.Num("interval")) : interval + 5;
            continue;
        }
        ReportLog("sign-in: " + error);
        ReportStatus(Snapshot::Report::Failed,
                     error == "access_denied"   ? "The sign-in was declined on GitHub. Nothing was sent."
                     : error == "expired_token" ? "The code expired before the sign-in. Send again for a new code."
                                                : "GitHub's sign-in failed (" + error + "). Nothing was sent.");
        return false;
    }
    ReportStatus(Snapshot::Report::Failed, "The code expired before the sign-in. Send again for a new code.");
    return false;
}

// The lines of a log, without each one's "[clock +seconds] "
std::vector<std::string> LogLines(const std::string& text) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] == '[') {
            const std::size_t close = line.find("] ");
            if (close != std::string::npos && close < 32) line.erase(0, close + 2);
        }
        lines.push_back(std::move(line));
        at = end + 1;
    }
    return lines;
}

// What a log says of its session: the version, how long it ran (its "exit:" line), the area last loaded
struct LogSummary {
    std::string version, played, area;
    bool ended = false;   // its "exit:" line is there
};
LogSummary Summarize(const std::vector<std::string>& lines) {
    LogSummary s;
    for (const auto& line : lines) {
        if (s.version.empty() && line.rfind("native: recomp-force ", 0) == 0) {
            const std::size_t end = line.find(',', 19);
            s.version = line.substr(19, end == std::string::npos ? std::string::npos : end - 19);
        } else if (line.rfind("exit: ", 0) == 0) {
            s.ended = true;
            if (const std::size_t after = line.rfind(" after "); after != std::string::npos) s.played = Trim(line.substr(after + 7));
        } else if (line.rfind("where: packs/maps/", 0) == 0) {
            const std::size_t start = 18, slash = line.find('/', start);
            if (slash == std::string::npos) continue;
            const std::string folder = line.substr(start, slash - start);
            if (const char* area = rf_scenario_area(folder.c_str())) s.area = area;
            else if (folder == "s020_credits") s.area = "the credits";
            else if (folder == "s000_mainmenu" || folder == "s010_cockpit") s.area = "the main menu";
        }
    }
    return s;
}

// A session log's name: this prefix, then the date and time it started (recomp-force_2026-11-22_13-08-20.log). The
// positions below were msr2ds's (an 11-character prefix) and read the names wrong (2026-11-24: "e_2026-11-, 4_18:51").
constexpr std::size_t LogPrefix = sizeof "recomp-force_" - 1, LogNameSize = LogPrefix + 19 + 4;

// The play sessions' logs, newest first: when each started, how long it ran or that it ended without its last line,
// where it was last
std::vector<Snapshot::SessionLog> ScanLogs() {
    std::vector<std::string> names;
    std::error_code e;
    for (const auto& entry : fs::directory_iterator(LogsFolder(), e)) {
        const std::string name = Utf8(entry.path().filename());
        if (name.rfind("recomp-force_", 0) == 0 && name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0 &&
            entry.is_regular_file(e))
            names.push_back(name);
    }
    std::sort(names.rbegin(), names.rend());   // (named by the date and time each started)
    const auto day = [](std::time_t t) {
        char b[16];
        std::strftime(b, sizeof b, "%Y-%m-%d", std::localtime(&t));
        return std::string(b);
    };
    const std::time_t now = std::time(nullptr);
    const std::string today = day(now), yesterday = day(now - 24 * 3600);
    const std::string current = CurrentLogName();   // (the game's menu: its own session, still being written)
    std::vector<Snapshot::SessionLog> logs;
    for (const auto& name : names) {
        Snapshot::SessionLog l;
        l.name = name;
        l.current = name == current;
        std::string time;
        if (name.size() >= LogNameSize) {   // recomp-force_2026-11-22_13-08-20.log
            const std::string date = name.substr(LogPrefix, 10);
            time = name.substr(LogPrefix + 11, 8);
            std::replace(time.begin(), time.end(), '-', ':');
            l.when = (date == today ? std::string("Today") : date == yesterday ? std::string("Yesterday") : date) + ", " + time;
        } else {
            l.when = name;
        }
        const LogSummary s = Summarize(LogLines(ReadText(LogsFolder() / FromUtf8(name))));
        if (l.current) {   // playing now: how long so far, from when it started (its name), and where
            if (!time.empty()) l.when = "This session, started " + time;
            l.detail = "playing now";
            std::tm start{};
            if (name.size() >= LogNameSize && std::sscanf(name.c_str() + LogPrefix, "%4d-%2d-%2d_%2d-%2d-%2d", &start.tm_year, &start.tm_mon,
                                                 &start.tm_mday, &start.tm_hour, &start.tm_min, &start.tm_sec) == 6) {
                start.tm_year -= 1900;
                start.tm_mon -= 1;
                start.tm_isdst = -1;
                if (const std::time_t began = std::mktime(&start); began != -1 && now >= began) {
                    const long long t = static_cast<long long>(now - began);
                    char b[32];
                    std::snprintf(b, sizeof b, "%lld:%02lld:%02lld", t / 3600, t / 60 % 60, t % 60);
                    l.detail += std::string(", ") + b + " so far";
                }
            }
            if (!s.area.empty()) l.detail += ", in " + s.area;
            logs.insert(logs.begin(), std::move(l));   // (first, whatever the clock says of the names)
            continue;
        }
        l.ended_badly = !s.ended;
        l.detail = s.ended ? (s.played.empty() ? std::string("closed normally") : "played " + s.played)
                           : std::string("ended without its last line: a crash, a freeze, or the game was ended");
        if (!s.area.empty()) l.detail += ", last in " + s.area;
        logs.push_back(std::move(l));
    }
    return logs;
}

// The log for its gist: whole up to 8 MB (a session's log stops growing at 10 MB, log.c), else its start and its end
std::string LogForUpload(const std::string& text) {
    constexpr std::size_t Most = 8u << 20, Head = 1u << 20, Tail = 6u << 20;
    if (text.size() <= Most) return text;
    std::size_t cut = text.find('\n', Head);
    cut = cut == std::string::npos ? Head : cut + 1;
    std::size_t from = text.rfind('\n', text.size() - Tail);
    from = from == std::string::npos ? text.size() - Tail : from + 1;
    return text.substr(0, cut) + "\n[... " + Megabytes(from - cut) +
           " of the log left out here by the launcher: too large for one upload ...]\n\n" + text.substr(from);
}

// The log's own lines on the build, the game, the PC, the graphics, the display, the controllers and the end
std::string LogHighlights(const std::vector<std::string>& lines) {
    static constexpr const char* Wanted[] = {"native: recomp-force ", "start: started by", "game: ", "pc: ", "native: running at",
                                             "video: Vulkan device ", "video: presenting with", "video: OpenGL", "video: display:",
                                             "video: HDR output", "pwr: controller opened:", "pwr: audio output opened", "exit: "};
    int count[std::size(Wanted)] = {};
    std::string out;
    for (const auto& line : lines)
        for (std::size_t i = 0; i < std::size(Wanted); i++)
            if (line.rfind(Wanted[i], 0) == 0 && count[i] < 4 && out.size() < 12000) {
                count[i]++;
                out += line.substr(0, 600) + "\n";
                break;
            }
    return out;
}

// The report's fields, from the tab ('\x1f' between them): the log's file name, the title, what happened, where and
// how, the setup, the screenshots' links
struct ReportFields {
    std::string log, title, what, where, setup, media;
};

// The issue's text: the bug report form's headings (as GitHub writes a form's issue), the log linked at its gist
std::string IssueBody(const ReportFields& f, const std::vector<std::string>& lines, const std::string& gist) {
    const LogSummary summary = Summarize(lines);
    const bool live = f.log == CurrentLogName();   // sent from the game's menu, about the session still running
    const auto or_none = [](const std::string& s) { return s.empty() ? std::string("_No response_") : s; };
    std::string started = f.log.size() >= LogNameSize ? f.log.substr(LogPrefix, 10) + " " + f.log.substr(LogPrefix + 11, 8) : f.log;
    if (started.size() == 19) { started[13] = ':'; started[16] = ':'; }
    std::string body = "### recomp-force version\n\n" + (summary.version.empty() ? std::string(RF_NATIVE_VERSION) : summary.version) +
                       "\n\n### What happened?\n\n" + f.what +
                       "\n\n### Where, and how to make it happen\n\n" + f.where +
                       "\n\n### Session log (required)\n\n[" + f.log + "](" + gist + "): the session that started " + started +
                       (live ? std::string(", still running when this was sent from its menu (the log up to then)")
                        : summary.ended ? (summary.played.empty() ? std::string(", closed normally") : ", played " + summary.played)
                                        : std::string(", ended without its last line (a crash, a freeze, or the game was ended)")) +
                       (summary.area.empty() ? std::string{} : (live ? ", in " : ", last in ") + summary.area) + ".\n";
    if (const std::string h = LogHighlights(lines); !h.empty())
        body += "\n<details><summary>From the log: the build, the game, the PC, the display, the controllers</summary>\n\n"
                "```text\n" + h + "```\n\n</details>\n";
    body += "\n### Your setup\n\n" + or_none(f.setup) +
            "\n\n### Screenshots or video\n\n" + or_none(f.media) +
            "\n\n### Before you send it\n\n"
            "- [x] I'm playing my own decrypted dump of the USA, European or Japanese release\n"
            "- [x] The log I attached is from the play session where the problem happened, not from a later start of "
            "the game (I checked its date and time)\n\n"
            "<sub>Sent from recomp-force's REPORT tab, in " + std::string(S.in_game ? "the game's menu" : "the launcher") +
            " (recomp-force " RF_NATIVE_VERSION ").</sub>\n";
    return body;
}

void SendReport(const std::string& text) {
    std::vector<std::string> parts(1);
    for (char c : text) {
        if (c == '\x1f') parts.emplace_back();
        else parts.back() += c;
    }
    parts.resize(6);
    const auto trim = [](std::string s) {   // (spaces and line ends only: Trim also takes off a pasted path's quotes)
        const std::size_t first = s.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return std::string{};
        return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
    };
    ReportFields f{parts[0], trim(parts[1]), trim(parts[2]), trim(parts[3]), trim(parts[4]), trim(parts[5])};
    std::error_code e;
    const bool log_ok = f.log.rfind("recomp-force_", 0) == 0 && f.log.find_first_of("/\\") == std::string::npos &&
                        fs::is_regular_file(LogsFolder() / FromUtf8(f.log), e);
    if (!log_ok || f.title.empty() || f.what.empty() || f.where.empty()) {
        ReportStatus(Snapshot::Report::Failed, !log_ok ? "Choose the log of the session where the problem happened."
                                                       : "Fill in the title and the two boxes first.");
        return;
    }
    {
        std::scoped_lock lock{S.lock};
        if (S.report == Snapshot::Report::SigningIn || S.report == Snapshot::Report::Sending) return;
        S.report = Snapshot::Report::Sending;
        S.report_note = "Starting";
        S.report_cancel = false;
        S.dirty = true;
    }
    if (S.report_worker.joinable()) S.report_worker.join();
    const bool live = f.log == CurrentLogName();   // this session's log grows: each report uploads it as it is then
    S.report_worker = std::thread([f, live] {
        bool signed_in;
        {
            std::scoped_lock lock{S.lock};
            signed_in = !S.report_token.empty();
        }
        if (!signed_in && !SignIn()) return;
        const std::string log_text = ReadText(LogsFolder() / FromUtf8(f.log));
        const std::vector<std::string> lines = LogLines(log_text);
        // the log first, as a secret gist: the issue links it (a retry this session uses the one already up)
        std::string gist;
        if (!live) {
            std::scoped_lock lock{S.lock};
            if (const auto it = S.report_gists.find(f.log); it != S.report_gists.end()) gist = it->second;
        }
        if (gist.empty()) {
            ReportStatus(Snapshot::Report::Sending, "Uploading the log (" + Megabytes(log_text.size()) + ")");
            const HttpReply r = Http("POST", "https://api.github.com/gists",
                                     "{\"description\":" + JsonText("recomp-force: the session log of a bug report (" + f.log + ")") +
                                         ",\"public\":false,\"files\":{" + JsonText(f.log) +
                                         ":{\"content\":" + JsonText(LogForUpload(log_text)) + "}}}",
                                     false, true);
            JsonReader reader{r.body};
            const Json j = reader.Value();
            gist = reader.ok ? j.Str("html_url") : std::string{};
            if (r.status == 401) {
                std::scoped_lock lock{S.lock};
                S.report_token.clear();
            }
            if (ReportCanceled()) {
                ReportStatus(Snapshot::Report::Idle, "Not sent.");
                return;
            }
            if (r.status != 201 || gist.rfind("https://", 0) != 0) {
                ReportStatus(Snapshot::Report::Failed,
                             r.status == 401 ? "GitHub no longer takes the sign-in. Send again to sign in once more."
                                             : "The log could not be uploaded" + Why(r) + ". Nothing was sent.");
                return;
            }
            std::scoped_lock lock{S.lock};
            if (!live) S.report_gists[f.log] = gist;
        }
        // the issue, under the form's headings
        ReportStatus(Snapshot::Report::Sending, "Opening the issue");
        const HttpReply r = Http("POST", std::string("https://api.github.com/repos/") + ReportRepo + "/issues",
                                 "{\"title\":" + JsonText(f.title) + ",\"body\":" + JsonText(IssueBody(f, lines, gist)) +
                                     ",\"labels\":[\"bug\"]}",
                                 false, true);
        JsonReader reader{r.body};
        const Json j = reader.Value();
        const std::string page = reader.ok ? j.Str("html_url") : std::string{};
        const int number = reader.ok ? static_cast<int>(j.Num("number")) : 0;
        if (r.status != 201 || page.rfind("https://", 0) != 0) {
            if (r.status == 401) {
                std::scoped_lock lock{S.lock};
                S.report_token.clear();
            }
            ReportStatus(Snapshot::Report::Failed,
                         "GitHub did not take the issue" + Why(r) + ". The log is up (" + gist +
                             "): try again, or use the bug report form on GitHub and link it there.");
            return;
        }
        ReportLog("sent as issue #" + std::to_string(number));
        std::scoped_lock lock{S.lock};
        S.report = Snapshot::Report::Sent;
        S.report_issue = page;
        S.report_note = "Sent as issue #" + std::to_string(number) + ". Thank you! Replies come to your GitHub notifications.";
        S.dirty = true;
    });
}

void CancelReport() {
    std::scoped_lock lock{S.lock};
    if (S.report != Snapshot::Report::SigningIn) return;
    S.report_cancel = true;
    Kill(S.report_tool);
    S.report = Snapshot::Report::Idle;
    S.report_code.clear();
    S.report_note = "Not sent.";
    S.dirty = true;
}

// ---- the direct start: the game without the launcher ----
// Once the native code is built (CheckCode finds it ready), the launcher writes a program beside itself that starts the
// game directly: recomp-force-direct.exe on Windows (runtime/win/direct.c, inside this program as resource 200),
// recomp-force-direct.sh beside the AppImage on Linux, or recomp-force-direct.app beside recomp-force.app on macOS (an app
// whose program is a shell script; DirectPath is that script). Each runs this program with --direct (rf_launcher_direct): Play
// without the launcher's window, Restart included; while the game cannot start (no game file, the native code missing
// or built by another version), the launcher opens instead. A shortcut, Steam or a frontend can start it. Written
// again when this version's differs (after an update; the old one, perhaps running, renamed aside as an update's old
// files are), and left out when the program's folder cannot be written to.
#ifdef __APPLE__
constexpr const char* DirectApp = "recomp-force-direct.app";
#endif
fs::path DirectPath() {
#ifdef _WIN32
    return ExePath().parent_path() / "recomp-force-direct.exe";
#elif defined(__APPLE__)
    const fs::path bundle = AppBundle();
    return bundle.empty() ? fs::path{} : bundle.parent_path() / DirectApp / "Contents" / "MacOS" / "recomp-force-direct";
#else
    const char* image = std::getenv("APPIMAGE");
    return (image && *image ? FromUtf8(image) : ExePath()).parent_path() / "recomp-force-direct.sh";
#endif
}

std::string DirectContent() {
#ifdef _WIN32
    HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(200), MAKEINTRESOURCEW(10));   // RT_RCDATA
    HGLOBAL loaded = found ? LoadResource(nullptr, found) : nullptr;
    const void* bytes = loaded ? LockResource(loaded) : nullptr;
    return bytes ? std::string(static_cast<const char*>(bytes), SizeofResource(nullptr, found)) : std::string{};
#elif defined(__APPLE__)
    // recomp-force.app by its name, from the direct app's own folder (both can move together)
    const fs::path bundle = AppBundle();
    if (bundle.empty()) return {};
    std::string quoted = "'";
    for (char c : Utf8(bundle.filename())) quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
    quoted += "'";
    return "#!/bin/sh\n"
           "# recomp-force without its launcher (the launcher wrote this once the native code was built)\n"
           "exec \"$(cd \"$(dirname \"$0\")/../../..\" && pwd)\"/" + quoted + "/Contents/MacOS/recomp-force --direct\n";
#else
    // the AppImage (or the program) by its name, from the script's own folder: the folder can move
    const char* image = std::getenv("APPIMAGE");
    std::string quoted = "'";
    for (char c : Utf8((image && *image ? FromUtf8(image) : ExePath()).filename())) quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
    quoted += "'";
    return "#!/bin/sh\n"
           "# recomp-force without its launcher (the launcher wrote this once the native code was built)\n"
           "exec \"$(dirname \"$(readlink -f \"$0\")\")\"/" + quoted + " --direct\n";
#endif
}

void WriteDirect() {
    static std::mutex writing;   // the build's worker and the window's thread
    std::scoped_lock one{writing};
    const std::string content = DirectContent();
    if (content.empty()) return;
    const fs::path path = DirectPath();
    std::error_code e;
#ifdef __APPLE__
    {   // the direct app's Info.plist, beside its script
        const fs::path plist = path.parent_path().parent_path() / "Info.plist";
        const std::string info =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            " <key>CFBundleExecutable</key><string>recomp-force-direct</string>\n"
            " <key>CFBundleIdentifier</key><string>io.github.gminustwo.recompforce.direct</string>\n"
            " <key>CFBundleName</key><string>recomp-force-direct</string>\n"
            " <key>CFBundlePackageType</key><string>APPL</string>\n"
            " <key>CFBundleShortVersionString</key><string>" RF_NATIVE_VERSION "</string>\n"
            " <key>CFBundleIconFile</key><string>recomp-force</string>\n"
            "</dict>\n</plist>\n";
        if (ReadText(plist) != info && !WriteText(plist, info)) {
            std::fprintf(stderr, "launcher: could not write %s\n", Utf8(plist).c_str());
            return;
        }
        const fs::path icon = AppBundle() / "Contents" / "Resources" / "recomp-force.icns",
                       direct_icon = path.parent_path().parent_path() / "Resources" / "recomp-force.icns";
        if (fs::is_regular_file(icon, e) && !fs::exists(direct_icon, e)) {
            fs::create_directories(direct_icon.parent_path(), e);
            fs::copy_file(icon, direct_icon, e);
        }
    }
#endif
    if (ReadText(path) != content) {   // missing, or another version's
        fs::path temp = path;
        temp += ".new";
        if (!WriteText(temp, content)) {
            fs::remove(temp, e);
            std::fprintf(stderr, "launcher: could not write %s\n", Utf8(path).c_str());
            return;
        }
        fs::path old;
#ifdef _WIN32
        if (fs::exists(path, e)) {   // it may be running: renamed aside (CleanUpdate deletes it)
            old = OldName(path);
            fs::rename(path, old, e);
            if (e) old.clear();
        }
#else
        chmod(temp.c_str(), 0755);
#endif
        fs::rename(temp, path, e);
        if (e) {
            std::error_code ignored;
            fs::remove(temp, ignored);
            if (!old.empty()) fs::rename(old, path, ignored);
            std::fprintf(stderr, "launcher: could not write %s (%s)\n", Utf8(path).c_str(), e.message().c_str());
            return;
        }
        std::fprintf(stderr, "launcher: wrote %s\n", Utf8(path).c_str());
    }
    std::scoped_lock lock{S.lock};
#ifdef __APPLE__
    S.direct = DirectApp;
#else
    S.direct = Utf8(path.filename());
#endif
    S.dirty = true;
}

// ---- Play: this program again, with the display settings ----
static bool direct_start;   // rf_launcher_direct's (the game's log says how it was started)
bool StartGame() {
    RfIni::File file(Utf8(S.settings));
    const bool fullscreen = file.Bool("native", "fullscreen", false), vsync = file.Bool("native", "vsync", true);
    const int resolution = static_cast<int>(file.Number("native", "resolution", 4));
    const int volume = static_cast<int>(file.Number("native", "volume", 100));
    const int aniso = MSR::AnisoChoice(static_cast<int>(file.Number("native", "aniso", 1)));   // video.c takes only these
    const bool fsr = file.String("native", "filter", "fsr") != "linear";
    const bool power_saving = file.Bool("native", "power_saving", MSR::PowerSavingDefault());
    std::vector<std::string> args{Utf8(ExePath()), "--play", "--layout=single", "--scale=3",
                                  "--resolution=" + std::to_string(std::clamp(resolution, 0, 10)),   // 0: match the window
                                  fsr ? "--filter=fsr" : "--filter=linear",
                                  "--volume=" + std::to_string(std::clamp(volume, 0, 100)),
                                  "--aniso=" + std::to_string(aniso),
                                  power_saving ? "--power-saving=on" : "--power-saving=off"};
    if (fullscreen) args.push_back("--fullscreen=borderless");
    if (!vsync) args.push_back("--vsync=off");
    {   // the graphics API: auto (Vulkan with 1.3, else OpenGL), vulkan or opengl (video.c)
        const std::string renderer = file.String("native", "renderer", "auto");
        if (renderer == "vulkan" || renderer == "opengl") args.push_back("--renderer=" + renderer);
    }
#ifdef __ANDROID__
    {   // a GPU driver the player installed (the GPU driver section)
        std::scoped_lock lock{S.lock};
        if (S.gpu_driver_option && !S.gpu_driver.empty()) args.push_back("--gpu-driver=" + S.gpu_driver);
    }
    {   // the app again, as the game (main.c starts its session's log there, user/logs); this process ends
        std::fprintf(stderr, "launcher: starting the game\n");
        std::vector<const char*> argv;
        for (std::size_t i = 1; i < args.size(); ++i) argv.push_back(args[i].c_str());
        rf_android_relaunch(static_cast<int>(argv.size()), argv.data());
    }
#endif
#ifdef __SWITCH__
    {   // the game in this same program once the launcher has closed (main.c): the Switch starts no second one
        std::fprintf(stderr, "launcher: starting the game\n");
        setenv("RF_STARTED_BY", direct_start ? "direct" : "launcher", 1);
        std::vector<const char*> argv;
        for (const std::string& a : args) argv.push_back(a.c_str());
        rf_nx_play(static_cast<int>(argv.size()), argv.data());
        video_keep_open();   // its window is the game's next
        std::scoped_lock lock{S.lock};
        S.quit = true;
        return true;
    }
#endif
    // The game writes its own log, one file for each session (user/logs, runtime/log.c; until 2026-11-19 this handle's
    // user/recomp-force.log, which each start wrote over), and says in it how it was started
#ifdef _WIN32
    _putenv_s("RF_STARTED_BY", direct_start ? "direct" : "launcher");
#else
    setenv("RF_STARTED_BY", direct_start ? "direct" : "launcher", 1);
#endif
    Child c;
    if (!Spawn(args, S.root, false, {}, false, c)) {
        std::fprintf(stderr, "launcher: the game could not start (%s)\n", Utf8(ExePath()).c_str());
        return false;
    }
    std::fprintf(stderr, "launcher: started the game\n");
    rf_discord_hold(1);   // the game shows its own Discord presence
    std::scoped_lock lock{S.lock};
    S.game_process = c;
    S.playing = true;
    return true;
}

void Publish() {
    Snapshot s;
    {
        std::scoped_lock lock{S.lock};
        if (!S.dirty) return;
        S.dirty = false;
        s.active = true;
        s.version = "recomp-force " RF_NATIVE_VERSION;
        s.game = S.game;
        s.game_note = S.game_note;
        s.game_japanese = S.game_region == 'J';
        s.code = S.code;
        s.code_note = S.code_note;
        s.progress = S.progress;
        s.can_play = !S.game.empty() && S.game_note.empty() && S.code == Code::Ready && !S.building &&
                     S.update != Snapshot::Update::Working;
        s.folder = Utf8(S.user);
        s.update = S.update;
        s.update_version = S.update_version;
        s.update_note = S.update_note;
        s.update_progress = S.update_progress;
        s.update_installable = S.update_installable;
        s.direct = S.direct;
#ifdef __SWITCH__
        s.can_build = false;   // built on a PC (its Build for Switch)
#elif defined(__ANDROID__)
        s.can_build = false;   // built on a PC (its Build for Android)
        s.gpu_driver_option = S.gpu_driver_option;
        s.gpu_drivers = S.gpu_drivers;
        s.gpu_driver = S.gpu_driver;
        s.gpu_driver_note = S.gpu_driver_note;
        s.gpu_driver_bad = S.gpu_driver_bad;
        s.place_option = true;
        s.place_on_sd = OnSd();
        s.place_sd = !S.place_sd.empty();
        s.place = S.place;
        s.place_note = S.place_note;
        s.place_bad = S.place_bad;
        s.place_progress = S.place_progress;
        s.pick = S.pick;
        s.pick_progress = S.pick_progress;
        for (int i = 0; i < 2; i++) { s.pick_note[i] = S.pick_note[i]; s.pick_bad[i] = S.pick_bad[i]; }
        if (S.place == Snapshot::Place::Moving || S.pick) s.can_play = false;
#else
        s.build_elsewhere = true;
        s.elsewhere_note = S.elsewhere_note;
#endif
        s.saves = S.saves;
        s.saves_from = Utf8(fs::path(S.saves_from).make_preferred());
        s.saves_detail = S.saves_detail;
        s.saves_note = S.saves_note;
        s.saves_folder = Utf8(SaveFolder().make_preferred());
        s.report_logs = S.report_logs;
        s.report = S.report;
        s.report_code = S.report_code;
        s.report_code_page = S.report_code_page;
        s.report_note = S.report_note;
        s.report_issue = S.report_issue;
        s.report_signed_in = !S.report_token.empty();
        s.discord = RF_DISCORD_INVITE;
        s.report_tab = true;
    }
    static const bool reports = ReportOption();
    s.report_option = reports;
    static const bool browse = CanBrowse();
    s.can_browse = browse;
    MSR::GetOverlay().SetLauncher(s);
}

// The game's menu (rf_report_tick): the REPORT tab and the Discord button, none of the launcher's own rows
bool game_reports = false;   // (rf_report_game_start's ReportOption)
void PublishGame() {
    Snapshot s;
    {
        std::scoped_lock lock{S.lock};
        if (!S.in_game || !S.dirty) return;
        S.dirty = false;
        s.report_tab = true;
        s.report_logs = S.report_logs;
        s.report = S.report;
        s.report_code = S.report_code;
        s.report_code_page = S.report_code_page;
        s.report_note = S.report_note;
        s.report_issue = S.report_issue;
        s.report_signed_in = !S.report_token.empty();
        s.discord = RF_DISCORD_INVITE;
    }
    s.report_option = game_reports;
    MSR::GetOverlay().SetLauncher(s);
}

} // namespace

// For the texture pack downloads (pack_download.cpp): a file from the internet into `path` (curl; Android: the app's
// HTTP), `size` its expected bytes for the progress (0..1); `cancel` stops it. "" when it came, else why not.
std::string RfDownload(const std::string& url, const std::filesystem::path& path, std::uint64_t size,
                       const std::atomic<bool>& cancel, const std::function<void(float)>& progress) {
    std::error_code e;
    fs::remove(path, e);
#ifdef __ANDROID__
    (void)size;
    progress(-1.f);
    const int status = rf_android_http("GET", url.c_str(), "User-Agent: recomp-force/" RF_NATIVE_VERSION "\n", "", Utf8(path).c_str());
    if (cancel) return "Canceled.";
    return status >= 200 && status < 300 ? std::string{} : "The download failed (" + std::to_string(status) + "). Check the internet connection.";
#else
    const std::string curl = SystemTool("curl");
    if (curl.empty()) return "Downloading needs curl, which this system does not have.";
    Child c;
    if (!Spawn({curl, "-sSfL", "--retry", "2", "--connect-timeout", "30", "-A", "recomp-force/" RF_NATIVE_VERSION, "-o", Utf8(path), url},
               {}, false, {}, true, c))
        return "curl could not start.";
    int code;
    while ((code = Poll(c, false)) == -1) {
        if (cancel) Kill(c);
        const auto have = fs::file_size(path, e);
        if (!e && size) progress(std::min(1.f, static_cast<float>(have) / static_cast<float>(size)));
        e.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    Close(c);
    if (cancel) { fs::remove(path, e); return "Canceled."; }
    return code == 0 ? std::string{} : "The download failed (curl " + std::to_string(code) + "). Check the internet connection.";
#endif
}
std::string RfSha256(const std::filesystem::path& path) { return Sha256(path); }

// The game's process (main.c): its menu gets the REPORT tab and the Discord button. The user folder is the one its
// mods are found in (beside rf/settings.ini); the logs are read when the tab first opens.
#ifdef __SWITCH__
// main.c: whether the Switch's own native code is there and fits this version (else Android's is run)
extern "C" int rf_switch_code_fits(void) { return SwitchCodeFits("user/rf"); }
#endif
extern "C" void rf_report_game_start(const char* user_dir) {
    S.user = FromUtf8(user_dir && *user_dir ? user_dir : "user");
    game_reports = ReportOption();
    std::scoped_lock lock{S.lock};
    S.in_game = true;
    S.dirty = true;
}

// Each frame (overlay_host.cpp rf_overlay_frame): what the report's worker changed, to the menu
extern "C" void rf_report_tick(void) {
    PublishGame();
}

// The game closing (main.c): a report under way stopped, its request (curl) ended. Windows returns from main, and a
// worker left running would end the program there (a joinable std::thread); the others leave with _exit.
extern "C" void rf_report_stop(void) {
    {
        std::scoped_lock lock{S.lock};
        if (!S.in_game) return;
        S.report_cancel = true;
        Kill(S.report_tool);
    }
#ifdef _WIN32
    if (S.report_worker.joinable()) S.report_worker.join();
#endif
}

// The overlay's launcher actions (overlay_host.cpp)
extern "C" void rf_launcher_action(int kind, const char* text) {
    using Kind = MSR::OverlayAction::Kind;
    std::fprintf(stderr, "launcher: action %d\n", kind);
    switch (static_cast<Kind>(kind)) {
    case Kind::LauncherPlay: {
        bool ready;
        {
            std::scoped_lock lock{S.lock};
            ready = !S.game.empty() && S.game_note.empty() && S.code == Code::Ready && !S.building && !S.playing &&
                    S.update != Snapshot::Update::Working;
#ifdef __ANDROID__
            ready = ready && S.place != Snapshot::Place::Moving;
#endif
        }
        if (ready) {
            rf_settings_save();
#ifdef __SWITCH__
            StartGame();   // (its window is the game's next)
#else
            if (StartGame()) video_show(0);
#endif
        }
        break;
    }
    case Kind::LauncherBuild: StartBuild(Target::Here); break;
    case Kind::LauncherBuildAndroid: StartBuild(Target::Android); break;
    case Kind::LauncherBuildSwitch: StartBuild(Target::Switch); break;
    case Kind::LauncherCancel: CancelBuild(); break;
#ifdef __ANDROID__
    case Kind::LauncherBrowse: PickFiles(1); break;
    case Kind::LauncherBrowseCode: PickFiles(2); break;
#else
    case Kind::LauncherBrowse: {
        std::string current;
        {
            std::scoped_lock lock{S.lock};
            current = S.game;
        }
        const std::string chosen = Browse(current);
        if (!chosen.empty()) SetGame(chosen);
        break;
    }
#endif
    case Kind::LauncherGame: SetGame(text ? text : ""); break;
    case Kind::LauncherFolder: OpenFolder(S.user); break;
    case Kind::LauncherImportSaves: ChooseSaves(); break;
    case Kind::LauncherImportConfirm: ConfirmSaves(); break;
    case Kind::LauncherImportCancel: CancelSaves(); break;
    case Kind::LauncherSavesFolder: OpenFolder(SaveFolder()); break;
    case Kind::LauncherUpdate: StartUpdate(); break;
#ifdef __ANDROID__
    case Kind::LauncherGpuDriver: {
        const std::string id = text ? text : "";
        if (id.empty() || GpuDriverId(id)) {
            SetGpuDriver(id);
            GpuDriverNote("", false);
        }
        break;
    }
    case Kind::LauncherGpuDriverInstall: rf_android_pick_gpu_driver(); break;
    case Kind::LauncherGpuDriverRemove: RemoveGpuDriver(text ? text : ""); break;
    case Kind::LauncherPlaceMove: AskPlace(); break;
    case Kind::LauncherPlaceConfirm: MovePlace(); break;
    case Kind::LauncherPlaceCancel: CancelPlace(); break;
#endif
    case Kind::LauncherUpdatePage: {
        std::string page;
        {
            std::scoped_lock lock{S.lock};
            page = S.update_page;
        }
        OpenPage(page);
        break;
    }
    case Kind::LauncherDiscord: OpenPage(RF_DISCORD_INVITE); break;
    case Kind::LauncherReportLogs: {
        auto logs = ScanLogs();
        std::scoped_lock lock{S.lock};
        S.report_logs = std::move(logs);
        S.dirty = true;
        break;
    }
    case Kind::LauncherReportSend: SendReport(text ? text : ""); break;
    case Kind::LauncherReportCancel: CancelReport(); break;
    case Kind::LauncherReportCodePage:
    case Kind::LauncherReportOpenIssue: {
        std::string page;
        {
            std::scoped_lock lock{S.lock};
            page = static_cast<Kind>(kind) == Kind::LauncherReportCodePage ? S.report_code_page : S.report_issue;
        }
        OpenPage(page);
        break;
    }
    case Kind::LauncherReportCopyCode: {
        std::string code;
        {
            std::scoped_lock lock{S.lock};
            code = S.report_code;
        }
        if (!code.empty()) SDL_SetClipboardText(code.c_str());
        break;
    }
    case Kind::LauncherReportNew: {
        std::scoped_lock lock{S.lock};
        if (S.report == Snapshot::Report::SigningIn || S.report == Snapshot::Report::Sending) break;
        S.report = Snapshot::Report::Idle;
        S.report_note.clear();
        S.report_issue.clear();
        S.dirty = true;
        break;
    }
    case Kind::LauncherReportLogsFolder: {
        std::error_code e;
        fs::create_directories(LogsFolder(), e);
        OpenFolder(LogsFolder());
        break;
    }
    case Kind::LauncherReportWebForm: {   // the form in the browser, and the logs folder to drag the log from
        OpenPage(std::string("https://github.com/") + ReportRepo + "/issues/new?template=bug_report.yml");
#if !defined(__ANDROID__) && !defined(__SWITCH__)
        std::error_code e;
        fs::create_directories(LogsFolder(), e);
        OpenFolder(LogsFolder());
#endif
        break;
    }
    case Kind::Quit: {
        std::scoped_lock lock{S.lock};
        S.quit = true;
        break;
    }
    default: break;
    }
}

#ifdef __ANDROID__
// RfActivity, on a thread of its own after the file picker: the GPU driver package unpacked into files/gpu_drivers/<id>
// (id empty: not installed, `note` says why, or nothing when the picker was closed). The launcher's thread applies it.
extern "C" JNIEXPORT void JNICALL Java_io_github_gminustwo_recompforce_RfActivity_gpuDriverInstalled(JNIEnv* env, jclass,
                                                                                                    jstring id, jstring note) {
    const auto text = [env](jstring s) {
        std::string out;
        if (const char* c = s ? env->GetStringUTFChars(s, nullptr) : nullptr) {
            out = c;
            env->ReleaseStringUTFChars(s, c);
        }
        return out;
    };
    const std::string i = text(id), n = text(note);
    std::scoped_lock lock{S.lock};
    S.installed = true;
    S.installed_id = i;
    S.installed_note = n;
}
// RfActivity, on its copying thread (FilePicks.java): how far the copy of what the picker chose is (what: 2 the game file,
// 3 the native code), then where it is, or why not. The launcher's thread applies it (ApplyPicked).
extern "C" JNIEXPORT void JNICALL Java_io_github_gminustwo_recompforce_RfActivity_filesProgress(JNIEnv*, jclass, jint what,
                                                                                            jlong done, jlong total) {
    std::scoped_lock lock{S.lock};
    S.pick = what - 1;
    S.pick_progress = total > 0 ? static_cast<float>(static_cast<double>(done) / static_cast<double>(total)) : -1.f;
    S.dirty = true;
}
extern "C" JNIEXPORT void JNICALL Java_io_github_gminustwo_recompforce_RfActivity_filesPicked(JNIEnv* env, jclass, jint what,
                                                                                          jstring path, jstring note) {
    const auto text = [env](jstring s) {
        std::string out;
        if (const char* c = s ? env->GetStringUTFChars(s, nullptr) : nullptr) {
            out = c;
            env->ReleaseStringUTFChars(s, c);
        }
        return out;
    };
    const std::string p = text(path), n = text(note);
    std::scoped_lock lock{S.lock};
    S.picked = what - 1;
    S.picked_path = p;
    S.picked_note = n;
}
#endif

namespace {

// The user folder, the working folder (the game's paths are user/...) and the log: the launcher's and the direct start's
void Setup() {
    S.root = DataRoot();
    std::error_code e;
    fs::create_directories(S.root / "user" / "rf", e);
    fs::current_path(S.root, e);   // the game runs here too: its paths are user/...
    S.user = S.root / "user";
    S.settings = S.user / "rf" / "settings.ini";
#ifdef __SWITCH__
    {   // the first start: what the Switch can keep up with, in place of a PC's 4x and 60 FPS (the menu changes it)
        std::error_code none;
        if (!fs::exists(S.settings, none)) WriteText(S.settings, "[General]\nframe_rate=60\n[native]\nresolution=2\nfilter=linear\n");
    }
#else   // (the Switch's session log has the launcher's lines too: the game runs in this same program, main.c)
#ifdef __ANDROID__
    {   // the first start: the Steam Deck's 3x (720p) in place of a PC's 4x
        std::error_code none;
        if (!fs::exists(S.settings, none)) WriteText(S.settings, "[General]\nframe_rate=60\n[native]\nresolution=3\n");
    }
#endif
    {   // the launcher's own log (a program without a console has no stderr)
        const fs::path log = S.user / "launcher.log";
#ifdef __ANDROID__
        S.game_ended_opening = video_game_ended_opening() != 0;   // (the GPU driver section)
#endif
        video_keep_crashed_log(Utf8(log).c_str());   // (Android: a start that ended while opening the graphics, video.c)
#ifdef _WIN32
        _wfreopen(log.c_str(), L"w", stderr);
#else
        std::freopen(log.c_str(), "w", stderr);
#endif
        setvbuf(stderr, nullptr, _IONBF, 0);
    }
#endif
    std::fprintf(stderr, "launcher: recomp-force %s, user folder %s\n", RF_NATIVE_VERSION, Utf8(S.user).c_str());
#ifdef _WIN32
    _putenv("PYTHONUNBUFFERED=1"); _putenv("PYTHONUTF8=1"); _putenv("PYTHONDONTWRITEBYTECODE=1");
    _putenv("PYTHONHOME="); _putenv("PYTHONPATH=");
#else
    setenv("PYTHONUNBUFFERED", "1", 1); setenv("PYTHONUTF8", "1", 1); setenv("PYTHONDONTWRITEBYTECODE", "1", 1);
    unsetenv("PYTHONHOME"); unsetenv("PYTHONPATH");
#endif
    rf_save_own();   // (the saves of before, into this game's own folder)
}

#if defined(__ANDROID__) || defined(__SWITCH__)
// A game file copied into the user folder (or its game/ folder): the first that can be the game, else the first found
std::string FindGame() {
    std::string first;
    for (const fs::path& dir : {S.user, S.user / "game", S.root}) {
        std::error_code e;
        for (const auto& entry : fs::directory_iterator(dir, e)) {
            std::string ext = Utf8(entry.path().extension());
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) { return std::tolower(ch); });
            if (ext != ".3ds" && ext != ".cci" && ext != ".cxi" && ext != ".zcci" && ext != ".zcxi") continue;
            const std::string path = Utf8(entry.path());
            if (CheckGame(path).empty()) return path;
            if (first.empty()) first = path;
        }
    }
    return first;
}
#endif

void ReadGame() {
    std::string game = Trim(ReadText(S.user / "rf" / "game-path.txt"));
#if defined(__ANDROID__) || defined(__SWITCH__)
    std::error_code e;
    if (game.empty() || !fs::is_regular_file(FromUtf8(game), e)) {   // copied in over USB: found there
        game = FindGame();
        if (!game.empty()) WriteText(S.user / "rf" / "game-path.txt", game + "\n");
    }
#endif
    std::scoped_lock lock{S.lock};
    S.game = game;
    S.game_note = CheckGame(S.game, &S.game_region);
#ifdef __ANDROID__
    if (S.game.empty()) S.game_note = "Choose your game file with Browse...: a decrypted .3ds, .cci, .cxi or .zcci.";
#elif defined(__SWITCH__)
    if (S.game.empty()) S.game_note = "Copy your game file, a decrypted .3ds, .cci, .cxi or .zcci, to the SD card's switch/recomp-force/user folder, then start Recomp Force again.";
#endif
}

// The launcher's window until it is closed. 0 when closed normally.
int Launcher() {
    const std::string settings = Utf8(S.settings);
    rf_settings_load(settings.c_str());
    rf_discord_start(1);   // Discord Rich Presence: "In the launcher" (discord.cpp)
    {
        char* base = SDL_GetBasePath();
        rf_mods_init(Utf8(S.user).c_str(), settings.c_str(), base ? base : "");
        if (base) SDL_free(base);
    }
    RfIni::File file(settings);
    rf_overlay_launcher(1);
    rf_overlay_start(0, static_cast<int>(file.Number("native", "resolution", 4)), file.Bool("native", "vsync", true),
                      static_cast<int>(file.Number("native", "volume", 100)),
                      static_cast<int>(file.Number("native", "aniso", 1)), file.String("native", "filter", "fsr") != "linear",
                      file.Bool("native", "power_saving", MSR::PowerSavingDefault()));
    ReadGame();
    CheckCode();
    S.report_logs = ScanLogs();   // (the REPORT tab's, there when it first shows; looked at again each time it does)
#ifdef __ANDROID__
    ReadGpuDriver();
    ReadPlace();
#endif
    video_option("layout", "single");
    video_option("renderer", file.String("native", "renderer", "auto").c_str());   // the launcher's window too
    if (video_init(3)) {
        std::fprintf(stderr, "launcher: no window (Vulkan or OpenGL 3.3 is needed)\n");
        video_explain(Utf8(S.user / "launcher.log").c_str());
        return 1;
    }
#ifdef __ANDROID__
    {   // Qualcomm's Adreno GPUs: what libadrenotools loads drivers for
        std::scoped_lock lock{S.lock};
        S.gpu_driver_option = video_gpu_vendor() == 0x5143;
        S.dirty = true;
    }
    std::fprintf(stderr, "launcher: GPU driver for the game: %s\n", !S.gpu_driver_option ? "the system's (not an Adreno GPU)"
                 : S.gpu_driver.empty() ? "the system's" : S.gpu_driver.c_str());
#endif
    Publish();
#ifdef __SWITCH__
    // no updates of its own yet: a new recomp-force.nro is copied over this one
#elif !defined(__ANDROID__)
    S.update_checker = std::thread([] { CleanUpdate(); CheckForUpdate(); });   // a newer release (the updates section)
#else
    S.update_checker = std::thread(CheckForUpdate);   // a newer APK, offered
    auto code_checked = std::chrono::steady_clock::now();   // (the native code's last look, below)
#endif
    for (;;) {
        bool playing;
        {
            std::scoped_lock lock{S.lock};
            if (S.quit) break;
            playing = S.playing;
        }
        if (playing) {   // the game runs: wait for it, the window hidden
            SDL_PumpEvents();
            const int code = Poll(S.game_process, false);
            if (code == -1) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; }
            std::fprintf(stderr, "launcher: the game ended (%d)\n", code);
            {
                std::scoped_lock lock{S.lock};
                Close(S.game_process);
                S.playing = false;
            }
            if (code == RF_EXIT_RESTART && StartGame()) continue;   // its menu's Restart
            rf_overlay_reload();   // what its menu changed
            CheckCode();
            rf_discord_hold(0);
            {   // the session just played is the newest log (the REPORT tab)
                auto logs = ScanLogs();
                std::scoped_lock lock{S.lock};
                S.report_logs = std::move(logs);
                S.dirty = true;
            }
            video_show(1);
        }
#ifdef __ANDROID__
        // The native code comes from a PC, often copied in while the launcher is open (or in the background, where
        // coming back to it resumes it): looked for again every 2 s (#58, #63: "Not built yet" until the app started again)
        if (const auto now = std::chrono::steady_clock::now(); now - code_checked >= std::chrono::seconds(2)) {
            code_checked = now;
            CheckCode();
        }
        ApplyInstalled();   // a GPU driver RfActivity unpacked
        ApplyPicked();      // the game file or the native code it copied in
#endif
        Publish();
        if (!video_frame()) break;   // the window was closed
        std::this_thread::sleep_for(std::chrono::milliseconds(4));   // the presentation paces it; without V-Sync too
    }
    CancelBuild();
    if (S.worker.joinable()) S.worker.join();
    if (S.saves_worker.joinable()) S.saves_worker.join();   // a search for saves (20000 folders at most)
    {   // a check or download still running: stopped (an update being put in place finishes first)
        std::scoped_lock lock{S.lock};
        Kill(S.update_tool);
    }
    if (S.update_checker.joinable()) S.update_checker.join();
    if (S.update_worker.joinable()) S.update_worker.join();
    {   // a report under way: stopped (its sign-in waits for the player; an upload ends with its request)
        std::scoped_lock lock{S.lock};
        S.report_cancel = true;
        Kill(S.report_tool);
    }
    if (S.report_worker.joinable()) S.report_worker.join();
    rf_discord_stop();
#ifdef __ANDROID__
    if (S.place_worker.joinable()) S.place_worker.join();   // a move: finished first
    if (!S.place_restart) rf_settings_save();   // (moved: saved before it, and the old place is gone)
#else
    rf_settings_save();
#endif
    video_shutdown();
#ifdef __ANDROID__
    if (S.place_restart) {   // moved: the launcher again, in its new place
        std::fprintf(stderr, "launcher: starting again in the new place\n");
        rf_android_relaunch(0, nullptr);
    }
#endif
    if (!S.restart_into.empty()) {   // an update: its program, in this one's place
        std::fprintf(stderr, "launcher: starting %s\n", Utf8(S.restart_into).c_str());
#ifdef _WIN32
        Child c;
        if (Spawn({Utf8(S.restart_into)}, S.restart_into.parent_path(), false, {}, false, c)) Close(c);
#elif defined(__SWITCH__)
        std::fprintf(stderr, "launcher: no updates of its own on the Switch\n");
#else
        unsetenv("LD_LIBRARY_PATH");   // this AppImage's libraries; the new one sets its own
        const std::string path = Utf8(S.restart_into);
        execl(path.c_str(), path.c_str(), static_cast<char*>(nullptr));
        std::fprintf(stderr, "launcher: could not start the new version\n");
#endif
    }
    return 0;
}

} // namespace

// This game's saves have a folder of their own, native-save/recomp-force. They were in native-save itself, as the other 3DS
// ports' are: with two of them in one folder (the AppImages with a user/ beside them) both had the same savedata, and a game
// that finds a save format there that is not its own formats it, which removes every file in it (3DNewLand's #62).
// The saves of before are copied over once, and stay where they were; until that has worked they are used there.
extern "C" const char* rf_save_default(void) {
    std::error_code e;
    if (!fs::exists("user/native-save/recomp-force", e) && SaveAt("user/native-save/savedata").files > 0) return "user/native-save";
    return "user/native-save/recomp-force";
}
extern "C" void rf_save_own(void) {   // the launcher's start and the game's (from the folder user/ is in)
    if (const char* dir = std::getenv("PWR_SAVE_DIR"); dir && *dir) return;   // (saves somewhere else: not these)
    const fs::path shared = fs::path("user") / "native-save", own = shared / "recomp-force", made = shared / "recomp-force.new";
    std::error_code e;
    if (fs::exists(own, e) || SaveAt(shared / "savedata").files == 0) return;
    fs::remove_all(made, e);
    e.clear();
    fs::create_directories(made / "savedata", e);
    for (fs::directory_iterator it(shared / "savedata", e), end; !e && it != end; it.increment(e)) {
        const std::string name = Lower(Utf8(it->path().filename()));
        if (!(OwnSaveFile(name))) continue;   // (its profileN.sav files; the rest are other games')
        fs::copy(it->path(), made / "savedata" / it->path().filename(), fs::copy_options::recursive, e);
        if (e) break;
    }
    std::error_code x;
    for (fs::recursive_directory_iterator it(made / "savedata", x), end; !e && !x && it != end; it.increment(x)) {   // as old as they were
        std::error_code t;
        if (!it->is_regular_file(t)) continue;
        if (const auto when = fs::last_write_time(shared / "savedata" / fs::relative(it->path(), made / "savedata", t), t); !t) fs::last_write_time(it->path(), when, t);
    }
    if (!e) {   // the game's own format (fs.c save_format_kept): the one there can be another game's
        const std::uint32_t format[4] = {512 * 0x200u, 0, 32, 1};
        std::ofstream out(made / "savedata" / ".format", std::ios::binary);
        out.write(reinterpret_cast<const char*>(format), sizeof format);
        out.close();
        if (!out) e = std::make_error_code(std::errc::io_error);
    }
    x.clear();
    if (!e && fs::is_directory(shared / "extdata", x)) fs::copy(shared / "extdata", made / "extdata", fs::copy_options::recursive, e);
    if (!e) fs::rename(made, own, e);
    if (e) {
        std::fprintf(stderr, "saves: they could not be copied to a folder of this game's own (%s): used where they are, in user/native-save\n", e.message().c_str());
        fs::remove_all(made, x);
        return;
    }
    std::fprintf(stderr, "saves: copied from user/native-save/savedata to this game's own folder, user/native-save/recomp-force (the old copy stays)\n");
}
// The game formats its save, which empties it (fs.c): the files there go to user/rf/save-backups first
extern "C" void rf_save_backup(const char* savedata) {
    const fs::path from = FromUtf8(savedata), backups = fs::path("user") / "rf" / "save-backups";
    if (SaveAt(from).files == 0) return;
    const std::string stamp = LocalTime(std::time(nullptr), "%Y-%m-%d_%H-%M-%S") + "_formatted";
    std::error_code e;
    fs::path to = backups / stamp;
    for (int n = 2; fs::exists(to, e); ++n) to = backups / (stamp + "_" + std::to_string(n));
    e.clear();
    fs::create_directories(to, e);
    if (!e) fs::copy(from, to / "savedata", fs::copy_options::recursive, e);
    std::fprintf(stderr, "saves: the game formats its save: the one there %s user/rf/save-backups/%s%s%s\n", e ? "could not be copied to" : "copied to",
                 Utf8(to.filename()).c_str(), e ? ": " : "", e ? e.message().c_str() : "");
}

extern "C" int rf_launcher_direct(void);
// main.c, when the program is started on its own: the launcher until it is closed. 0 when closed normally. On the Switch
// with Skip the launcher on (may_skip: not when the launcher itself was asked for), the game at once.
extern "C" int rf_launcher_main(int may_skip) {
#ifdef __SWITCH__
    if (may_skip && RfIni::File(Utf8(DataRoot() / "user" / "rf" / "settings.ini")).Bool("General", "skip_launcher", false)) return rf_launcher_direct();
#else
    (void)may_skip;
#endif
    Setup();
    return Launcher();
}

// main.c, --direct (recomp-force-direct.exe, the direct start section): Play at once, without the launcher's window, and
// again when the game's Restart asks; the game's exit code. The launcher when the game cannot start yet.
extern "C" int rf_launcher_direct(void) {
    direct_start = true;
    Setup();
    std::fprintf(stderr, "launcher: the direct start (--direct)\n");
    ReadGame();
    CheckCode();
    bool ready;
    {
        std::scoped_lock lock{S.lock};
        ready = !S.game.empty() && S.game_note.empty() && S.code == Code::Ready;
    }
    if (!ready) {
        std::fprintf(stderr, "launcher: the game cannot start yet (the game file or the native code): the launcher\n");
        return Launcher();
    }
#ifdef __SWITCH__
    StartGame();   // the game follows in this same program (main.c)
    return 0;
#endif
    for (;;) {
        if (!StartGame()) return 1;
        const int code = Poll(S.game_process, true);
        std::fprintf(stderr, "launcher: the game ended (%d)\n", code);
        {
            std::scoped_lock lock{S.lock};
            Close(S.game_process);
            S.playing = false;
        }
        if (code != RF_EXIT_RESTART) return code;
    }
}
