/* The ARM7's wireless manager, for the games that keep their own WM library (nds_wm_pxi in patches.json; Pokemon
 * HeartGold): the runtime takes the ARM7's side of the PXI channel (tag 10) instead of replacing the library's functions.
 * So everything the SDK builds on top (data sharing, Download Play, the game's own protocol) is the game's own code.
 *
 * The library sends the address of a command (u16 number, then the arguments); the answers and the indications go back
 * one at a time through its callback buffer, which it frees by clearing bit 0 of 0x027FFF96 (TwlSDK: 0x02FFFF96). The library reads the status
 * block in place (state, sizes, connected children: offsets below).
 *
 * Below it: the local wireless goes over the network in the format of melonDS's LAN games (lan.c), and the access point
 * of the Nintendo Wi-Fi Connection is the virtual one of wfc.c. Both are there for a scan, as in a room with both.
 *
 * Times of the console kept here: a parent polls its children once per image, 4.3 ms after the start of VBlank (line
 * 260), again when a child did not answer (up to maxFreq times an image). The radio cycle itself runs in lan.c's thread.
 *
 * --wlan-mac <n>: the last byte of the DS's MAC address, for two machines that would have the same one. */
#include "lan.h"
#include "os.h"

extern const u32 nds_wm_pxi, nds_wfc_profile, nds_twl_shared;
void io_fifo_push(u32 word);

/* wfc.c: the virtual access point */
u32 wfc_wm_init(u32 buf, u32 dma);
void wfc_ap_connect(int on);
int wfc_ap_is(const u8 *bssid);
void wfc_ap_describe(u8 *b, const u8 *bssid, const u8 *ssid, u32 ssid_len, u32 channel);
void wfc_ap_send(u32 data, u32 size);
u32 wfc_ap_receive(u8 *r, u32 max);

enum { ST_READY = 0, ST_STOP = 1, ST_IDLE = 2, ST_CLASS1 = 3, ST_SCAN = 5, ST_PARENT = 7, ST_CHILD = 8, ST_MP_PARENT = 9, ST_MP_CHILD = 10, ST_DCF = 11 };
enum { E_OK = 0, E_FAILED = 1, E_ILLEGAL = 3, E_DISABLED = 4, E_PARAM = 6, E_TIMEOUT = 9, E_QUEUE_FULL = 10, E_NO_ENTRY = 11, E_OVER_MAX = 12,
       E_NO_DATA = 14, E_SEND_FAILED = 15 };
enum { API_INIT = 0, API_RESET, API_END, API_ENABLE, API_DISABLE, API_POWER_ON, API_POWER_OFF, API_SET_PARENT, API_START_PARENT,
       API_END_PARENT, API_SCAN, API_END_SCAN, API_CONNECT, API_DISCONNECT, API_START_MP, API_SET_DATA, API_END_MP, API_START_DCF,
       API_SET_DCF, API_END_DCF, API_WEP, API_GAME_INFO = 24, API_BEACON_IND, API_TEST_ON, API_TEST_OFF, API_LIFE_TIME = 29,
       API_MEASURE, API_COUNTER_INIT, API_COUNTER, API_ENTRY, API_MP_PARAM = 35, API_BEACON_PERIOD, API_SCAN_EX = 38, API_WEP_EX,
       API_POWER_SAVE, API_IND = 128, API_CALL = 129, API_PORT = 130 };
enum { SC_PARENT_START = 0, SC_BEACON_SENT = 2, SC_NOT_FOUND = 4, SC_FOUND = 5, SC_CONNECT_START = 6, SC_CONNECTED = 7, SC_DISCONNECTED = 9,
       SC_MP_START = 10, SC_MP_END_IND = 11, SC_MP_IND = 12, SC_MP_ACK_IND = 13, SC_DCF_START = 14, SC_DCF_IND = 15, SC_BEACON_GOT = 16,
       SC_BY_MYSELF = 26 };

/* the status block */
static u32 st, work, reply_buf; /* work: the ARM7's work area in the game's buffer */
#define S16(o) REG16(st + (o))
#define S32(o) REG32(st + (o))
#define STATE S16(0)
#define MP_ON S32(0x0C)
#define DCF_ON S32(0x10)
#define PARENT_SIZE S16(0x30)
#define CHILD_SIZE S16(0x32)
#define PARENT_MAX S16(0x34)
#define CHILD_MAX S16(0x36)
#define SEND_SIZE S16(0x38)
#define RECV_SIZE S16(0x3A)
#define SEND_MAX S16(0x3C)
#define RECV_MAX S16(0x3E)
#define READY S16(0x86)
#define NO_PRECHECK S16(0x9C)
#define LINK S16(0xBC)
#define MAC (st + 0xE0)
#define MODE S16(0xE6)
#define PARAM (st + 0xE8)
#define P16(o) S16(0xE8 + (o))      /* the parent's parameters: +4 length of the game's info, +8 ggid, +C tgid, +E entry, +10 most children, +18 beacon period, +32 channel, +34 +36 sizes */
#define CHILD_MACS (st + 0x128)
#define CHILDREN S16(0x182)
#define AID S16(0x188)
#define BSSID (st + 0x18A)
#define ENABLED S16(0x1F4)
#define ALLOWED S16(0x1F6)
#define SYS(a) (nds_twl_shared ? (a) + 0x00800000u : (a)) /* TwlSDK games read the system area at 0x02FFF000 */
#define REPLY_BUSY REG16(SYS(0x027FFF96u))
#define SHARED_MAC SYS(0x027FFCF4u)
#define SHARED_CHANNELS SYS(0x027FFCFAu)

#define CB_SIZE 0x100
#define CBS 64
#define REQS 32
#define SEEN 6
#define QUEUED 32
#define NONE 0xFF
#define BSS_FRESH 1500     /* ms: a parent sends its beacon every 100 to 1000 ms */

typedef struct { u8 next; u8 port; u16 dest, rest, sent, flying, size, seq, retries; u32 data, cb, arg; } Send;
typedef struct { u8 first, last; } List;
typedef struct { u32 at; u8 sender; u16 len; u8 f[LAN_FRAME]; } Bss;

typedef struct {
    u16 cb[CBS][CB_SIZE / 2];
    u8 req[REQS][CB_SIZE];
    Bss seen[SEEN];
    Send entry[QUEUED];
    u8 frame[LAN_FRAME];
} Wm;
static Wm *W;
static u32 cb_r, cb_w, req_r, req_w;
static List unused, flying[4], waiting[4];
static u16 seq_no[16][8];
static int in_flight, logging, seq_ctl;
static u32 frame_seen, vb_at, alarm_due;

static struct { u32 min, freq, max, retries, poll_bmp, single; } mp;
static int mp_count, mp_limit;
static u32 mp_buf[2], mp_half, mp_size;
static u32 life_ms, heard[16];
static u8 aid_sender[16];

static u8 game_info[0x80];
static u32 game_info_len, beacon_at;
static u16 my_tgid;
static int link_wfc;    /* associated with the virtual access point */
static u8 host_sender;
static int child_kick, child_waits;     /* the child: an answer to prepare; a poll whose acknowledgement is due */
static int child_data;
static u32 child_poll_at;
static u32 dcf_buf[2], dcf_size, dcf_index;

static struct { int what; u32 until, step, from; u8 r[CB_SIZE]; } op; /* the command that takes time: scan, connection */

static void put32(u8 *p, u32 v) { *(u16 *)p = (u16)v; *(u16 *)(p + 2) = (u16)(v >> 16); }
static u32 get32(const u8 *p) { return *(const u16 *)p | (u32)*(const u16 *)(p + 2) << 16; }
static int mac_same(const u8 *a, const u8 *b) { for (int i = 0; i < 6; i++) if (a[i] != b[i]) return 0; return 1; }
static u32 bits(u32 v) { u32 n = 0; for (; v; v &= v - 1) n++; return n; }

/* ------------------------------------------------------------------ callbacks */
static u16 *cb(u16 api, u16 err) {
    static u16 dropped[CB_SIZE / 2];
    if (cb_w - cb_r >= CBS) { nds_log("wm: callback %u dropped", api); return dropped; }
    u16 *c = W->cb[cb_w++ % CBS];
    nds_zero(c, CB_SIZE);
    c[0] = api; c[1] = err;
    return c;
}
static void cb_state(u16 api, u16 err, u16 state) { cb(api, err)[4] = state; }

