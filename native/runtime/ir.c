/* ir:USER with a Circle Pad Pro always connected, as Azahar has it (ir_user.cpp, extra_hid.cpp) and as the New 3DS's
 * system emulates one for the games that support it: the game's second stick (the right stick) and ZL and ZR.
 *
 * The game gives the service a block of its own memory (InitializeIrNopShared): a 16-byte header (connection status,
 * role, connected...), then the receive ring the service fills: its info (begin, end, count) at +0x10, the packets'
 * {offset, size} at +0x20, and their bytes after those. Each packet is 0xA5, the network id, the payload's size, the
 * payload and a CRC-8 (polynomial 7). The game asks the pad (SendIrNop) for its calibration (request 2: answered 0x11)
 * and to report every so many milliseconds (request 1); each report (0x10) holds the right stick as two 12-bit values
 * (center 0x800) and ZL, ZR and R as bits set while NOT held. The game takes packets out with ReleaseReceivedData. */
#include "kernel.h"
#include "input.h"
#include "state.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HDR(id, normal, translate) (((uint32_t)(id) << 16) | ((normal) << 6) | (translate))

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t mem;                      /* the game's block (its address), 0 before InitializeIrNopShared */
    uint32_t packets, data_size;       /* the receive ring: packet slots and data bytes */
    uint32_t begin, end, count;        /* its info, as written at mem + 0x10 */
    int connected;
    int period_ms;                     /* the reports' interval (request 1), 0: none asked for */
    double next;                       /* the next report's time */
    uint32_t ev_receive, ev_send, ev_status;   /* handles */
} ir;

static uint8_t crc8(const uint8_t *p, size_t n) {
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) { c ^= p[i]; for (int b = 0; b < 8; b++) c = (uint8_t)(c & 0x80 ? (c << 1) ^ 7 : c << 1); }
    return c;
}

static void write_info(void) {
    if (!ir.mem) return;
    wr32(ir.mem + 0x10, ir.begin); wr32(ir.mem + 0x14, ir.end); wr32(ir.mem + 0x18, ir.count); wr32(ir.mem + 0x1C, 0);
}

static void signal_handle(uint32_t h) { KObject *o = h ? k_obj(h) : NULL; if (o) k_signal(o); }

/* under L: a packet with this payload into the receive ring (dropped when it is full, as the pad's are) */
static void put_packet(const uint8_t *payload, uint32_t size) {
    if (!ir.mem || !ir.packets || size >= 0x4000) return;
    uint8_t pk[0x4010]; uint32_t n = 0;
    pk[n++] = 0xA5; pk[n++] = rd8(ir.mem + 0x0D);   /* the network id */
    if (size < 0x40) pk[n++] = (uint8_t)size; else { pk[n++] = (uint8_t)(size >> 8 | 0x40); pk[n++] = (uint8_t)size; }
    memcpy(pk + n, payload, size); n += size;
    pk[n] = crc8(pk, n); n++;
    uint32_t at;
    if (ir.count == ir.packets) return;
    if (!ir.count) { at = 0; if (n > ir.data_size) return; }
    else {
        const uint32_t last = (ir.end + ir.packets - 1) % ir.packets;
        const uint32_t first_off = rd32(ir.mem + 0x20 + 8 * ir.begin), last_off = rd32(ir.mem + 0x20 + 8 * last), last_size = rd32(ir.mem + 0x24 + 8 * last);
        at = (last_off + last_size) % ir.data_size;
        if (n > (first_off + ir.data_size - at) % ir.data_size) return;
    }
    wr32(ir.mem + 0x20 + 8 * ir.end, at); wr32(ir.mem + 0x24 + 8 * ir.end, n);
    const uint32_t data = ir.mem + 0x20 + 8 * ir.packets;
    for (uint32_t i = 0; i < n; i++) wr8(data + (at + i) % ir.data_size, pk[i]);
    ir.end = (ir.end + 1) % ir.packets; ir.count++;
    write_info();
}

