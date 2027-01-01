/* Online rooms for local play (2026-12-15, the user: "build it on cloudflare"): the game's Local Play carried between
 * copies over the internet without port forwarding. uds.c's protocol ("RFU1") runs unchanged; only its carrier differs:
 *   - the room service (the gminustwo ports' Cloudflare Worker, wss://relay.gminustwo.workers.dev; its code is in
 *     3DWorldRecomp's service/relay, shared by both ports, each game with its own rooms and public list) gives a hosting
 *     copy a room code, lists public rooms, passes the few messages two copies need to connect (WebRTC offer, answer and
 *     candidates) and hands out short-lived credentials for Cloudflare's relay (TURN);
 *   - each player's copy then connects to the host's over WebRTC (netrelay.cpp, libdatachannel): directly when a path
 *     works, else through Cloudflare's relay ("Direct first"); or only through the relay, so no address of a player
 *     reaches another ("Relay only"). Two channels: "ctrl" (reliable, in order) for joining and the room's players,
 *     "play" (unordered, no resends) for the game's packets and the pings, as UDP carries them otherwise.
 * uds.c sees each link as an address of its own, 127.255.0.N port 0 (never a real one): a joining player's link to a
 * room it found, or the host's link to one player. A room's details reach the game's search as a beacon from that
 * address; the join, the players and the game's packets then go through the link as they go through UDP otherwise.
 * The host's room is opened and kept current from uds.c's network thread (uo_tick, once a second): no hook in the
 * game's commands.
 * Settings (rf.h): online_mode (0 off, 1 direct first, 2 relay only: the default since 2026-12-15, the user: "Most people
 * will probably use the private relay"), online_public (listed for everyone), room_code (a
 * room to join). Tests: PWR_UDS_ONLINE=0|1|2, PWR_UDS_PUBLIC=0|1, PWR_UDS_ROOM=<code>, PWR_UDS_ROOM_FILE=<path> (a
 * player reads the code there), PWR_UDS_CODE_FILE=<path> (a host writes its code there: the log never shows a whole
 * code), PWR_UDS_SERVICE=<wss url>.
 * The log names no address: the library's lines go through netrelay.cpp's scrub, a room code shows its first two
 * characters. */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "netrelay.h"
#include "rf/rf.h"
#include "uds_online.h"

#define SERVICE_DEFAULT "wss://relay.gminustwo.workers.dev"
#define SERVICE_PROTO "1"
#define GAME_ID "000400000016e300"   /* Metroid Prime: Federation Force (USA) */
#define LINKS 24
#define PENDING 16

/* the uds.c side (uds.c): a message as if it came from that address; a link gone */
void uds_online_deliver(const struct sockaddr_in *from, const uint8_t *buf, size_t n);
void uds_online_gone(const struct sockaddr_in *a, const char *why);

enum { L_FREE, L_ROOM, L_MEMBER };   /* a room this player found (its link to the host) / the host's link to a player */
typedef struct { uint8_t *d; int n; } Msg;
typedef struct {
    int kind;
    char code[8];                    /* L_ROOM: the room's code */
    uint8_t info[UO_INFO_MAX]; int ninfo;   /* L_ROOM: its details (the host's beacon body) */
    double seen;                     /* L_ROOM: when its details last came */
    int seat;                        /* L_MEMBER: the service's seat for the player */
    int pc, ch[2], up, connecting;   /* the WebRTC connection, its channels open, both open; a join under way */
    double started;
    Msg pend[PENDING]; int npend;    /* sent before the channels opened */
    int gone;                        /* (told uds) */
} Link;

enum { SV_NONE, SV_HOST, SV_LOOK, SV_LOBBY };
static pthread_mutex_t O = PTHREAD_MUTEX_INITIALIZER;
static struct {
    Link l[LINKS];
    /* the service's socket: one at a time (the host's room, a room looked at by code, or the public list) */
    int ws, role, open, failed;
    char why[48];
    char code[8], token[80];         /* host: its room; look: the room looked at */
    NrIce ice[8]; int nice, relay;   /* the WebRTC servers the service gave (relay: TURN's among them) */
    int created;                     /* host: the room is made */
    uint8_t info[UO_INFO_MAX]; int ninfo, players, max, info_open, info_dirty; double info_sent;   /* host: the room now */
    double opened, lost_at, retry_at, listed;
    int look_link;                   /* look: the link of the room looked at */
    int join_link;                   /* look: the link wanting a seat ("join" sent once the room's details came) */
    double last_scan;                /* the game's last search */
    int logged_mode;
} S = { .look_link = -1, .join_link = -1 };

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
static const char *code2(const char *code, char out[8]) { snprintf(out, 8, "%.2s....", code[0] ? code : "--"); return out; }