static int cb_deliver(void) {
    if (cb_r == cb_w || (REPLY_BUSY & 1)) return 0;
    REPLY_BUSY = REPLY_BUSY | 1;
    u16 *c = W->cb[cb_r++ % CBS];
    if (logging && (c[0] < 14 || c[0] > 16) && c[0] < 129) nds_log("wm: answer %u result %u state %u image %u", c[0], c[1], c[4], nds_frame);
    nds_copy(DS(reply_buf), c, CB_SIZE);
    io_fifo_push(10u | reply_buf << 6);
    io_raise(1u << 18);
    return 1;
}

/* ------------------------------------------------------------------ sizes of the multi-poll cycle */
static void sizes_clear(void) { for (u32 o = 0x30; o < 0x40; o += 2) S16(o) = 0; }
static void set_parent_size(u32 n) { PARENT_SIZE = (u16)n; if (!AID) SEND_SIZE = (u16)(n + 4); else RECV_SIZE = (u16)(n + 4); }
static void set_child_size(u32 n) { CHILD_SIZE = (u16)n; if (!AID) RECV_SIZE = (u16)(n + 2); else SEND_SIZE = (u16)(n + 2); }
static void set_max_sizes(u32 parent, u32 child) {
    if (parent > 512) parent = 512;
    if (child > 512) child = 512;
    PARENT_MAX = (u16)parent; CHILD_MAX = (u16)child;
    set_parent_size(parent); set_child_size(child);
    SEND_MAX = SEND_SIZE; RECV_MAX = RECV_SIZE;
}
static void own_sizes(u16 *c, int at) { c[at] = AID ? CHILD_SIZE : PARENT_SIZE; c[at + 1] = AID ? PARENT_SIZE : CHILD_SIZE; }

/* ------------------------------------------------------------------ the send queue: 32 entries, 4 priorities */
#define E(i) (W->entry[i])
static void list_add(List *l, u32 i) {
    E(i).next = NONE;
    if (l->last == NONE) l->first = (u8)i; else E(l->last).next = (u8)i;
    l->last = (u8)i;
}
static u32 list_take(List *l) {
    u32 i = l->first;
    l->first = E(i).next;
    if (l->first == NONE) l->last = NONE;
    return i;
}
static void queue_clear(void) {
    unused.first = unused.last = NONE;
    for (int k = 0; k < 4; k++) flying[k] = waiting[k] = unused;
    for (u32 i = 0; i < QUEUED; i++) list_add(&unused, i);
    in_flight = 0;
}

static void sent_cb(u16 result, u32 port, u16 dest, u16 failed, u16 sent, u32 size, u32 data, u32 fn, u32 arg, u16 seq) {
    u16 *c = cb(API_CALL, result);
    c[4] = 20; c[5] = (u16)port; c[6] = dest; c[7] = failed; c[8] = sent;
    put32((u8 *)c + 0x14, data);
    c[12] = (u16)size; c[13] = seq;
    put32((u8 *)c + 0x1C, fn);
    put32((u8 *)c + 0x20, arg);
    own_sizes(c, 18);
}
static void entry_done(u32 i, u16 result) {
    Send *e = &E(i);
    sent_cb(result, e->port, e->dest, e->rest, e->sent, e->size, e->data, e->cb, e->arg, e->seq);
    list_add(&unused, i);
}

/* the end of the frame in flight: failed = the stations it did not reach. Returns whether something goes out again */
static int queue_flush(int unsent, u16 failed) {
    u16 connected = AID ? 1 : CHILDREN;
    int again = 0;
    if (!in_flight) return 0;
    for (int k = 0; k < 4; k++) {
        List back = {NONE, NONE};
        while (flying[k].first != NONE) {
            u32 i = list_take(&flying[k]);
            Send *e = &E(i);
            if (!unsent) { e->sent |= e->flying & (u16)~failed; e->rest &= (u16)~e->sent; }
            e->rest &= connected;
            e->flying = 0;
            if (e->rest && ((e->port & 8) || e->retries)) { again = 1; if (e->retries) e->retries--; list_add(&back, i); }
            else entry_done(i, e->rest ? E_SEND_FAILED : E_OK);
        }
        if (back.first != NONE) { /* before the ones that wait */
            E(back.last).next = waiting[k].first;
            if (waiting[k].last == NONE) waiting[k].last = back.last;
            waiting[k].first = back.first;
        }
    }
    in_flight = 0;
    return again;
}
/* stations that left: nothing more goes to them */
static void queue_drop(u16 gone) {
    u16 keep = (u16)(~gone & CHILDREN);
    for (int k = 0; k < 4; k++) {
        List old = waiting[k];
        waiting[k].first = waiting[k].last = NONE;
        while (old.first != NONE) {
            u32 i = list_take(&old);
            E(i).rest &= keep;
            if (E(i).rest) list_add(&waiting[k], i); else entry_done(i, E_OK);
        }
        for (u32 i = flying[k].first; i != NONE; i = E(i).next) { E(i).rest &= keep; E(i).flying &= keep; }
    }
}
static int queue_any(void) { for (int k = 0; k < 4; k++) if (waiting[k].first != NONE) return 1; return 0; }

static void queue_put(const u8 *r) {
    u32 data = get32(r + 4), size = *(u16 *)(r + 8), port = *(u16 *)(r + 16), prio = r[20] & 3, fn = get32(r + 24), arg = get32(r + 28);
    u16 dest = AID ? 1 : *(u16 *)(r + 12), connected = CHILDREN;
    u16 result;
    if (!MP_ON) result = E_ILLEGAL;
    else if (!(dest & connected)) result = E_OK;
    else if (!size || size + (port & 8 ? 2 : 0) > 0x204) result = E_PARAM;
    else if (unused.first == NONE) result = E_QUEUE_FULL;
    else {
        u32 i = list_take(&unused);
        Send *e = &E(i);
        e->port = (u8)(port & 15); e->dest = dest; e->rest = dest & connected; e->sent = e->flying = 0;
        e->size = (u16)size; e->seq = 0xFFFF; e->retries = (u16)mp.retries;
        e->data = data; e->cb = fn; e->arg = arg;
        list_add(&waiting[prio], i);
        return;
    }
    sent_cb(result, port, dest, result == E_QUEUE_FULL ? dest & connected : 0, 0, size, data, fn, arg, 0xFFFF);
}

/* the port packets that fit, highest priority first; the first one's header word comes back in
 * *head, the others are before their data. Returns the bytes written, -1 when a frame is still in flight */
static int queue_build(u8 *out, u16 *head, u16 *to, u16 mask, u16 asked) {
    int parent = !AID, left = SEND_SIZE, len = 0, first = 1, all = !parent || mp.poll_bmp;
    u32 ports = 0;
    *head = 0; *to = 0;
    if (in_flight) return -1;
    in_flight = 1;
    for (int k = 0; k < 4 && left > 2; k++) {
        List old = waiting[k];
        waiting[k].first = waiting[k].last = NONE;
        while (old.first != NONE) {
            u32 i = list_take(&old);
            Send *e = &E(i);
            u16 dest = e->rest & mask;
            int seq = e->port >> 3 & 1, some = parent && (e->rest | 1) != 0xFFFF;
            e->size = (u16)((e->size + 1) & ~1);
            int need = e->size + (first ? 0 : 2) + 2 * seq + 2 * some;
            if ((ports >> e->port & 1) || (!all && (dest & ~asked)) || need > left || left <= 2 || (mp.single && !first)) {
                ports |= 1u << e->port; /* the packets of a port stay in order */
                list_add(&waiting[k], i);
                continue;
            }
            u16 h = (u16)(e->port << 8 | (e->size >> 1 & 0xFF) | (some ? 0x1000 : 0));
            if (first) *head = h;
            else { *(u16 *)(out + len) = h; len += 2; }
            first = 0;
            nds_copy(out + len, DS(e->data), e->size);
            len += e->size;
            if (seq) {
                if (e->seq & 1) e->seq = (u16)(seq_no[AID & 15][e->port & 7]++ << 1);
                *(u16 *)(out + len) = e->seq >> 1 & 0x7FFF; len += 2;
            }
            if (some) { *(u16 *)(out + len) = e->rest; len += 2; }
            left -= need;
            e->flying = dest;
            *to |= e->dest;
            list_add(&flying[k], i);
        }
    }
    return len;
}