/* the pad's calibration as Azahar's ExtraHID gives it (four records: center 0x800, scale 0.57) */
static const uint8_t calibration[0x40] = {
    0x00, 0x00, 0x08, 0x80, 0x85, 0xEB, 0x11, 0x3F, 0x85, 0xEB, 0x11, 0x3F, 0xFF, 0xFF, 0xFF, 0xF5,
    0xFF, 0x00, 0x08, 0x80, 0x85, 0xEB, 0x11, 0x3F, 0x85, 0xEB, 0x11, 0x3F, 0xFF, 0xFF, 0xFF, 0x65,
    0xFF, 0x00, 0x08, 0x80, 0x85, 0xEB, 0x11, 0x3F, 0x85, 0xEB, 0x11, 0x3F, 0xFF, 0xFF, 0xFF, 0x65,
    0xFF, 0x00, 0x08, 0x80, 0x85, 0xEB, 0x11, 0x3F, 0x85, 0xEB, 0x11, 0x3F, 0xFF, 0xFF, 0xFF, 0x65,
};

/* under L: a request the game sent the pad */
static void pad_request(const uint8_t *req, uint32_t size) {
    if (!size) return;
    if (req[0] == 1 && size == 3) {   /* report every req[1] ms */
        ir.period_ms = req[1] ? req[1] : 1; ir.next = 0;
        static int told; if (!told++) fprintf(stderr, "ir: the Circle Pad Pro reports every %d ms (its right stick, ZL, ZR)\n", ir.period_ms);
    }
    else if (req[0] == 2 && size == 6) {   /* calibration: offset and size, 16-byte aligned */
        const uint16_t off = (uint16_t)((req[2] | req[3] << 8) & ~15), len = (uint16_t)((req[4] | req[5] << 8) & ~15);
        if (off + len > sizeof calibration) return;
        uint8_t r[5 + sizeof calibration];
        r[0] = 0x11; r[1] = req[2]; r[2] = req[3]; r[3] = req[4]; r[4] = req[5];
        memcpy(r + 5, calibration + off, len);
        put_packet(r, 5u + len);
        signal_handle(ir.ev_receive);
    }
}

/* An event of the service's: its own handle (made at the first call, never given out) */
static uint32_t event_handle(uint32_t *h) {
    if (!*h) { KObject *e = k_alloc(KO_EVENT); e->reset_type = 0; *h = k_new_handle(e); }
    return *h;
}
/* ...and the copy the game gets: a new handle each call, as the system's are (the game closes the ones it is done
   with; one handle given out twice was then closed under it, and its next wait failed: err:f, invalid handle) */
static uint32_t event_copy(uint32_t *h) { return k_new_handle(k_obj(event_handle(h))); }