/* ---- settings */
static int mode(void) {
    const char *e = getenv("PWR_UDS_ONLINE");
    if (e) return atoi(e) == 1 ? 1 : atoi(e) == 2 ? 2 : 0;
    const int m = rf_settings_online_mode();
    return m == 1 || m == 2 ? m : 0;
}
static int listed_public(void) { const char *e = getenv("PWR_UDS_PUBLIC"); return e ? atoi(e) != 0 : rf_settings_online_public(); }
static const char *service(void) { const char *e = getenv("PWR_UDS_SERVICE"); return e && *e ? e : SERVICE_DEFAULT; }
static void room_code(char out[8]) {   /* letters and digits, upper case ("r3 abcd" is R3ABCD); empty: none */
    char raw[64] = "";
    const char *e = getenv("PWR_UDS_ROOM"), *f = getenv("PWR_UDS_ROOM_FILE");
    if (f) { FILE *t = fopen(f, "r"); if (t) { if (!fgets(raw, sizeof raw, t)) raw[0] = 0; fclose(t); } }
    else if (e) snprintf(raw, sizeof raw, "%s", e);
    else rf_settings_room_code(raw, sizeof raw);
    int k = 0;
    for (const char *s = raw; *s && k < 6; s++)
        if ((*s >= '0' && *s <= '9') || (*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) out[k++] = (char)(*s >= 'a' ? *s - 32 : *s);
    out[k == 6 ? 6 : 0] = 0;
}

/* ---- links and their addresses */
static void addr_of(int i, struct sockaddr_in *a) {
    memset(a, 0, sizeof *a); a->sin_family = AF_INET; a->sin_addr.s_addr = htonl(0x7FFF0000u | (uint32_t)(i + 1)); a->sin_port = 0;
}
static int link_of(const struct sockaddr_in *a) {
    const uint32_t h = ntohl(a->sin_addr.s_addr);
    if (a->sin_port != 0 || (h & 0xFFFF0000u) != 0x7FFF0000u) return -1;
    const int i = (int)(h & 0xFFFF) - 1;
    return i >= 0 && i < LINKS ? i : -1;
}
int uo_is_addr(const struct sockaddr_in *a) { return link_of(a) >= 0; }
static int link_new(int kind) {
    for (int i = 0; i < LINKS; i++)   /* (seen: made now, so a room looked up by code waits for its details) */
        if (S.l[i].kind == L_FREE) { memset(&S.l[i], 0, sizeof S.l[i]); S.l[i].kind = kind; S.l[i].seen = now_s(); return i; }
    return -1;
}
static void link_free(int i) {   /* (under O) */
    Link *L = &S.l[i];
    if (L->pc) nr_pc_close(L->pc);
    for (int k = 0; k < L->npend; k++) free(L->pend[k].d);
    memset(L, 0, sizeof *L);
    if (S.look_link == i) S.look_link = -1;
    if (S.join_link == i) S.join_link = -1;
}
static int link_by_pc(int pc) { for (int i = 0; i < LINKS; i++) if (pc && S.l[i].pc == pc) return i; return -1; }
static int link_by_seat(int seat) { for (int i = 0; i < LINKS; i++) if (seat && S.l[i].kind == L_MEMBER && S.l[i].seat == seat) return i; return -1; }
static int link_by_code(const char *code) { for (int i = 0; i < LINKS; i++) if (S.l[i].kind == L_ROOM && !strcmp(S.l[i].code, code)) return i; return -1; }

/* ---- JSON (the service's messages: flat, ours) and base64 */
static const char *json_str(const char *j, const char *key, char *out, size_t n) {
    char pat[40]; snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(j, pat);
    if (!p) return NULL;
    p += strlen(pat);
    size_t k = 0;
    for (; *p && *p != '"'; p++) {
        char c = *p;
        if (c == '\\' && p[1]) {
            p++;
            c = *p == 'n' ? '\n' : *p == 'r' ? '\r' : *p == 't' ? '\t' : *p;
            if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) { char h[5] = { p[1], p[2], p[3], p[4], 0 }; c = (char)strtol(h, NULL, 16); p += 4; }
        }
        if (k + 1 < n) out[k++] = c;
    }
    if (n) out[k] = 0;
    return p;
}
static long json_int(const char *j, const char *key, long def) {
    char pat[40]; snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(j, pat);
    return p ? strtol(p + strlen(pat), NULL, 10) : def;
}
static int json_bool(const char *j, const char *key) {
    char pat[40]; snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(j, pat);
    if (!p) return 0;
    p += strlen(pat); while (*p == ' ') p++;
    return !strncmp(p, "true", 4);
}
static size_t json_esc(char *out, size_t cap, const char *s) {
    size_t k = 0;
    for (; *s && k + 7 < cap; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') out[k++] = '\\', out[k++] = (char)c;
        else if (c == '\n') out[k++] = '\\', out[k++] = 'n';
        else if (c == '\r') out[k++] = '\\', out[k++] = 'r';
        else if (c < 0x20) k += (size_t)snprintf(out + k, cap - k, "\\u%04x", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
    return k;
}
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void b64_enc(const uint8_t *d, size_t n, char *out) {
    size_t k = 0;
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        out[k++] = B64[v >> 18]; out[k++] = B64[(v >> 12) & 63];
        out[k++] = i + 1 < n ? B64[(v >> 6) & 63] : '='; out[k++] = i + 2 < n ? B64[v & 63] : '=';
    }
    out[k] = 0;
}
static int b64_dec(const char *s, uint8_t *out, int cap) {
    uint32_t v = 0; int bits = 0, k = 0;
    for (; *s && *s != '='; s++) {
        const char *c = strchr(B64, *s);
        if (!c) continue;
        v = v << 6 | (uint32_t)(c - B64); bits += 6;
        if (bits >= 8) { bits -= 8; if (k < cap) out[k++] = (uint8_t)(v >> bits); }
    }
    return k;
}
static int json_info(const char *j, uint8_t *out) {   /* a room's details: the host's beacon body, whole or not at all */
    char b[(UO_INFO_MAX + 2) / 3 * 4 + 8];
    if (!json_str(j, "info", b, sizeof b)) return 0;
    const int n = b64_dec(b, out, UO_INFO_MAX);
    return n == UO_INFO_MAX ? n : 0;
}
static void json_ice(const char *j) {   /* ice: [{urls: [...], username, credential}, ...] */
    S.nice = 0;
    const char *p = strstr(j, "\"ice\":[");
    if (!p) return;
    p += 7;
    while (*p && *p != ']' && S.nice < (int)(sizeof S.ice / sizeof *S.ice)) {
        const char *o = strchr(p, '{'), *end = o ? strchr(o, '}') : NULL;
        if (!o || !end) break;
        char obj[2048];
        const size_t n = (size_t)(end - o + 1) < sizeof obj - 1 ? (size_t)(end - o + 1) : sizeof obj - 1;
        memcpy(obj, o, n); obj[n] = 0;
        char user[256] = "", pass[256] = "";
        json_str(obj, "username", user, sizeof user); json_str(obj, "credential", pass, sizeof pass);
        const char *u = strstr(obj, "\"urls\":");
        if (u) u = strchr(u, '[');
        const char *close = u ? strchr(u, ']') : NULL;
        for (const char *q = u; q && close && q < close && S.nice < (int)(sizeof S.ice / sizeof *S.ice);) {
            const char *a = strchr(q, '"');
            if (!a || a > close) break;
            const char *b = strchr(a + 1, '"');
            if (!b) break;
            NrIce *ice = &S.ice[S.nice];
            const size_t un = (size_t)(b - a - 1) < sizeof ice->url - 1 ? (size_t)(b - a - 1) : sizeof ice->url - 1;
            memcpy(ice->url, a + 1, un); ice->url[un] = 0;
            snprintf(ice->user, sizeof ice->user, "%s", user); snprintf(ice->pass, sizeof ice->pass, "%s", pass);
            if (!strncmp(ice->url, "stun:", 5) || !strncmp(ice->url, "turn:", 5)) S.nice++;
            q = b + 1;
        }
        p = end + 1;
    }
}

/* ---- the service's socket (under O) */
static const char *svc_why(const char *why) {
    if (!strcmp(why, "update")) return "this copy is too old for the room service: update it";
    if (!strcmp(why, "no-room")) return "no open room has that code";
    if (!strcmp(why, "full")) return "the room is full";
    if (!strcmp(why, "closed")) return "the room is closed to new players";
    if (!strcmp(why, "game")) return "the room service doesn't take this game";
    if (!strcmp(why, "busy") || !strcmp(why, "limit") || !strcmp(why, "capacity")) return "the room service is busy: try again in a minute";
    if (!strcmp(why, "unreachable")) return "the room service can't be reached (no internet connection?)";
    return why;
}
static void svc_send(const char *json) { if (S.ws && S.open) nr_ws_send(S.ws, json); }
static void svc_open(int role, const char *path) {
    if (S.ws) nr_ws_close(S.ws);
    S.ws = 0; S.open = 0; S.role = role; S.failed = 0; S.why[0] = 0; S.created = 0; S.nice = 0; S.relay = 0;
    char url[512]; snprintf(url, sizeof url, "%s%s", service(), path);
    if (S.logged_mode != mode()) {   /* (once a mode: which service; another one's address may be personal) */
        S.logged_mode = mode();
        fprintf(stderr, "uds: [net] online rooms: %s, through %s\n", mode() == 2 ? "relay only" : "direct first",
                getenv("PWR_UDS_SERVICE") ? "another room service" : "the port's room service");
    }
    S.ws = nr_ws_open(url);
    S.opened = now_s();
    if (!S.ws) { S.failed = 1; snprintf(S.why, sizeof S.why, "unreachable"); }
}
static void svc_close(void) {
    if (S.ws) { if (S.role == SV_HOST && S.created) svc_send("{\"t\":\"close\"}"); nr_ws_close(S.ws); }
    S.ws = 0; S.open = 0; S.role = SV_NONE; S.created = 0; S.code[0] = 0; S.token[0] = 0; S.lost_at = 0; S.look_link = -1; S.join_link = -1;
}
static void svc_host(void) {
    char path[160];
    if (S.created && S.token[0]) {   /* (back after the socket dropped: the room waits a minute for its host) */
        char code[8], token[80];
        snprintf(code, sizeof code, "%s", S.code); snprintf(token, sizeof token, "%s", S.token);
        snprintf(path, sizeof path, "/v1/host/%s?token=%s&proto=" SERVICE_PROTO, code, token);
        const int ws = S.ws; S.ws = 0; if (ws) nr_ws_close(ws);
        svc_open(SV_HOST, path);
        snprintf(S.code, sizeof S.code, "%s", code); snprintf(S.token, sizeof S.token, "%s", token); S.created = 1;
        return;
    }
    svc_open(SV_HOST, "/v1/host?game=" GAME_ID "&proto=" SERVICE_PROTO);
}
static void svc_look(const char *code) {
    char path[64]; snprintf(path, sizeof path, "/v1/join/%s?proto=" SERVICE_PROTO, code);
    svc_open(SV_LOOK, path);
    snprintf(S.code, sizeof S.code, "%s", code);
}
static void svc_room_json(char *out, size_t cap, const char *t) {
    char b64[(UO_INFO_MAX + 2) / 3 * 4 + 8];
    b64_enc(S.info, (size_t)S.ninfo, b64);
    if (!strcmp(t, "create")) {
        char name[64]; json_esc(name, sizeof name, rf_settings_player_name());
        snprintf(out, cap, "{\"t\":\"create\",\"scene\":0,\"max\":%d,\"name\":\"%s\",\"public\":%s,\"info\":\"%s\"}",
                 S.max < 2 ? 2 : S.max > 8 ? 8 : S.max, name, listed_public() ? "true" : "false", b64);
    } else snprintf(out, cap, "{\"t\":\"info\",\"info\":\"%s\",\"players\":%d,\"open\":%s}", b64, S.players < 1 ? 1 : S.players > 8 ? 8 : S.players,
                    S.info_open ? "true" : "false");
}

/* ---- WebRTC (under O) */
static void signal_out(int i, int desc, const char *text) {   /* a connection's own description or candidate, to the other side */
    const char *nl = strchr(text, '\n');
    if (!nl) return;
    const size_t n = strlen(text) * 2 + 64;
    char *a = malloc(n), *b = malloc(n), *msg = malloc(2 * n + 160), *head = malloc((size_t)(nl - text) + 1);
    if (a && b && msg && head) {
        memcpy(head, text, (size_t)(nl - text)); head[nl - text] = 0;
        json_esc(a, n, head); json_esc(b, n, nl + 1);
        char to[24] = "";
        if (S.l[i].kind == L_MEMBER) snprintf(to, sizeof to, "\"to\":%d,", S.l[i].seat);
        if (desc) snprintf(msg, 2 * n + 160, "{\"t\":\"signal\",%s\"data\":{\"type\":\"%s\",\"sdp\":\"%s\"}}", to, a, b);
        else snprintf(msg, 2 * n + 160, "{\"t\":\"signal\",%s\"data\":{\"mid\":\"%s\",\"cand\":\"%s\"}}", to, a, b);
        svc_send(msg);
    }
    free(a); free(b); free(msg); free(head);
}
static void signal_in(int from, const char *j) {   /* the other side's description or candidate */
    const int i = S.role == SV_HOST ? link_by_seat(from) : S.join_link >= 0 ? S.join_link : S.look_link;
    if (i < 0) return;
    Link *L = &S.l[i];
    const size_t n = strlen(j) + 1;
    char *v = malloc(n), type[16] = "", mid[32] = "";
    if (!v) return;
    if (json_str(j, "cand", v, n)) { json_str(j, "mid", mid, sizeof mid); if (L->pc) nr_pc_candidate(L->pc, mid, v); }
    else if (json_str(j, "type", type, sizeof type) && json_str(j, "sdp", v, n)) {
        if (!strcmp(type, "offer") && L->kind == L_MEMBER && !L->pc) {
            if (mode() == 2 && !S.relay) fprintf(stderr, "uds: [net] a player can't connect: the relay isn't available (%s)\n", S.why[0] ? S.why : "no credentials");
            else { L->pc = nr_pc_new(S.ice, S.nice, mode() == 2, 0); L->started = now_s(); if (L->pc) nr_pc_remote(L->pc, "offer", v); }
        } else if (!strcmp(type, "answer") && L->kind == L_ROOM && L->pc) nr_pc_remote(L->pc, "answer", v);
    }
    free(v);
}
static void flush(int i) {   /* the channels are open: what waited goes */
    Link *L = &S.l[i];
    for (int k = 0; k < L->npend; k++) { nr_pc_send(L->pc, 0, L->pend[k].d, L->pend[k].n); free(L->pend[k].d); }
    L->npend = 0;
}

/* a link gone: uds told (after O is let go), the link freed */
typedef struct { struct sockaddr_in a; char why[64]; } Gone;
static Gone g_gone[LINKS]; static int g_ngone;
static void link_lost(int i, const char *why) {
    Link *L = &S.l[i];
    if (!L->gone && (L->up || L->connecting) && g_ngone < LINKS) { addr_of(i, &g_gone[g_ngone].a); snprintf(g_gone[g_ngone].why, sizeof g_gone[0].why, "%s", why); g_ngone++; }
    if (L->kind == L_ROOM) {   /* (the room itself stays listed while its details keep coming) */
        if (L->pc) nr_pc_close(L->pc);
        for (int k = 0; k < L->npend; k++) free(L->pend[k].d);
        L->pc = 0; L->ch[0] = L->ch[1] = 0; L->up = 0; L->connecting = 0; L->npend = 0;
        if (S.join_link == i) S.join_link = -1;
    } else link_free(i);
}

/* ---- the service's messages (under O) */
static void svc_lost(const char *why) {
    const int role = S.role;
    if (S.ws) nr_ws_close(S.ws);
    S.ws = 0; S.open = 0;
    if (role == SV_HOST && S.created) {
        if (!S.lost_at) { S.lost_at = now_s(); fprintf(stderr, "uds: [net] the room service's connection dropped: reconnecting\n"); }
        S.retry_at = now_s() + 3;
        return;
    }
    if (!S.failed) {
        S.failed = 1;
        if (!S.why[0]) snprintf(S.why, sizeof S.why, "%s", why && *why ? "unreachable" : "closed");
        if (role == SV_HOST) fprintf(stderr, "uds: [net] the room service: %s - players can't join this room\n", svc_why(S.why));
        else if (why && *why) fprintf(stderr, "uds: [net] the room service's connection failed: %s\n", why);
    }
}
static void svc_message(const char *j) {
    char t[24], c2[8];
    if (!json_str(j, "t", t, sizeof t)) return;
    if (getenv("PWR_UDS_TRACE")) fprintf(stderr, "uds: [net] the room service says %s (%zu bytes)\n", t, strlen(j));
    if (!strcmp(t, "hello")) {   /* host: a code held for the room; make it */
        json_str(j, "code", S.code, sizeof S.code);
        char msg[2048]; svc_room_json(msg, sizeof msg, "create"); svc_send(msg);
    } else if (!strcmp(t, "created")) {
        json_str(j, "code", S.code, sizeof S.code); json_str(j, "token", S.token, sizeof S.token);
        json_ice(j);
        S.relay = json_bool(j, "relay");
        if (!S.relay) json_str(j, "why", S.why, sizeof S.why);
        S.created = 1; S.info_sent = now_s(); S.info_dirty = 0;
        fprintf(stderr, "uds: [net] online room %s open (%.0f ms)%s; relay %s\n", code2(S.code, c2), 1000 * (now_s() - S.opened),
                listed_public() ? ", listed for everyone" : ", joined by its code", S.relay ? "ready" : S.why[0] ? S.why : "unavailable");
        const char *f = getenv("PWR_UDS_CODE_FILE");
        FILE *cf = f ? fopen(f, "w") : NULL;
        if (cf) { fprintf(cf, "%s\n", S.code); fclose(cf); }
    } else if (!strcmp(t, "resumed")) {
        fprintf(stderr, "uds: [net] back on the room service after %.0f ms\n", 1000 * (now_s() - S.lost_at));
        S.lost_at = 0; S.info_sent = 0; S.info_dirty = 1;
    } else if (!strcmp(t, "member")) {   /* host: a player has a seat; its offer follows */
        const int seat = (int)json_int(j, "id", 0);
        if (seat > 0) {
            int old = link_by_seat(seat);
            if (old >= 0) {
                /* the seat was reused: the old link (up) keeps playing without a seat, or a failed join is dropped */
                if (S.l[old].up) S.l[old].seat = 0; else link_free(old);
            }
            const int i = link_new(L_MEMBER);
            if (i >= 0) { S.l[i].seat = seat; S.l[i].started = now_s(); S.l[i].connecting = 1; }
        }
    } else if (!strcmp(t, "left")) {   /* host: a player's service socket closed: before its connection came up, it gave up */
        const int i = link_by_seat((int)json_int(j, "id", 0));
        if (i >= 0) {
            if (!S.l[i].up) { fprintf(stderr, "uds: [net] a joining player gave up\n"); link_free(i); }
            else S.l[i].seat = 0;   /* (its connection is up: free the seat for the next player, keep the link) */
        }
    } else if (!strcmp(t, "signal")) signal_in((int)json_int(j, "from", 0), j);
    else if (!strcmp(t, "room")) {   /* look: the room's details, now and when they change */
        uint8_t info[UO_INFO_MAX];
        const int i = S.look_link;
        if (i >= 0 && json_info(j, info)) {
            if (!S.l[i].ninfo) fprintf(stderr, "uds: [net] online room %s found (%ld of %ld players)\n", code2(S.l[i].code, c2), json_int(j, "players", 0), json_int(j, "max", 0));
            memcpy(S.l[i].info, info, sizeof info); S.l[i].ninfo = UO_INFO_MAX; S.l[i].seen = now_s();
        } else if (i >= 0) fprintf(stderr, "uds: [net] online room %s: its details didn't arrive whole\n", code2(S.l[i].code, c2));
        if (i >= 0 && S.join_link == i) svc_send("{\"t\":\"join\"}");
    } else if (!strcmp(t, "joined")) {   /* look: a seat; the connection to the host starts here (this side offers) */
        json_ice(j);
        S.relay = json_bool(j, "relay");
        if (!S.relay) json_str(j, "why", S.why, sizeof S.why);
        const int i = S.join_link;
        if (i < 0) return;
        Link *L = &S.l[i];
        if (mode() == 2 && !S.relay) { fprintf(stderr, "uds: [net] can't join: the relay isn't available (%s)\n", S.why[0] ? S.why : "no credentials"); link_lost(i, "no relay"); return; }
        L->pc = nr_pc_new(S.ice, S.nice, mode() == 2, 1);
        L->started = now_s();
        if (!L->pc) link_lost(i, "no connection");
    } else if (!strcmp(t, "rooms")) {   /* lobby: [{code, name, players, max, info}] */
        const char *p = strstr(j, "\"rooms\":[");
        const double t0 = now_s();
        while (p) {
            const char *o = strchr(p + 1, '{'), *end = o ? strchr(o, '}') : NULL;
            if (!o || !end) break;
            const size_t n = (size_t)(end - o + 1);
            char *obj = malloc(n + 1);
            if (!obj) break;
            memcpy(obj, o, n); obj[n] = 0;
            char code[8] = ""; uint8_t info[UO_INFO_MAX];
            if (json_str(obj, "code", code, sizeof code) && strlen(code) == 6 && json_info(obj, info)) {
                int i = link_by_code(code);
                if (i < 0 && (i = link_new(L_ROOM)) >= 0) snprintf(S.l[i].code, sizeof S.l[i].code, "%s", code);
                if (i >= 0) { memcpy(S.l[i].info, info, sizeof info); S.l[i].ninfo = UO_INFO_MAX; S.l[i].seen = t0; }
            }
            free(obj);
            p = end;
        }
    } else if (!strcmp(t, "closed")) {
        json_str(j, "why", S.why, sizeof S.why);
        if (S.role == SV_LOOK && S.look_link >= 0 && !S.l[S.look_link].up) S.l[S.look_link].seen = 0;
        S.failed = 1;
    } else if (!strcmp(t, "error")) {
        json_str(j, "why", S.why, sizeof S.why);
        S.failed = 1;
        static char told[48];
        if (strcmp(told, S.why)) { snprintf(told, sizeof told, "%s", S.why); fprintf(stderr, "uds: [net] the room service: %s\n", svc_why(S.why)); }
        if (S.join_link >= 0) link_lost(S.join_link, svc_why(S.why));
    }
}

/* ---- uds.c's calls */
/* (under uds's lock) a message to a link's address: through its connection, or kept until it opens (the first one also
   starts a join to the room behind the address). Returns 0: not a link's address. */
int uo_send(const struct sockaddr_in *a, const uint8_t *buf, size_t n, int unreliable) {
    const int i = link_of(a);
    if (i < 0) return 0;
    pthread_mutex_lock(&O);
    Link *L = &S.l[i];
    if (L->up) {
        if (!nr_pc_send(L->pc, unreliable && L->ch[1] ? 1 : 0, buf, (int)n) && !unreliable) nr_pc_send(L->pc, 0, buf, (int)n);
    } else if (!unreliable && L->kind != L_FREE && L->npend < PENDING) {
        for (int k = 0; k < L->npend; k++)
            if (L->pend[k].n == (int)n && !memcmp(L->pend[k].d, buf, n)) { pthread_mutex_unlock(&O); return 1; }
        uint8_t *d = malloc(n);
        if (d) { memcpy(d, buf, n); L->pend[L->npend].d = d; L->pend[L->npend].n = (int)n; L->npend++; }
        if (L->kind == L_ROOM && !L->connecting) {   /* a join: a seat in the room first */
            char c2[8];
            L->connecting = 1; L->started = now_s();
            fprintf(stderr, "uds: [net] joining online room %s\n", code2(L->code, c2));
            S.join_link = i;
            if (S.role == SV_LOOK && S.look_link == i && S.open) svc_send("{\"t\":\"join\"}");
            else { svc_look(L->code); S.look_link = i; }
        }
    }
    pthread_mutex_unlock(&O);
    return 1;
}

/* (under uds's lock) the game searched: the service asked too (the room of the code typed, else the public list), and the
   rooms known, as beacons (each from its link's address) */
int uo_scan(struct sockaddr_in *addrs, uint8_t (*infos)[UO_INFO_MAX], int cap) {
    if (!mode() || !nr_available()) return 0;
    pthread_mutex_lock(&O);
    const double t = now_s();
    S.last_scan = t;
    char code[8];
    room_code(code);
    if (S.role != SV_HOST && S.join_link < 0) {
        if (code[0]) {
            int i = link_by_code(code);
            if (i < 0 && (i = link_new(L_ROOM)) >= 0) snprintf(S.l[i].code, sizeof S.l[i].code, "%s", code);
            if (i >= 0 && (S.role != SV_LOOK || strcmp(S.code, code) || (!S.ws && t - S.opened > 5))) { svc_look(code); S.look_link = i; }
        } else if (S.role != SV_LOBBY || (!S.ws && t - S.opened > 5)) svc_open(SV_LOBBY, "/v1/lobby?game=" GAME_ID "&proto=" SERVICE_PROTO);
        else if (S.open && t - S.listed > 2.5) { svc_send("{\"t\":\"list\"}"); S.listed = t; }
    }
    int n = 0;
    for (int i = 0; i < LINKS && n < cap; i++) {
        Link *L = &S.l[i];
        if (S.role == SV_LOOK && S.look_link == i && S.open && L->ninfo) L->seen = t;   /* (watched: its changes would come) */
        if (L->kind != L_ROOM || L->ninfo != UO_INFO_MAX || t - L->seen > 12) continue;
        if (code[0] && strcmp(L->code, code) && !L->up && !L->connecting) continue;   /* (a code typed: that room) */
        addr_of(i, &addrs[n]); memcpy(infos[n], L->info, UO_INFO_MAX); n++;
    }
    pthread_mutex_unlock(&O);
    return n;
}

/* (uds's network thread, once a second, under uds's lock) the host's room kept as the game's network is: opened while it
   hosts (info: its beacon body), changed when its players or data change, closed when it stops; old rooms let go */
void uo_tick(int hosting, const uint8_t *info, int ninfo, int players, int max, const struct sockaddr_in *joined) {
    if (!nr_available()) return;
    pthread_mutex_lock(&O);
    const double t = now_s();
    const int on = mode() != 0;
    if (hosting && on) {
        if (ninfo != S.ninfo || memcmp(info, S.info, (size_t)ninfo) || players != S.players) S.info_dirty = 1;
        memcpy(S.info, info, (size_t)ninfo); S.ninfo = ninfo; S.players = players; S.max = max; S.info_open = players < max;
        if (S.role != SV_HOST) { svc_close(); S.created = 0; S.token[0] = 0; svc_host(); }
        else if (!S.ws && S.lost_at && t >= S.retry_at) {
            if (t - S.lost_at > 55) { fprintf(stderr, "uds: [net] the room service stayed out of reach: new players can't join this room (those in it play on)\n"); S.lost_at = 0; S.failed = 1; }
            else svc_host();
        } else if (S.created && S.open && S.info_dirty && t - S.info_sent >= 2) {   /* (at most every 2 s) */
            char msg[2048]; svc_room_json(msg, sizeof msg, "info"); svc_send(msg); S.info_sent = t; S.info_dirty = 0;
        }
    } else if (S.role == SV_HOST) {   /* the game stopped hosting: the room closes, its links with it */
        if (S.created) fprintf(stderr, "uds: [net] online room closed\n");
        svc_close();
        for (int i = 0; i < LINKS; i++) if (S.l[i].kind == L_MEMBER) link_free(i);
    }
    if (!hosting) {
        if ((S.role == SV_LOBBY || (S.role == SV_LOOK && S.join_link < 0)) && t - S.last_scan > 15) svc_close();   /* (not searching any more) */
        const int in = joined ? link_of(joined) : -1;
        for (int i = 0; i < LINKS; i++) {
            Link *L = &S.l[i];
            if (L->kind != L_ROOM) continue;
            if ((L->up || L->connecting) && i != in && t - L->started > 3) {   /* (the game left that room: its connection closes) */
                char c2[8];
                fprintf(stderr, "uds: [net] left online room %s\n", code2(L->code, c2));
                L->gone = 1; link_lost(i, "left");
            } else if (!L->up && !L->connecting && t - L->seen > 30 && i != S.look_link) link_free(i);
            else if (L->connecting && !L->up && t - L->started > 25) link_lost(i, "it didn't come up in 25 s");
        }
    }
    for (int i = 0; i < LINKS; i++)
        if (S.l[i].kind == L_MEMBER && !S.l[i].up && t - S.l[i].started > 30) { fprintf(stderr, "uds: [net] a joining player didn't connect in 30 s: let go\n"); link_free(i); }
    pthread_mutex_unlock(&O);
}

/* (uds's network thread, uds's lock not held) the library's events: the service's messages, the connections' setup, the
   links' messages handed to uds as from their addresses */
void uo_poll(void) {
    if (!nr_available()) return;
    nr_wake_drain();
    NrEvent e;
    for (;;) {
        pthread_mutex_lock(&O);
        if (!nr_next(&e)) { pthread_mutex_unlock(&O); break; }
        const int i = e.kind >= NR_PC_DESC ? link_by_pc(e.id) : -1;
        struct sockaddr_in from; int deliver = 0;
        char c2[8];
        switch (e.kind) {
        case NR_WS_OPEN:
            if (e.id == S.ws) { S.open = 1; if (S.role == SV_LOBBY) { svc_send("{\"t\":\"list\"}"); S.listed = now_s(); } }
            break;
        case NR_WS_TEXT: if (e.id == S.ws && e.text) svc_message(e.text); break;
        case NR_WS_CLOSED: if (e.id == S.ws) svc_lost(e.text); break;
        case NR_PC_DESC: case NR_PC_CAND: if (i >= 0 && e.text) signal_out(i, e.kind == NR_PC_DESC, e.text); break;
        case NR_PC_STATE:
            if (i < 0) break;
            if (e.value == 2 && !S.l[i].up) {
                char route[16]; int rtt;
                nr_pc_route(S.l[i].pc, route, sizeof route, &rtt);
                if (S.l[i].kind == L_MEMBER) fprintf(stderr, "uds: [net] a player's connection is up in %.0f ms (%s)\n", 1000 * (now_s() - S.l[i].started), route[0] ? route : "?");
                else fprintf(stderr, "uds: [net] connection to online room %s up in %.0f ms (%s)\n", code2(S.l[i].code, c2), 1000 * (now_s() - S.l[i].started), route[0] ? route : "?");
            } else if (e.value == 4) link_lost(i, S.l[i].up ? "the connection failed" : "no path between the copies (firewall?)");
            else if (e.value == 5 && S.l[i].up) link_lost(i, "the connection closed");
            break;
        case NR_CH_OPEN:
            if (i < 0) break;
            S.l[i].ch[e.value & 1] = 1;
            if (S.l[i].ch[0] && S.l[i].ch[1] && !S.l[i].up) {
                S.l[i].up = 1; S.l[i].connecting = 0;
                flush(i);
                if (S.l[i].kind == L_ROOM && S.role == SV_LOOK && S.join_link == i) { svc_close(); }   /* (in the room: the service's part is done) */
            }
            break;
        case NR_CH_CLOSED: if (i >= 0 && e.value == 0 && S.l[i].up) link_lost(i, "the connection closed"); break;
        case NR_CH_MSG: if (i >= 0 && e.data && e.len > 0) { addr_of(i, &from); deliver = 1; } break;
        }
        Gone gone[LINKS]; const int ngone = g_ngone;
        memcpy(gone, g_gone, sizeof(Gone) * (size_t)ngone); g_ngone = 0;
        pthread_mutex_unlock(&O);
        if (deliver) uds_online_deliver(&from, e.data, (size_t)e.len);
        for (int k = 0; k < ngone; k++) uds_online_gone(&gone[k].a, gone[k].why);
        free(e.text); free(e.data);
    }
}

intptr_t uo_wake_socket(void) { return nr_available() ? nr_wake_socket() : -1; }

/* (uds's [net] line) a link's route: "direct" / "relay", "" when not a link */
void uo_route(const struct sockaddr_in *a, char *out, size_t n) {
    if (n) out[0] = 0;
    const int i = link_of(a);
    if (i < 0) return;
    pthread_mutex_lock(&O);
    if (S.l[i].pc) { int rtt; nr_pc_route(S.l[i].pc, out, n, &rtt); }
    pthread_mutex_unlock(&O);
}

/* (the menu) the room this copy hosts: its code, players; 0 when none */
int uds_online_room(char *code, size_t n, int *players, int *max) {
    pthread_mutex_lock(&O);
    const int have = S.role == SV_HOST && S.created && S.code[0];
    if (n) snprintf(code, n, "%s", have ? S.code : "");
    if (players) *players = S.players;
    if (max) *max = S.max;
    pthread_mutex_unlock(&O);
    return have;
}
/* (the menu) online rooms built in, and what the service last said, in words ("" when nothing to say) */
int uds_online_available(void) { return nr_available(); }
void uds_online_status(char *out, size_t n) {
    pthread_mutex_lock(&O);
    snprintf(out, n, "%s", S.failed && S.why[0] ? svc_why(S.why) : "");
    pthread_mutex_unlock(&O);
}