/* the port packets of a received frame, to the game's port callbacks. buf: the receive buffer, at: the data in it (DS) */
static void ports_in(u32 from, u16 head, u32 at, int size, u32 buf) {
    int first = 1;
    if (size <= 0 || size > 0x204 || from == AID || from > 15 || (size & 1)) return;
    while (size > 0) {
        u16 h = head;
        if (!first) { h = REG16(at); at += 2; size -= 2; }
        first = 0;
        int n = (h & 0xFF) * 2;
        if (!n) n = 512;
        int seq = h >> 11 & 1, some = h >> 12 & 1;
        u32 data = at, extra = at + (u32)n;
        size -= n + 2 * seq + 2 * some;
        if (size < 0) return;
        at += (u32)(n + 2 * seq + 2 * some);
        u16 number = 0xFFFF;
        if (seq) {
            u16 *last = &seq_no[from][h >> 8 & 7], old = *last;
            number = REG16(extra); extra += 2;
            if (old & 1) *last = (u16)(number * 2);
            else {
                number = (u16)(number * 2);
                if ((u16)(old - number) < 0x100) continue; /* already received */
                *last = number;
            }
        }
        if (some && !(REG16(extra) >> AID & 1)) continue;
        u16 *c = cb(API_PORT, E_OK);
        c[2] = 21; c[3] = h >> 8 & 15;
        put32((u8 *)c + 8, buf);
        put32((u8 *)c + 12, data);
        c[8] = (u16)n; c[9] = (u16)from; c[13] = number; c[16] = AID;
        own_sizes(c, 32);
    }
}

/* ------------------------------------------------------------------ frames out */
static u8 *head(u16 fc, const u8 *to, const u8 *from, const u8 *third, u32 channel, u32 body) {
    u8 *f = W->frame;
    nds_zero(f, AIR_HEAD + 24);
    f[8] = 0x14; f[9] = (u8)channel;
    *(u16 *)(f + 10) = (u16)(24 + body + 4);
    *(u16 *)(f + 12) = fc;
    nds_copy(f + 16, to, 6); nds_copy(f + 22, from, 6); nds_copy(f + 28, third, 6);
    *(u16 *)(f + 34) = (u16)(seq_ctl++ << 4);
    nds_zero(f + 36 + body, 4);
    return f + 36;
}
static void send_out(void) { lan_send(W->frame, AIR_HEAD + *(u16 *)(W->frame + 10)); }
static u32 child_channel(void) { return REG16(op.from + 0x36); }

static void info_build(void) {
    nds_zero(game_info, sizeof game_info);
    u32 n = P16(4) > 0x70 ? 0x70 : P16(4), info = S32(0xE8);
    *(u16 *)game_info = 1; game_info[2] = 1;
    put32(game_info + 4, S32(0xE8 + 8));
    *(u16 *)(game_info + 8) = P16(0xC);
    game_info[10] = (u8)n;
    game_info[11] = (u8)((P16(0xE) ? 1 : 0) | (P16(0x12) ? 2 : 0) | (P16(0x14) ? 4 : 0) | (P16(0x16) ? 8 : 0));
    *(u16 *)(game_info + 12) = P16(0x34);
    *(u16 *)(game_info + 14) = P16(0x12) && P16(0x36) >= 8 ? 8 : P16(0x36);
    if (n && info) nds_copy(game_info + 16, DS(info), (n + 1) & ~1u);
    game_info_len = 16 + n;
}