void ir_user_handle(KThread *t, uint32_t *cmd, KObject *s) {
    (void)t; (void)s;
    const uint32_t id = cmd[0] >> 16;
    {   /* PWR_IR_TRACE=1 (a test): each command (the first 300; the polling's sends and releases only the first 20) */
        static int tr = -1, n, polls; if (tr < 0) tr = getenv("PWR_IR_TRACE") != NULL;
        const int poll = id == 0x0D || id == 0x19;
        if (tr && n < 300 && (!poll || polls++ < 20)) { n++; fprintf(stderr, "ir: command %04x (%08x %08x %08x), connected %d, period %d\n", id, cmd[1], cmd[2], cmd[3], ir.connected, ir.period_ms); }
    }
    pthread_mutex_lock(&L);
    switch (id) {
    case 0x03:   /* ClearReceiveBuffer */
        ir.begin = ir.end = ir.count = 0; if (ir.mem) write_info();
        cmd[0] = HDR(0x03, 1, 0); cmd[1] = RES_OK; break;
    case 0x04:   /* ClearSendBuffer (nothing waits to be sent: requests are answered at once) */
        cmd[0] = HDR(0x04, 1, 0); cmd[1] = RES_OK; break;
    case 0x18: {   /* InitializeIrNopShared(shared size, receive size, receive packets, send size, send packets, baud, handle) */
        KObject *m = k_obj(cmd[8]);
        ir.mem = m && m->type == KO_SHMEM ? m->addr : 0;
        ir.packets = cmd[3]; ir.data_size = cmd[2] > 8 * cmd[3] ? cmd[2] - 8 * cmd[3] : 0;
        ir.begin = ir.end = ir.count = 0; ir.connected = 0; ir.period_ms = 0;
        if (ir.mem) { for (uint32_t i = 0; i < 16; i++) wr8(ir.mem + i, 0); wr8(ir.mem + 0x0E, 1); write_info(); }   /* initialized */
        fprintf(stderr, "ir: the Circle Pad Pro's link set up (%u packets, %u bytes, at %08x)\n", ir.packets, ir.data_size, ir.mem);
        cmd[0] = HDR(0x18, 1, 0); cmd[1] = ir.mem ? RES_OK : RES_BAD_HANDLE; break;
    }
    case 0x06:   /* RequireConnection(device): device 1, the Circle Pad Pro, connects at once */
        if (ir.mem && (cmd[1] & 0xFF) == 1) {
            wr8(ir.mem + 0x08, 2); wr8(ir.mem + 0x0A, 2); wr8(ir.mem + 0x0C, 1);   /* connected, as the second machine */
            ir.connected = 1;
            static int told; if (!told++) fprintf(stderr, "ir: the Circle Pad Pro connected\n");
            signal_handle(event_handle(&ir.ev_status));
        } else if (ir.mem) { wr8(ir.mem + 0x08, 1); wr8(ir.mem + 0x09, 2); }   /* trying to connect */
        cmd[0] = HDR(0x06, 1, 0); cmd[1] = RES_OK; break;
    case 0x09:   /* Disconnect */
        if (ir.connected) { ir.connected = 0; ir.period_ms = 0; signal_handle(ir.ev_status); }
        if (ir.mem) { wr8(ir.mem + 0x08, 0); wr8(ir.mem + 0x0C, 0); }
        cmd[0] = HDR(0x09, 1, 0); cmd[1] = RES_OK; break;
    case 0x02:   /* FinalizeIrNop */
        ir.connected = 0; ir.period_ms = 0; ir.mem = 0;
        cmd[0] = HDR(0x02, 1, 0); cmd[1] = RES_OK; break;
    case 0x0A: cmd[0] = HDR(0x0A, 1, 2); cmd[1] = RES_OK; cmd[2] = 0; cmd[3] = event_copy(&ir.ev_receive); break;   /* GetReceiveEvent */
    case 0x0B: cmd[0] = HDR(0x0B, 1, 2); cmd[1] = RES_OK; cmd[2] = 0; cmd[3] = event_copy(&ir.ev_send); break;      /* GetSendEvent */
    case 0x0C: cmd[0] = HDR(0x0C, 1, 2); cmd[1] = RES_OK; cmd[2] = 0; cmd[3] = event_copy(&ir.ev_status); break;    /* GetConnectionStatusEvent */
    case 0x0D: {   /* SendIrNop(size, buffer) */
        const uint32_t size = cmd[1], buf = cmd[3];
        if (!ir.connected) { cmd[0] = HDR(0x0D, 1, 0); cmd[1] = 0xC9A10C0Du; break; }   /* not connected (invalid state) */
        uint8_t req[64]; const uint32_t n = size < sizeof req ? size : sizeof req;
        for (uint32_t i = 0; i < n; i++) req[i] = rd8(buf + i);
        pad_request(req, n);
        signal_handle(event_handle(&ir.ev_send));
        cmd[0] = HDR(0x0D, 1, 0); cmd[1] = RES_OK; break;
    }
    case 0x19: {   /* ReleaseReceivedData(count) */
        const uint32_t n = cmd[1];
        if (n > ir.count) { cmd[0] = HDR(0x19, 1, 0); cmd[1] = 0xD8A10C0Eu; break; }   /* no data */
        ir.count -= n; ir.begin = ir.packets ? (ir.begin + n) % ir.packets : 0; write_info();
        cmd[0] = HDR(0x19, 1, 0); cmd[1] = RES_OK; break;
    }
    case 0x13: cmd[0] = HDR(0x13, 2, 0); cmd[1] = RES_OK; cmd[2] = ir.connected ? 2 : 0; break;   /* GetConnectionStatus */
    default: {
        static uint32_t told[32]; static int ntold; int seen = 0;
        for (int i = 0; i < ntold; i++) seen |= told[i] == cmd[0];
        if (!seen && ntold < 32) { told[ntold++] = cmd[0]; fprintf(stderr, "svc: unhandled ir:USER command %08x (replying success)\n", cmd[0]); }
        cmd[0] = HDR(id, 1, 0); cmd[1] = RES_OK;
    }
    }
    pthread_mutex_unlock(&L);
}