static void beacon_send(void) {
    static const u8 all[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    u32 body = 12 + 4 + 3 + 7 + 2 + 8 + game_info_len, channel = P16(0x32);
    u8 *b = head(0x0080, all, DS(MAC), DS(MAC), channel, body);
    u64 t = lan_us();
    put32(b, (u32)t); put32(b + 4, (u32)(t >> 32));
    *(u16 *)(b + 8) = P16(0x18);
    *(u16 *)(b + 10) = 0x0021;
    static const u8 fixed[] = {1, 2, 0x82, 0x84, 3, 1, 0, 5, 5, 0, 2, 0, 0, 0};
    nds_copy(b + 12, fixed, sizeof fixed);
    b[18] = (u8)channel;
    b += 26;
    b[0] = 0xDD; b[1] = (u8)(8 + game_info_len);
    b[2] = 0; b[3] = 0x09; b[4] = 0xBF; b[5] = 0;
    *(u16 *)(b + 6) = 0x000A;
    *(u16 *)(b + 8) = (u16)((lan_us() - (u64)(lan_ms() - vb_at) * 1000u) >> 6); /* when this DS's image started */
    nds_copy(b + 10, game_info, game_info_len);
    W->frame[0] = 1;
    send_out();
}

static void deauth_send(const u8 *to, u16 reason) {
    int parent = STATE == ST_PARENT || STATE == ST_MP_PARENT;
    u8 *b = head(0x00C0, to, DS(MAC), parent ? DS(MAC) : DS(BSSID), parent ? P16(0x32) : child_channel(), 2);
    *(u16 *)b = reason;
    send_out();
}

/* ------------------------------------------------------------------ connections */
static u16 *child_event(u16 state, u32 aid, u16 reason, const u8 *mac) { /* for the parent */
    u16 *c = cb(API_START_PARENT, E_OK);
    c[4] = state;
    nds_copy(c + 5, mac, 6);
    c[8] = (u16)aid; c[9] = reason;
    c[22] = PARENT_SIZE; c[23] = CHILD_SIZE;
    return c;
}
static void parent_event(u16 state, u16 reason) { /* for the child */
    u16 *c = cb(API_CONNECT, E_OK);
    c[4] = state; c[5] = AID; c[6] = reason;
    nds_copy(c + 8, DS(BSSID), 6);
    c[11] = PARENT_SIZE; c[12] = CHILD_SIZE;
}

static void mp_stop(void) {
    if (!MP_ON) return;
    MP_ON = 0;
    if (STATE == ST_MP_CHILD) STATE = ST_CHILD;
    if (STATE == ST_MP_PARENT) STATE = ST_PARENT;
    lan_answer_back();
    child_waits = child_kick = 0;
}

static void child_gone(u32 aid, u16 state, u16 reason) {
    u16 bit = (u16)(1u << aid);
    if (!(CHILDREN & bit)) return;
    CHILDREN &= (u16)~bit; READY &= (u16)~bit;
    u8 mac[6];
    nds_copy(mac, DS(CHILD_MACS + (aid - 1) * 6), 6);
    nds_zero(DS(CHILD_MACS + (aid - 1) * 6), 6);
    nds_log("wm: child %u gone", aid);
    child_event(state, aid, reason, mac);
    if (MP_ON) queue_drop(bit);
}
/* the child's connection ends; after: the state that remains */
static void parent_gone(u16 state, u16 reason) {
    if (!CHILDREN) return;
    int was = MP_ON;
    mp_stop();
    CHILDREN = READY = 0;
    DCF_ON = 0;
    if (link_wfc) wfc_ap_connect(0);
    link_wfc = 0;
    lan_child(0, 0, 0, 0);
    sizes_clear();
    STATE = ST_IDLE;
    nds_log("wm: connection ended");
    parent_event(state, reason);
    if (was) { queue_flush(1, 0); queue_drop(1); }
}

/* what a command or a lost link asks: mask = children (parent); the child leaves its parent. Returns those that left */
static u16 disconnect(u16 mask, int by_command, u16 reason) {
    u16 done = 0;
    if (STATE == ST_PARENT || STATE == ST_MP_PARENT) {
        for (u32 aid = 1; aid < 16; aid++) {
            if (!(CHILDREN & mask & 1u << aid)) continue;
            deauth_send(DS(CHILD_MACS + (aid - 1) * 6), 3);
            child_gone(aid, by_command ? SC_BY_MYSELF : SC_DISCONNECTED, by_command ? 0xF001 : reason);
            done |= (u16)(1u << aid);
        }
    } else if (CHILDREN) {
        if (!link_wfc) deauth_send(DS(BSSID), 3);
        parent_gone(by_command ? SC_BY_MYSELF : SC_DISCONNECTED, by_command ? 0xF001 : reason);
        done = 1;
    }
    return done;
}

static void all_end(void) { /* the radio back to idle, for a reset, the end or a new start */
    int was = MP_ON;
    mp_stop();
    if (STATE == ST_PARENT) { disconnect(0xFFFF, 1, 0); P16(0xE) = 0; }
    else if (STATE == ST_CHILD || STATE == ST_DCF) disconnect(1, 1, 0);
    if (was) { queue_flush(1, 0); queue_drop(0xFFFF); }
    CHILDREN = READY = 0;
    DCF_ON = 0;
    sizes_clear();
    nds_zero(DS(CHILD_MACS), 15 * 6);
}

/* ------------------------------------------------------------------ what a scan found: a beacon, as the library's description */
static u32 describe(const Bss *s, u8 *b, u32 room) {
    const u8 *f = s->f + 12, *e = f + 24 + 12, *end = f + (s->len - 12 - 4);
    if (room < 0x40) return 0;
    nds_zero(b, 0x40);
    *(u16 *)(b + 2) = 0x80;
    nds_copy(b + 4, f + 16, 6);
    *(u16 *)(b + 0x2C) = *(const u16 *)(f + 34);
    *(u16 *)(b + 0x32) = *(const u16 *)(f + 32);
    *(u16 *)(b + 0x36) = s->f[9];
    u32 info = 0;
    while (e + 2 <= end && e + 2 + e[1] <= end) {
        const u8 *v = e + 2;
        u32 n = e[1];
        if (e[0] == 0 && n <= 32) { *(u16 *)(b + 0xA) = (u16)n; nds_copy(b + 0xC, v, n); }
        if (e[0] == 1) for (u32 i = 0; i < n; i++) {
            u16 bit = (v[i] & 0x7F) == 2 ? 1 : (v[i] & 0x7F) == 4 ? 2 : 0;
            *(u16 *)(b + 0x30) |= bit;
            if (v[i] & 0x80) *(u16 *)(b + 0x2E) |= bit;
        }
        if (e[0] == 3 && n) *(u16 *)(b + 0x36) = v[0];
        if (e[0] == 5 && n > 1) *(u16 *)(b + 0x34) = v[1];
        if (e[0] == 0xDD && n >= 8 && !v[0] && v[1] == 0x09 && v[2] == 0xBF && !v[3]) {
            info = n - 8;
            if (info > 0x80 || 0x40 + ((info + 1) & ~1u) > room) return 0;
            nds_copy(b + 0x40, v + 8, info);
            if (info & 1) b[0x40 + info] = 0;
        }
        e += 2 + n;
    }
    *(u16 *)(b + 0x3C) = (u16)info;
    u32 all = 0x40 + ((info + 1) & ~1u);
    *(u16 *)b = (u16)(all / 2);
    return all;
}
static const Bss *beacon_seen(const LanEvent *e) {
    Bss *s = &W->seen[0];
    for (int i = 0; i < SEEN; i++) {
        Bss *k = &W->seen[i];
        if (k->len && mac_same(k->f + 12 + 16, e->f + 12 + 16)) { s = k; break; }
        if ((s32)(k->at - s->at) < 0) s = k;
    }
    s->at = lan_ms(); s->sender = e->sender; s->len = (u16)e->len;
    nds_copy(s->f, e->f, e->len);
    return s;
}
static int fresh(const Bss *s) { return s->len && lan_ms() - s->at < BSS_FRESH; }
static int any_mac(const u8 *m) { return (m[0] & m[1] & m[2] & m[3] & m[4] & m[5]) == 0xFF; }

static void scan_end(void) {
    static u32 turn;
    const u8 *r = op.r;
    u32 channel = *(const u16 *)(r + 2), buf = get32(r + 4);
    for (u32 k = 0; k < SEEN; k++) {
        const Bss *s = &W->seen[(turn + 1 + k) % SEEN];
        if (!fresh(s) || s->f[9] != channel || !(any_mac(r + 10) || mac_same(r + 10, s->f + 28))) continue;
        u8 *b = DS(buf);
        nds_zero(b + 0x40, 0x80);
        if (!describe(s, b, 0xC0)) continue;
        turn = (turn + 1 + k) % SEEN; /* another parent the next time */
        u16 *c = cb(API_SCAN, E_OK);
        c[4] = SC_FOUND;
        nds_copy(c + 5, b + 4, 6);
        c[8] = *(u16 *)(b + 0x36); c[9] = 3; c[10] = *(u16 *)(b + 0xA);
        nds_copy(c + 11, b + 0xC, 32);
        c[27] = *(u16 *)(b + 0x3C);
        nds_copy(c + 28, b + 0x40, 128);
        return;
    }
    u16 *c = cb(API_SCAN, E_OK);
    c[4] = SC_NOT_FOUND; c[8] = (u16)channel;
}
static void scan_ex_end(void) {
    const u8 *r = op.r;
    u32 channels = *(const u16 *)(r + 2), buf = get32(r + 4), room = *(const u16 *)(r + 8), ssid_len = *(const u16 *)(r + 20), n = 0;
    u16 *c = cb(API_SCAN_EX, E_OK);
    u8 *b = DS(buf);
    nds_zero(b, room);
    c[5] = (u16)channels;
    if (nds_wfc_profile && (any_mac(r + 12) || wfc_ap_is(r + 12))) {
        u32 channel = 1; /* channel n at bit n - 1 */
        while (channel < 14 && !(channels >> (channel - 1) & 1)) channel++;
        if (channel < 14) {
            wfc_ap_describe(b, r + 12, r + 22, ssid_len, channel);
            put32((u8 *)c + 0x10, buf); c[40] = 3;
            buf += 0x40; b += 0x40; room -= 0x40; n = 1;
        }
    }
    for (int k = 0; k < SEEN && !ssid_len; k++) {
        const Bss *s = &W->seen[k];
        if (!fresh(s) || !(channels >> (s->f[9] - 1) & 1) || !(any_mac(r + 12) || mac_same(r + 12, s->f + 28))) continue;
        u32 size = describe(s, b, room);
        if (!size) continue;
        put32((u8 *)c + 0x10 + 4 * n, buf); c[40 + n] = 3;
        n++;
        size = (size + 3) & ~3u;
        if (size > room) break;
        buf += size; b += size; room -= size;
    }
    c[4] = n ? SC_FOUND : SC_NOT_FOUND;
    c[7] = (u16)n;
}

/* ------------------------------------------------------------------ connection of a child: authentication, association */
enum { OP_NONE = 0, OP_SCAN, OP_SCAN_EX, OP_CONNECT };
static void connected(u32 aid) {
    const u8 *b = DS(op.from);
    AID = (u16)aid;
    nds_copy(DS(BSSID), b + 4, 6);
    for (int k = 0; k < 16; k++) for (int j = 0; j < 8; j++) seq_no[k][j] = 1;
    LINK = 3;
    CHILDREN = READY = 1;
    STATE = ST_CHILD;
    int ks = b[0x40 + 11] & 4 && *(u16 *)(b + 0x3C);
    if (*(u16 *)(b + 0x3C)) set_max_sizes(*(u16 *)(b + 0x4C) + (ks ? 42u : 0), *(u16 *)(b + 0x4E) + (ks ? 6u : 0));
    my_tgid = *(u16 *)(b + 0x48);
    parent_event(SC_CONNECTED, 0);
    op.what = OP_NONE;
}
static void connect_fail(u16 err) {
    STATE = ST_IDLE;
    cb_state(API_CONNECT, err, SC_CONNECT_START);
    op.what = OP_NONE;
}
static void connect_step(void) {
    const u8 *b = DS(op.from);
    if (op.step == 0) {
        u8 *p = head(0x00B0, b + 4, DS(MAC), b + 4, child_channel(), 6);
        *(u16 *)p = 0; *(u16 *)(p + 2) = 1; *(u16 *)(p + 4) = 0;
    } else {
        u8 *p = head(0x0000, b + 4, DS(MAC), b + 4, child_channel(), 4 + 34 + 4);
        *(u16 *)p = 0x0021; *(u16 *)(p + 2) = 1;
        p[4] = 0; p[5] = 32;
        nds_copy(p + 6, b + 0x44, 4); nds_copy(p + 10, b + 0x48, 2);
        p[12] = p[13] = 0;
        nds_copy(p + 14, op.r + 8, 24);
        static const u8 rates[4] = {1, 2, 0x82, 0x84};
        nds_copy(p + 38, rates, 4);
    }
    send_out();
}

static void op_step(void) {
    u32 now = lan_ms();
    if (op.what == OP_SCAN || op.what == OP_SCAN_EX) {
        if ((s32)(now - op.until) < 0) return;
        if (op.what == OP_SCAN) scan_end(); else scan_ex_end();
        op.what = OP_NONE;
    } else if (op.what == OP_CONNECT) {
        static u32 last;
        if (link_wfc) { connected(1); return; }
        if ((s32)(now - op.until) >= 0) { nds_log("wm: the parent does not answer"); connect_fail(E_FAILED); return; }
        if (op.step & 0x100) { op.step &= 0xFF; last = now; connect_step(); }
        else if (now - last > 250) { last = now; connect_step(); }
    }
}

/* ------------------------------------------------------------------ management frames in */
static void parent_frame(const LanEvent *e, u16 fc, const u8 *f, const u8 *body) {
    const u8 *from = f + 10;
    u32 channel = P16(0x32), aid = 0;
    for (u32 i = 1; i < 16; i++) if (CHILDREN >> i & 1 && mac_same(from, DS(CHILD_MACS + (i - 1) * 6))) aid = i;
    if (fc == 0x00B0 && *(const u16 *)(body + 2) == 1) {
        u32 n = bits(CHILDREN);
        u8 *b = head(0x00B0, from, DS(MAC), DS(MAC), channel, 6);
        *(u16 *)b = 0; *(u16 *)(b + 2) = 2;
        *(u16 *)(b + 4) = !aid && (n >= P16(0x10) || !P16(0xE)) ? 19 : 0;
        send_out();
    } else if (fc == 0x0000) {
        if (aid) child_gone(aid, SC_DISCONNECTED, 1); /* it lost us and comes back */
        for (aid = 1; aid < 16 && CHILDREN >> aid & 1; aid++) {}
        int ok = P16(0xE) && aid <= P16(0x10) && aid < 16;
        u8 ssid[32];
        nds_zero(ssid, 32);
        if (e->len >= 12 + 24 + 4 + 2 + 32 && !body[4] && body[5] <= 32) nds_copy(ssid, body + 6, body[5]);
        u8 *b = head(0x0010, from, DS(MAC), DS(MAC), channel, 10);
        *(u16 *)b = 0x0021; *(u16 *)(b + 2) = ok ? 0 : 19; *(u16 *)(b + 4) = (u16)(ok ? 0xC000u | aid : 0);
        b[6] = 1; b[7] = 2; b[8] = 0x82; b[9] = 0x84;
        send_out();
        if (!ok) return;
        CHILDREN |= (u16)(1u << aid); READY &= (u16)~(1u << aid);
        heard[aid] = lan_ms();
        aid_sender[aid] = e->sender;
        nds_copy(DS(CHILD_MACS + (aid - 1) * 6), from, 6);
        for (int j = 0; j < 8; j++) seq_no[aid][j] = 1;
        nds_log("wm: child %u connected", aid);
        nds_copy(child_event(SC_CONNECTED, aid, 0, from) + 10, ssid + 8, 24);
    } else if ((fc == 0x00C0 || fc == 0x00A0) && aid) child_gone(aid, SC_DISCONNECTED, *(const u16 *)body);
}

static void frame_in(const LanEvent *e) {
    const u8 *f = e->f + 12, *body = f + 24;
    u16 fc = *(const u16 *)f & 0x00FF;
    if (e->len < 12 + 24 + 4) return;
    if (fc == 0x80) {
        if (e->len < 12 + 24 + 12 + 4) return;
        if (e->f[9] < 1 || e->f[9] > 14) return; /* its channel */
        const Bss *s = beacon_seen(e);
        if ((STATE != ST_CHILD && STATE != ST_MP_CHILD) || link_wfc || !mac_same(f + 16, DS(BSSID))) return;
        u8 b[0xC2] __attribute__((aligned(4)));
        if (!describe(s, b, sizeof b)) return;
        u32 n = *(u16 *)(b + 0x3C);
        if (n >= 16 && *(u16 *)(b + 0x48) != my_tgid) { disconnect(1, 0, 0x8002); return; } /* the parent started another game */
        u16 *c = cb(API_IND, E_OK);
        c[2] = SC_BEACON_GOT; c[3] = *(u16 *)(b + 0x48); c[4] = STATE; c[5] = (u16)n;
        nds_copy(c + 6, b + 0x40, (n + 1) & ~1u);
        return;
    }
    if (!mac_same(f + 4, DS(MAC)) || e->len < 12 + 24 + 2 + 4) return;
    if (STATE == ST_PARENT || STATE == ST_MP_PARENT) { if (mac_same(f + 16, DS(MAC))) parent_frame(e, fc, f, body); return; }
    if (op.what == OP_CONNECT && !link_wfc) {
        const u8 *b = DS(op.from);
        if (!mac_same(f + 10, b + 4) || e->len < 12 + 24 + 6 + 4) return;
        if (fc == 0xB0 && op.step == 0 && *(const u16 *)(body + 2) == 2) {
            if (*(const u16 *)(body + 4)) { connect_fail(*(const u16 *)(body + 4) == 19 ? E_OVER_MAX : E_FAILED); return; }
            op.step = 0x101;
        } else if (fc == 0x10 && op.step == 1) {
            if (!*(const u16 *)(body + 2) && !(*(const u16 *)(body + 4) & 15)) { connect_fail(E_FAILED); return; } /* no number for us */
            if (*(const u16 *)(body + 2)) { connect_fail(*(const u16 *)(body + 2) == 19 ? E_OVER_MAX : E_FAILED); return; }
            u32 aid = *(const u16 *)(body + 4) & 15, channel = child_channel();
            u8 parent[6];
            nds_copy(parent, b + 4, 6);
            host_sender = e->sender;
            connected(aid);
            heard[0] = lan_ms();
            lan_child(aid, DS(MAC), parent, channel);
            nds_log("wm: connected, number %u", aid);
        }
        return;
    }
    if ((fc == 0xC0 || fc == 0xA0) && (STATE == ST_CHILD || STATE == ST_MP_CHILD) && !link_wfc && mac_same(f + 10, DS(BSSID)))
        parent_gone(SC_DISCONNECTED, *(const u16 *)body);
}

/* ------------------------------------------------------------------ the multi-poll cycle: parent */
static void mp_poll(void) {
    static const u8 all[6] = {0x03, 0x09, 0xBF, 0, 0, 0};
    u16 connected_now = CHILDREN, ready = READY, to, header;
    if (in_flight) return;
    u8 *b = head(0x0228, all, DS(MAC), DS(MAC), P16(0x32), 0);
    int n = queue_build(b + 6, &header, &to, mp.poll_bmp ? connected_now : ready, ready);
    if (n < 0) { mp_count = mp_limit = 0; return; }
    if (!mp.poll_bmp) to = 0xFFFF;
    to &= connected_now;
    if ((s32)mp_half < (s32)(((RECV_SIZE + 12u) * bits(to) + 0x29) & ~31u)) { queue_flush(0, to); mp_count = mp_limit = 0; return; }
    if (mp_count == 1 || mp_limit == 1) header |= 0x8000; /* the last one of this image */
    *(u16 *)b = (u16)((CHILD_SIZE + 32) * 4 + 102); /* the time each child has */
    *(u16 *)(b + 2) = to;
    *(u16 *)(b + 4) = header;
    nds_zero(b + 6 + n, 4);
    *(u16 *)(W->frame + 10) = (u16)(24 + 6 + n + 4);
    if (!lan_cycle(W->frame, AIR_HEAD + *(u16 *)(W->frame + 10), to, 16715)) {
        /* no network at all, or the last cycle is not over: as a frame nobody answered */
        queue_flush(1, 0);
        mp_count = mp_limit = 0;
    }
}
static void mp_alarm(void) {
    if (STATE == ST_MP_PARENT) {
        if (!CHILDREN) { mp_count = 0; return; }
        int start = !(mp_count > 0 && mp_limit > 0);
        if (mp_count < 0) mp_count = 0;
        mp_count += (int)mp.freq;
        if (mp_count > 256) mp_count = 256;
        mp_limit = (int)mp.max;
        if (start && mp_count > 0 && mp_limit > 0) mp_poll();
    } else if (STATE == ST_MP_CHILD) {
        if (life_ms && lan_ms() - heard[0] > life_ms) { disconnect(1, 0, 0x8001); return; }
        if (!in_flight) child_kick = 1;
    }
}
static void cycle_in(LanCycle *y) {
    u32 buf = mp_buf[mp_size ^= 1], stride = (CHILD_SIZE + 2u + 10 + 1) & ~1u, at = buf + 10, n = 0, now = lan_ms();
    u8 *b = DS(buf);
    u16 missing = y->missing;
    nds_zero(b, 10);
    *(u16 *)b = missing; *(u16 *)(b + 6) = (u16)stride;
    for (u32 aid = 1; aid < 16; aid++) {
        if (!(y->asked >> aid & 1)) continue;
        if ((n + 1) * stride + 10 > mp_half) break;
        u8 *c = DS(at);
        nds_zero(c, stride);
        *(u16 *)(c + 2) = 0x80; *(u16 *)(c + 4) = (u16)aid;
        u32 len = y->len[aid];
        const u8 *f = y->data[aid];
        if (len) {
            heard[aid] = now;
            len = *(const u16 *)(f + 10) < len - 12 ? *(const u16 *)(f + 10) : len - 12;
            len = len > 28 ? len - 28 : 0;                      /* without the 802.11 header and the FCS */
            if ((*(const u16 *)(f + 12) & 0xF0) == 0x50) len = 0; /* an answer without data */
            if (len > stride - 8) len = stride - 8;
            len &= ~1u;
            if (len >= 2) {
                nds_copy(c + 8, f + 12 + 24, len);
                *(u16 *)c = (u16)(len - 2);
                READY |= (u16)(1u << aid);
                if (len > 2) ports_in(aid, *(u16 *)(c + 8), at + 10, (int)len - 2, buf);
            } else *(u16 *)c = 0xFFFF;
        } else if (life_ms && (CHILDREN >> aid & 1) && now - heard[aid] > life_ms) {
            disconnect((u16)(1u << aid), 0, 0x8001);
        }
        n++; at += stride;
    }
    *(u16 *)(b + 4) = (u16)n;
    queue_flush(0, missing);
    u16 *c = cb(API_START_MP, E_OK);
    c[2] = SC_MP_END_IND;
    put32((u8 *)c + 8, buf);
    if (!missing) mp_count--;
    if (mp_limit > 0) mp_limit--; /* wm_step polls again when some are left */
}

/* ------------------------------------------------------------------ the multi-poll cycle: child */
static void answer_build(void) {
    static const u8 all[6] = {0x03, 0x09, 0xBF, 0, 0, 0x10};
    u16 header, to;
    u8 *b = head(0x0118, DS(BSSID), DS(MAC), all, child_channel(), 0);
    int n = queue_build(b + 2, &header, &to, 1, 1);
    if (n < 0) return;
    *(u16 *)b = header | 0x8000; /* the child's images follow the parent's: a DS says so once it has seen a beacon */
    nds_zero(b + 2 + n, 4);
    *(u16 *)(W->frame + 10) = (u16)(24 + 2 + n + 4);
    if (!lan_answer(W->frame, AIR_HEAD + *(u16 *)(W->frame + 10))) { queue_flush(1, 0); return; }
    child_kick = 0;
    child_data = n > 0;
}
static void child_ack(int timeout, int failed) {
    int again = 0;
    if (child_waits & 2) again = queue_flush(0, failed ? 1 : 0);
    int last = child_waits & 4;
    child_waits = 0;
    u16 *c = cb(API_START_MP, timeout ? E_TIMEOUT : failed ? E_SEND_FAILED : E_OK);
    c[2] = SC_MP_ACK_IND;
    if (again || !last) child_kick = 1;
}
static void poll_in(const LanEvent *e) {
    const u8 *f = e->f + 12;
    u32 len = *(const u16 *)(e->f + 10);
    if (len > e->len - 12) len = e->len - 12;
    if (len < 24 + 4 + 2 + 4) return;
    len -= 24 + 4 + 4; /* the header word and the data */
    if (child_waits) child_ack(1, 1); /* the acknowledgement was lost */
    heard[0] = lan_ms();
    child_poll_at = heard[0];
    u32 buf = mp_buf[mp_size ^= 1];
    if (len + 0x30 > mp_half) len = (mp_half - 0x30) & ~1u;
    u8 *b = DS(buf);
    nds_zero(b, 0x30);
    *(u16 *)(b + 6) = (u16)(len - 2);
    b[0xF] = 0x80;
    nds_copy(b + 0x14, f, 24);
    nds_copy(b + 0x2C, f + 24, 4 + len);
    int size = (*(const u16 *)(f + 24) - 102) / 4 - 32;
    if (size >= 0 && (size > 512 ? 512 : size) != CHILD_SIZE) set_child_size((u32)(size > 512 ? 512 : size));
    u16 header = *(u16 *)(b + 0x30);
    child_waits = 1 | (e->replied ? 2 : 0) | (header & 0x8000 ? 4 : 0);
    u16 *c = cb(API_START_MP, E_OK);
    c[2] = SC_MP_IND;
    put32((u8 *)c + 8, buf);
    if (len > 2) ports_in(0, header, buf + 0x32, (int)len - 2, buf);
}

static void event_in(const LanEvent *e) {
    if (e->kind == LAN_BEACON) frame_in(e);
    else if (e->kind == LAN_LOST) {
        if (STATE == ST_PARENT || STATE == ST_MP_PARENT) {
            for (u32 aid = 1; aid < 16; aid++) if (CHILDREN >> aid & 1 && aid_sender[aid] == e->sender) child_gone(aid, SC_DISCONNECTED, 0x8001);
        } else if ((STATE == ST_CHILD || STATE == ST_MP_CHILD) && !link_wfc && host_sender == e->sender) parent_gone(SC_DISCONNECTED, 0x8001);
        for (int i = 0; i < SEEN; i++) if (W->seen[i].sender == e->sender) W->seen[i].len = 0;
    } else if (STATE == ST_MP_CHILD && MP_ON) {
        if (e->kind == LAN_CMD) poll_in(e);
        else if (child_waits) child_ack(0, !(child_waits & 2) ? 0 : *(const u16 *)(e->f + 12 + 26) >> AID & 1);
    } else if (e->kind == LAN_CMD && STATE == ST_CHILD) heard[0] = lan_ms();
}

/* ------------------------------------------------------------------ commands */
static void mac_set(void) {
    static const u8 own[6] = {0x00, 0x09, 0xBF, 0x4E, 0x32, 0x43};
    u8 *m = DS(SHARED_MAC);
    if (!(m[0] | m[1] | m[2] | m[3] | m[4] | m[5])) nds_copy(m, own, 6);
    const char *v = 0;
    if (nds_arg("--wlan-mac", &v) && v && *v >= '0' && *v <= '9') {
        u32 n = 0;
        while (*v >= '0' && *v <= '9') n = n * 10 + (u32)(*v++ - '0');
        m[5] = (u8)n;
    }
    nds_copy(DS(MAC), m, 6);
}
static void common_init(void) {
    CHILDREN = READY = 0;
    MP_ON = DCF_ON = 0;
    S32(0x14) = 0; S32(0x1C) = 0;
    sizes_clear();
    mp.min = 1; mp.freq = 1; mp.max = 6; mp.retries = 0; mp.poll_bmp = 0; mp.single = 0;
    NO_PRECHECK = 0;
    AID = 0;
    S16(0xC6) = 0;
    for (int k = 0; k < 16; k++) for (int j = 0; j < 8; j++) seq_no[k][j] = 1;
    queue_clear();
    link_wfc = 0;
    op.what = OP_NONE;
    lan_child(0, 0, 0, 0);
    STATE = ST_STOP;
}
static void radio_on(void) {
    ENABLED = 0x3FFE;
    ALLOWED = 0x1041; /* channels 1, 7 and 13 (channel n at bit n - 1) */
    life_ms = 4000;
    LINK = 3;
    mac_set();
    lan_power(1);
    STATE = ST_IDLE;
}
static u32 param(u32 value) { return value ? value : 16; }

/* the library's parameter block: mask, then the fields its bits select. old: the previous ones */
static u16 mp_param(const u8 *p, u16 *old) {
    static u16 parent_gap = 1000, child_gap = 0, parent_line = 260, child_line = 240; /* kept for the library's questions; not used */
    u32 mask = get32(p);
    const u16 *v = (const u16 *)(p + 4);
    u16 result = E_OK;
    if ((STATE == ST_MP_PARENT || STATE == ST_MP_CHILD) && (mask & 0x2C00)) { mask &= ~0x2C00u; result = E_ILLEGAL; }
    if (old) {
        put32((u8 *)old, 0x3FFF);
        u16 now[] = {(u16)mp.min, (u16)mp.freq, (u16)mp.max, PARENT_SIZE, CHILD_SIZE, parent_gap, child_gap, parent_line, child_line, (u16)mp.retries,
                     (u16)(mp.poll_bmp | mp.single << 8), (u16)(NO_PRECHECK << 8)};
        nds_copy(old + 2, now, sizeof now);
    }
    if (mask & 1) mp.min = param(v[0]);
    if (mask & 2) mp.freq = param(v[1]);
    if (mask & 4) mp.max = param(v[2]);
    if (mask & 8) { if (PARENT_MAX < (u16)((v[3] + 1) & ~1)) result = E_PARAM; else set_parent_size(v[3]); }
    if (mask & 16) { if (((v[4] + 1) & ~1) > 512) result = E_PARAM; else set_child_size(v[4]); }
    if (mask & 32) { if (v[5] > 10000) result = E_PARAM; else parent_gap = v[5]; }
    if (mask & 64) { if (v[6] > 10000) result = E_PARAM; else child_gap = v[6]; }
    for (int k = 0; k < 2; k++) if (mask & (128u << k)) {
        u16 line = v[7 + k];
        if (line > 262 || (line > 190 && line < 220)) result = E_PARAM;
        else if (k) child_line = line; else parent_line = line;
    }
    if (mask & 512) mp.retries = v[9];
    if (mask & 1024) mp.poll_bmp = p[24] != 0;
    if (mask & 2048) mp.single = p[25] != 0;
    if (mask & 8192) NO_PRECHECK = p[27];
    return result;
}

static void start_mp(const u8 *r) {
    u32 recv = get32(r + 4), recv_size = get32(r + 8), send = get32(r + 12), send_size = get32(r + 16), flags = get32(r + 48);
    u16 err = E_OK;
    if (!NO_PRECHECK) {
        u32 need = AID ? RECV_MAX + 0x51u : (RECV_MAX + 12u) * P16(0x10) + 0x29;
        if (send_size < ((SEND_MAX + 31u) & ~31u) || recv_size < (need & ~31u)) err = E_PARAM;
    }
    if (!err && STATE != ST_PARENT && STATE != ST_CHILD) err = E_ILLEGAL;
    if (!err) {
        queue_clear();
        mp_param(r + 20, 0);
        if (flags & 4) mp.max = param(*(const u16 *)(r + 56));
        if (flags & 1) mp.min = param(*(const u16 *)(r + 52));
        if (flags & 2) mp.freq = param(*(const u16 *)(r + 54));
        if (mp.freq > mp.max) mp.freq = mp.max;
        if (flags & 0x200) mp.retries = *(const u16 *)(r + 58);
        if (flags & 0x400) mp.poll_bmp = r[60] != 0;
        if (flags & 0x800) mp.single = r[61] != 0;
        mp_buf[0] = recv; mp_buf[1] = recv + recv_size; mp_half = recv_size; mp_size = 0;
        S16(0x72) = (u16)recv_size;
        S32(0x74) = mp_buf[0]; S32(0x78) = mp_buf[1]; S32(0x7C) = send; S16(0x80) = (u16)send_size;
        mp_count = mp_limit = 0;
        for (int i = 0; i < 16; i++) heard[i] = lan_ms();
        child_waits = 0; child_kick = STATE == ST_CHILD;
        STATE = STATE == ST_CHILD ? ST_MP_CHILD : ST_MP_PARENT;
        MP_ON = 1;
        nds_log("wm: exchanges start, %s, sizes %u and %u, %u per image", AID ? "child" : "parent", PARENT_SIZE, CHILD_SIZE, mp.freq);
    }
    cb(API_START_MP, err)[2] = SC_MP_START;
}

static void command(const u8 *r) {
    u32 id = *(const u16 *)r & 0x7FFF, a = get32(r + 4);
    if (logging && id != API_SET_DATA && id != API_SET_DCF && id != API_SCAN && id != API_SCAN_EX) nds_log("wm: command %u (%x) state %u image %u", id, a, st ? STATE : 0, nds_frame);
    if (id == API_INIT || id == API_ENABLE) {
        work = a;
        st = get32(r + 8);
        reply_buf = get32(r + 12);
        put32(DS(a), st);
        put32(DS(a + 8), reply_buf);
        /* the ARM7's pool of request buffers, not used here: all free */
        for (u32 i = 0; i < 32; i++) REG32(a + 0xD0 + 16 * i) = 0x8000;
        common_init();
        if (id == API_INIT) radio_on();
        else if (nds_wfc_profile) wfc_wm_init(0, 0); /* its arguments, and the game's texts: WCM is in memory by now */
        cb((u16)id, E_OK);
        return;
    }
    if (!st) return;
    switch (id) {
    case API_RESET:
        all_end();
        if (STATE > ST_STOP) STATE = ST_IDLE;
        cb(API_RESET, E_OK);
        break;
    case API_END: {
        int ok = STATE == ST_IDLE;
        if (ok) { STATE = ST_READY; lan_power(0); }
        cb(API_END, ok ? E_OK : E_ILLEGAL);
        break;
    }
    case API_DISABLE: { int ok = STATE == ST_STOP; if (ok) STATE = ST_READY; cb(API_DISABLE, ok ? E_OK : E_ILLEGAL); break; }
    case API_POWER_ON: { int ok = STATE == ST_STOP; if (ok) radio_on(); cb(API_POWER_ON, ok ? E_OK : E_ILLEGAL); break; }
    case API_POWER_OFF: { int ok = STATE == ST_IDLE; if (ok) { STATE = ST_STOP; lan_power(0); } cb(API_POWER_OFF, ok ? E_OK : E_ILLEGAL); break; }
    case API_SET_PARENT:
        nds_copy(DS(PARAM), DS(a), 0x40);
        cb(API_SET_PARENT, P16(0x32) - 1u < 13u ? E_OK : E_PARAM);
        break;
    case API_START_PARENT: {
        u16 err = STATE != ST_IDLE ? E_ILLEGAL : ALLOWED >> (P16(0x32) - 1) & 1 ? E_OK : E_PARAM;
        if (!err) {
            MODE = 1; AID = 0; CHILDREN = READY = 0;
            nds_copy(DS(BSSID), DS(MAC), 6);
            info_build();
            set_max_sizes(P16(0x34) + (P16(0x14) ? 42u : 0), P16(0x36) + (P16(0x14) ? 6u : 0));
            STATE = ST_PARENT;
            beacon_at = lan_ms() - 1000;
            nds_log("wm: parent on channel %u, up to %u children", P16(0x32), P16(0x10));
        }
        u16 *c = cb(API_START_PARENT, err);
        c[4] = SC_PARENT_START;
        if (!err) { c[22] = PARENT_SIZE; c[23] = CHILD_SIZE; }
        break;
    }
    case API_END_PARENT: {
        int ok = STATE == ST_PARENT;
        if (ok) { all_end(); STATE = ST_IDLE; }
        cb(API_END_PARENT, ok ? E_OK : E_ILLEGAL);
        break;
    }
    case API_SCAN: case API_SCAN_EX: {
        u32 channels = *(const u16 *)(r + 2);
        u16 err = STATE != ST_IDLE && STATE != ST_CLASS1 && STATE != ST_SCAN ? E_ILLEGAL : E_OK;
        if (!err && (!channels || !a || (id == API_SCAN ? channels > 13 : *(const u16 *)(r + 8) < 64))) err = E_PARAM;
        if (err) { cb_state((u16)id, err, SC_NOT_FOUND); break; }
        MODE = 2; STATE = ST_SCAN;
        u32 time = *(const u16 *)(r + (id == API_SCAN ? 8 : 10));
        op.what = id == API_SCAN ? OP_SCAN : OP_SCAN_EX;
        if (id == API_SCAN_EX) time *= bits(channels & 0x1FFF);
        op.until = lan_ms() + (time > 500 ? 500 : time < 30 ? 30 : time);
        nds_copy(op.r, r, CB_SIZE);
        break;
    }
    case API_END_SCAN: { int ok = STATE == ST_SCAN; if (ok) STATE = ST_IDLE; cb(API_END_SCAN, ok ? E_OK : E_ILLEGAL); break; }
    case API_CONNECT: {
        u16 err = STATE != ST_IDLE ? E_ILLEGAL : E_OK;
        if (!err) {
            nds_copy(DS(work + 0x10), DS(a), 0xC0); /* the description of the parent, kept there as by the ARM7 */
            const u8 *b = DS(work + 0x10);
            u32 channel = *(u16 *)(b + 0x36);
            if (*(u16 *)(b + 0x3C) >= 16 && !(b[0x4B] & 1)) err = E_NO_ENTRY;
            else if (channel - 1 > 12) err = E_PARAM;
        }
        cb_state(API_CONNECT, err, SC_CONNECT_START);
        if (err) break;
        op.from = work + 0x10;
        const u8 *b = DS(op.from);
        MODE = *(u16 *)(b + 0x3C) ? 2 : 3;
        STATE = ST_CLASS1;
        S16(0xC6) = get32(r + 32) ? 1 : 0;
        op.what = OP_CONNECT;
        op.step = 0x100;
        op.until = lan_ms() + 4000;
        nds_copy(op.r, r, CB_SIZE);
        link_wfc = wfc_ap_is(b + 4);
        if (link_wfc) wfc_ap_connect(1);
        break;
    }
    case API_DISCONNECT: {
        int ok = STATE == ST_PARENT || STATE == ST_MP_PARENT || ((STATE == ST_CHILD || STATE == ST_MP_CHILD || STATE == ST_DCF) && CHILDREN);
        u16 done = ok ? disconnect((u16)a, 1, 0) : 0;
        u16 *c = cb(API_DISCONNECT, ok ? E_OK : E_ILLEGAL);
        c[4] = (u16)a; c[5] = done;
        break;
    }
    case API_START_MP: start_mp(r); break;
    case API_SET_DATA: queue_put(r); break;
    case API_END_MP: {
        int ok = STATE == ST_MP_PARENT || STATE == ST_MP_CHILD;
        if (ok) { mp_stop(); queue_flush(1, 0); queue_drop(0xFFFF); }
        cb(API_END_MP, ok ? E_OK : E_ILLEGAL);
        break;
    }
    case API_START_DCF:
        dcf_buf[0] = a; dcf_size = *(const u16 *)(r + 8); dcf_buf[1] = a + dcf_size; dcf_index = 0;
        STATE = ST_DCF; DCF_ON = 1;
        cb(API_START_DCF, E_OK)[2] = SC_DCF_START;
        break;
    case API_SET_DCF:
        if (link_wfc) wfc_ap_send(get32(r + 12), get32(r + 16));
        cb(API_SET_DCF, E_OK);
        break;
    case API_END_DCF: { int ok = STATE == ST_DCF; if (ok) { DCF_ON = 0; STATE = ST_CHILD; } cb(API_END_DCF, ok ? E_OK : E_ILLEGAL); break; }
    case API_GAME_INFO:
        S32(0xE8) = a; P16(4) = *(const u16 *)(r + 8);
        S32(0xE8 + 8) = get32(r + 12); P16(0xC) = *(const u16 *)(r + 16);
        P16(0xE) = r[20] & 1; P16(0x12) = r[20] >> 1 & 1; P16(0x14) = r[20] >> 2 & 1; P16(0x16) = r[20] >> 3 & 1;
        info_build();
        cb(API_GAME_INFO, E_OK);
        break;
    case API_ENTRY: P16(0xE) = (u16)a; info_build(); cb(API_ENTRY, E_OK); break;
    case API_LIFE_TIME: {
        u32 t = *(const u16 *)(r + 16);
        life_ms = t == 0xFFFF ? 0 : t ? t * 100 : 1;
        for (int i = 0; i < 16; i++) heard[i] = lan_ms();
        cb(API_LIFE_TIME, E_OK);
        break;
    }
    case API_MEASURE: {
        u16 *c = cb(API_MEASURE, STATE == ST_IDLE ? E_OK : E_ILLEGAL);
        c[4] = *(const u16 *)(r + 6); c[5] = 0; /* this channel, not busy */
        break;
    }
    case API_MP_PARAM: {
        u16 old[14];
        nds_zero(old, sizeof old);
        u16 result = mp_param(r + 4, old), *c = cb(API_MP_PARAM, result);
        put32((u8 *)c + 4, a);
        nds_copy(c + 4, old, sizeof old);
        break;
    }
    case API_BEACON_PERIOD: P16(0x18) = (u16)a; cb(API_BEACON_PERIOD, E_OK); break;
    case API_TEST_ON: case API_TEST_OFF: case 41: case 42: cb((u16)id, E_DISABLED); break;
    case API_POWER_SAVE: cb(API_POWER_SAVE, STATE == ST_DCF ? E_OK : E_ILLEGAL); break;
    case API_WEP: case API_WEP_EX: case API_BEACON_IND: case API_COUNTER_INIT: case API_COUNTER: cb((u16)id, E_OK); break;
    default: nds_log("wm: command %u not known", id); break;
    }
}

/* a command from the ARM9: copied, then its buffer is free again */
void wm_pxi(u32 addr) {
    if (!W) {
        W = os_mem_alloc(0, sizeof *W);
        if (!W) { nds_log("wm: not enough memory"); return; }
        nds_zero(W, sizeof *W);
        logging = nds_arg("--wlan-log", 0);
    }
    if (req_w - req_r < REQS) nds_copy(W->req[req_w++ % REQS], DS(addr), CB_SIZE);
    REG16(addr) |= 0x8000;
}

/* everything the ARM7 would do by now. Called at each poll of the registers (io.c), cheap when nothing is due.
 * As on the ARM7, which waits for the answer buffer, one thing at a time: the next one is only looked at when the game has
 * taken the answers of the last (the receive buffers are reused) */
void wm_step(void) {
    if (!W || (REPLY_BUSY & 1)) return;
    if (nds_frame != frame_seen) { frame_seen = nds_frame; vb_at = lan_ms(); alarm_due = 1; }
    for (int guard = 0; guard < 16; guard++) {
        if (cb_r != cb_w) { cb_deliver(); return; }
        LanEvent *e;
        LanCycle *y;
        if (st && (y = lan_cycle_end())) {
            if (STATE == ST_MP_PARENT && MP_ON && in_flight) cycle_in(y);
            lan_cycle_done();
            if (STATE == ST_MP_PARENT && mp_count > 0 && mp_limit > 0 && CHILDREN) mp_poll();
            continue;
        }
        if ((e = lan_event())) { if (st && STATE != ST_READY) event_in(e); lan_event_done(); continue; }
        if (op.what) op_step();
        else if (req_r != req_w) { command(W->req[req_r % REQS]); req_r++; continue; }
        if (cb_r != cb_w) continue;
        if (!st || STATE < ST_PARENT) return;
        u32 now = lan_ms();
        if (alarm_due && now - vb_at >= 4) { alarm_due = 0; mp_alarm(); if (cb_r != cb_w) continue; }
        if (STATE == ST_MP_CHILD) {
            /* an answer that only says "nothing" gives its place to data that came meanwhile */
            if (!child_kick && !child_waits && in_flight && !child_data && queue_any() && lan_answer_back()) { queue_flush(1, 0); child_kick = 1; }
            /* data at once: the images of the two machines are not in step, and the next poll may be close */
            if (!in_flight && !child_waits && (queue_any() || (child_kick && now - vb_at >= 4))) answer_build();
            if (child_waits && now - child_poll_at > 60) child_ack(1, 1);
            if (cb_r != cb_w) continue;
        }
        if ((STATE == ST_PARENT || STATE == ST_MP_PARENT) && lan_on() && now - beacon_at >= P16(0x18)) {
            beacon_at = now;
            beacon_send();
            cb_state(API_START_PARENT, E_OK, SC_BEACON_SENT);
            continue;
        }
        if (DCF_ON && link_wfc) {
            u32 buf = dcf_buf[dcf_index ^ 1];
            if (wfc_ap_receive(DS(buf), dcf_size)) {
                dcf_index ^= 1;
                u16 *c = cb(API_START_DCF, E_OK);
                c[2] = SC_DCF_IND;
                put32((u8 *)c + 8, buf);
                continue;
            }
        }
        return;
    }
}

void wm_start(void) {
    if (!nds_wm_pxi) return;
    REG16(SHARED_CHANNELS) = 0x1041;
    lan_init();
}