/* Save states (2026-12-11): the service's own state goes with the game's. Its events are handles in the kernel's table,
   which a state puts back as it was saved, so they match the game again after a load. Before, this session's own stayed:
   a state made in another session held other objects under those numbers, and the pad's report every 20 ms signaled
   one of the game's (the user's quick save from a session that had itself begun with a load: the game took no input at
   all after loading it). A state without it (older): the service as at boot (no link, no events, no reports), and the
   game sets its link up again. */
void ir_state_save(SBuf *b) {
    pthread_mutex_lock(&L);
    const uint32_t w[11] = { ir.mem, ir.packets, ir.data_size, ir.begin, ir.end, ir.count, (uint32_t)ir.connected,
                             (uint32_t)ir.period_ms, ir.ev_receive, ir.ev_send, ir.ev_status };
    sb_put(b, w, sizeof w);
    pthread_mutex_unlock(&L);
}
void ir_state_load(SRd *r) {   /* (NULL: the state has none) */
    pthread_mutex_lock(&L);
    memset(&ir, 0, sizeof ir);
    uint32_t w[11];
    const int have = r && r->n >= sizeof w;
    if (have) {
        sr_get(r, w, sizeof w);
        ir.mem = w[0]; ir.packets = w[1]; ir.data_size = w[2]; ir.begin = w[3]; ir.end = w[4]; ir.count = w[5];
        ir.connected = (int)w[6]; ir.period_ms = (int)w[7]; ir.ev_receive = w[8]; ir.ev_send = w[9]; ir.ev_status = w[10];
    }
    pthread_mutex_unlock(&L);
    fprintf(stderr, "ir: the Circle Pad Pro %s\n", have ? (ir.connected ? "as the state left it (connected)" : "as the state left it")
                                                       : "starts again (an older state: the game sets its link up anew)");
}

/* Each VBlank (main thread): the pad's report, at the interval the game asked for */
void ir_tick(double now) {
    pthread_mutex_lock(&L);
    if (!ir.connected || !ir.period_ms || !ir.mem) { pthread_mutex_unlock(&L); return; }
    if (now < ir.next) { pthread_mutex_unlock(&L); return; }
    ir.next = (ir.next > 0 && now - ir.next < 0.1) ? ir.next + ir.period_ms * 1e-3 : now + ir.period_ms * 1e-3;
    if (ir.next <= now) ir.next = now + ir.period_ms * 1e-3;   /* one report a tick at most: the game reads the newest */
    float x, y; int zl, zr;
    input_cpp(&x, &y, &zl, &zr);
    {   /* PWR_IR_TRACE=1: the first report with the stick pushed */
        static int tr = -1, told; if (tr < 0) tr = getenv("PWR_IR_TRACE") != NULL;
        if (tr && !told && (x != 0.f || y != 0.f)) { told = 1; fprintf(stderr, "ir: a report with the right stick at %.2f, %.2f\n", x, y); }
    }
    /* as Azahar's ExtraHID: center 0x800, radius 0x7FF, the sum in floats cut to a whole number (0x7FF * x cut first
       made each value left of or below the middle one step higher) */
    const uint32_t cx = (uint32_t)(0x800 + 0x7FF * x) & 0xFFF, cy = (uint32_t)(0x800 + 0x7FF * y) & 0xFFF;
    {   /* PWR_IR_TRACE=1: the report's stick on each change */
        static int tr = -1; static uint32_t lx0 = 0x800, ly0 = 0x800; if (tr < 0) tr = getenv("PWR_IR_TRACE") != NULL;
        if (tr && (cx != lx0 || cy != ly0)) { lx0 = cx; ly0 = cy; fprintf(stderr, "ir: report stick %03x %03x\n", cx, cy); }
    }
    const uint32_t w = 0x10u | cx << 8 | cy << 20;
    const uint8_t r[6] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24),
                           (uint8_t)(0x1F | (!zl) << 5 | (!zr) << 6 | 1 << 7), 0 };
    put_packet(r, sizeof r);
    const uint32_t ev = ir.ev_receive;
    pthread_mutex_unlock(&L);
    signal_handle(ev);
}
