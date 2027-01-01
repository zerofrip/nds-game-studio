/* The DS's local wireless over the network, in the format of melonDS's LAN games: a game here and the same game in melonDS
 * (or here on another machine) see each other as two DS consoles in one room.
 *
 * The transport is ENet (UDP; its wire format is public, this is an own, minimal implementation of the part a LAN game
 * uses: connect, disconnect, ping, reliable packets in order, unsequenced packets; no fragments, compression or checksum).
 * Channel 0 carries the session (who is there), channel 1 the radio frames, each with a 24-byte header (sender, kind,
 * length, time of the sender's radio clock). See native/WIFI.md.
 *
 * A thread of its own owns the socket: a DS parent polls its children and expects their answers at once (melonDS waits
 * 25 ms at most), which cannot wait for the game's next interrupt. The game's side only meets it through rings and flags.
 *
 *   --wlan-join <a.b.c.d>[:<port>]  join the LAN game at that address (the PC running melonDS as the LAN host)
 *   --wlan-host [<port>]            be the LAN host (melonDS joins this machine's address)
 *   --wlan-name <name>              the player's name in melonDS's list
 *   --wlan-log                      log the session */
#include "lan.h"
#include "os.h"

#define PORT 7064
#define PEERS 4             /* the other players */
#define QUEUED 6            /* reliable packets waiting for their acknowledgement, per peer */
#define RELIABLE 900        /* the player list is 834 bytes */
#define EVENTS 32
#define SENDS 16
#define PLAYER 52           /* an entry of the player list: number, name[32], status, address, local, ping */
#define ANSWER_WAIT 25      /* ms for the children's answers, as melonDS */
#define SILENCE 10000       /* ms without a packet: the peer is gone */

enum { C_ACK = 1, C_CONNECT, C_VERIFY, C_DISCONNECT, C_PING, C_RELIABLE, C_UNRELIABLE, C_FRAGMENT, C_UNSEQUENCED,
       C_BANDWIDTH, C_THROTTLE, C_UNRELIABLE_FRAGMENT, C_COUNT };
enum { P_FREE = 0, P_CONNECTING, P_ACCEPTING, P_UP };
enum { S_INIT = 1, S_INFO, S_LIST, S_ON, S_OFF };  /* session messages */
enum { PL_NONE = 0, PL_CLIENT, PL_HOST, PL_CONNECTING };
#define SESSION_MAGIC 0x504E414Cu
#define SESSION_VERSION 1u
#define FRAME_MAGIC 0x4946494Eu

typedef struct { u8 used; u8 channel; u16 seq; u16 len; u32 sent, tries; u8 d[RELIABLE]; } Reliable;
typedef struct {
    int state;
    u32 addr, port;
    u16 id;                 /* the peer's number for us */
    u8 in_session, out_session;
    u32 connect_id;
    u16 seq_out[3], seq_in[3]; /* reliable, per channel; [2]: the connection itself (channel 255) */
    u16 group;              /* unsequenced */
    u32 heard, pinged;
    int player;             /* number in the session, -1: not yet */
    Reliable q[QUEUED];
} Peer;

typedef struct {
    Peer peer[PEERS];
    u8 players[16][PLAYER];
    LanEvent ev[EVENTS];
    struct { u32 len; u8 f[LAN_FRAME]; } out[SENDS];
    u8 answer[LAN_FRAME];
    u8 cmd[LAN_FRAME];
    LanCycle cycle;
    u8 packet[2048];
} Lan;
static Lan *L;

static int hosting, logging;
static u32 port_here = PORT, join_addr, join_port = PORT;
static const char *own_name = "3DS";
static u32 sock = OS_NO_SOCKET, sock_retry;
static int my_id;
static volatile int power, power_told;
static volatile u32 ev_r, ev_w, out_r, out_w;
static s64 t0;

/* child */
static volatile u32 my_aid, my_channel;
static u8 my_mac[6], my_parent[6];
static u16 my_seq;
enum { A_EMPTY = 0, A_READY, A_BUSY };
static volatile u32 answer_state;
static u32 answer_len;
static int cmd_kept;        /* the last poll went to the game's side: its acknowledgement goes there too */
static struct { u32 polls, data, refused, cycles, missed, slipped, pause; } count; /* for --wlan-log */

/* parent */
enum { CY_IDLE = 0, CY_ASKED, CY_WAIT, CY_DONE };
static volatile u32 cycle_state;
static u32 cmd_len, cycle_from, cycle_next;
static u16 cycle_got;
static u32 cycle_blank; /* players that answered with nothing */
static u64 cycle_time;

#define BARRIER() __sync_synchronize()

/* ------------------------------------------------------------------ small helpers */
static u16 be16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u8 *w16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; return p + 2; }
static u8 *w32(u8 *p, u32 v) { w16(p, v >> 16); w16(p + 2, v); return p + 4; }
static u16 le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 le32(const u8 *p) { return le16(p) | (u32)le16(p + 2) << 16; }
static void p16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void p32(u8 *p, u32 v) { p16(p, v); p16(p + 2, v >> 16); }
static int same(const u8 *a, const u8 *b, u32 n) { while (n--) if (*a++ != *b++) return 0; return 1; }

static s64 freq;
static u64 ms_per_tick; /* 32 bits after the point */
static void clock_init(void) { freq = os_time_freq(); ms_per_tick = (1000ull << 32) / (u64)freq; t0 = os_time_now(); }
/* ms: how much later the radio's clock runs than the machine's (clock_follow, radio_time). Written by the network thread only;
 * one word, so the game's thread always reads a whole value, and it lasts 49 days of holding back. */
static volatile u32 slip;
u64 lan_us(void) {
    if (!freq) clock_init();
    u64 t = (u64)(os_time_now() - t0), f = (u64)freq;
    return t / f * 1000000u + t % f * 1000000u / f - (u64)slip * 1000u;
}
/* asked at each poll of the registers: no division */
u32 lan_ms(void) {
    if (!freq) clock_init();
    return (u32)(((u64)(os_time_now() - t0) >> 12) * ms_per_tick >> 20);
}
int lan_on(void) { return L != 0; }

/* ------------------------------------------------------------------ ENet: packets out */
static void transmit(Peer *p, const u8 *cmd, u32 len) {
    u8 d[RELIABLE + 64];
    u8 *w = d;
    if (len + 4 > sizeof d) return;
    u32 to = p->state == P_CONNECTING ? 0xFFFu : (u32)p->id | (u32)p->out_session << 12;
    w = w16(w, to | 0x8000u);       /* with the time, for the acknowledgements */
    w = w16(w, lan_ms() & 0xFFFF);
    nds_copy(w, cmd, len);
    os_udp_send(sock, p->addr, p->port, d, (u32)(w - d) + len);
}

static void peer_free(Peer *p) {
    for (int i = 0; i < QUEUED; i++) p->q[i].used = 0;
    p->state = P_FREE;
    p->player = -1;
}

/* cmd: the whole command; its sequence number is filled here. It is sent again until it is acknowledged */
static void reliable(Peer *p, u32 channel, u8 *cmd, u32 head, const void *data, u32 len) {
    int c = channel == 0xFF ? 2 : (int)channel;
    for (int i = 0; i < QUEUED; i++) {
        Reliable *q = &p->q[i];
        if (q->used) continue;
        if (head + len > RELIABLE) return;
        q->used = 1; q->channel = (u8)channel; q->seq = ++p->seq_out[c];
        cmd[0] |= 0x80; cmd[1] = (u8)channel;
        w16(cmd + 2, q->seq);
        nds_copy(q->d, cmd, head);
        if (len) nds_copy(q->d + head, data, len);
        q->len = (u16)(head + len);
        q->sent = lan_ms(); q->tries = 1;
        transmit(p, q->d, q->len);
        return;
    }
    if (logging) nds_log("wlan: a peer does not acknowledge, packet dropped");
}
static void session_send(Peer *p, const void *data, u32 len) {
    u8 c[6] = {C_RELIABLE};
    w16(c + 4, len);
    reliable(p, 0, c, sizeof c, data, len);
}
static void session_all(const void *data, u32 len) {
    for (int i = 0; i < PEERS; i++) if (L->peer[i].state == P_UP && L->peer[i].player >= 0) session_send(&L->peer[i], data, len);
}

/* a radio frame: to one peer, or to all (p = 0) */
static void frame_send(Peer *p, u32 kind, const u8 *f, u32 len, u64 time) {
    u8 d[8 + 24 + LAN_FRAME];
    if (len > LAN_FRAME) return;
    for (int i = 0; i < PEERS; i++) {
        Peer *q = p ? p : &L->peer[i];
        if (q->state == P_UP && q->player >= 0) {
            d[0] = C_UNSEQUENCED | 0x40; d[1] = 1; d[2] = d[3] = 0;
            w16(d + 4, ++q->group);
            w16(d + 6, 24 + len);
            p32(d + 8, FRAME_MAGIC);
            p32(d + 12, (u32)my_id);
            p32(d + 16, kind);
            p32(d + 20, len);
            p32(d + 24, (u32)time);
            p32(d + 28, (u32)(time >> 32));
            if (len) nds_copy(d + 32, f, len);
            transmit(q, d, 32 + len);
        }
        if (p) return;
    }
}

/* ------------------------------------------------------------------ events for the game's side */
static LanEvent *event_new(void) { return ev_w - ev_r < EVENTS ? &L->ev[ev_w % EVENTS] : 0; }
static void event_push(void) { BARRIER(); ev_w++; }
static void event_lost(int player) {
    LanEvent *e = event_new();
    if (!e) return;
    e->kind = LAN_LOST; e->sender = (u8)player; e->len = 0;
    event_push();
}
LanEvent *lan_event(void) { if (!L || ev_r == ev_w) return 0; BARRIER(); return &L->ev[ev_r % EVENTS]; }
void lan_event_done(void) { BARRIER(); ev_r++; }

/* ------------------------------------------------------------------ session */
static void player_set(int id, u32 status, u32 addr) {
    u8 *e = L->players[id];
    p32(e, (u32)id);
    p32(e + 36, status);
    p32(e + 40, addr);
}
static void own_entry(u8 *e, int id, u32 status) {
    nds_zero(e, PLAYER);
    p32(e, (u32)id);
    for (u32 i = 0; i < 31 && own_name[i]; i++) e[4 + i] = (u8)own_name[i];
    p32(e + 36, status);
}
static void list_send(void) {
    u8 d[2 + 16 * PLAYER];
    d[0] = S_LIST; d[1] = 0;
    for (int i = 0; i < 16; i++) if (le32(L->players[i] + 36)) d[1]++;
    nds_copy(d + 2, L->players, sizeof L->players);
    session_all(d, sizeof d);
}
static void lost(Peer *p, const char *why) {
    int player = p->player;
    nds_log("wlan: player %d gone (%s)", player, why);
    peer_free(p);
    if (player < 0) return;
    event_lost(player);
    if (hosting) { nds_zero(L->players[player], PLAYER); list_send(); }
}

static void session_in(Peer *p, const u8 *d, u32 len) {
    if (!len) return;
    if (hosting) {
        if (p->state == P_UP && p->player >= 1 && p->player <= PEERS && d[0] == S_INFO && len == 9 + PLAYER && le32(d + 1) == SESSION_MAGIC && le32(d + 5) == SESSION_VERSION && (int)le32(d + 9) == p->player) {
            u8 *e = L->players[p->player];
            nds_copy(e, d + 9, PLAYER);
            e[4 + 31] = 0;
            u8 a[4];
            w32(a, p->addr);
            player_set(p->player, PL_CLIENT, le32(a)); /* the address in network order, as ENet keeps it */
            nds_log("wlan: player %d joined (%s)", p->player, (const char *)e + 4);
            list_send();
            if (power) { u8 on = S_ON; session_send(p, &on, 1); }
        }
    } else if (d[0] == S_INIT && len == 11 && le32(d + 1) == SESSION_MAGIC && le32(d + 5) == SESSION_VERSION) {
        my_id = d[9] & 15;
        p->player = 0;
        u8 info[9 + PLAYER];
        info[0] = S_INFO;
        p32(info + 1, SESSION_MAGIC);
        p32(info + 5, SESSION_VERSION);
        own_entry(info + 9, my_id, PL_CONNECTING);
        session_send(p, info, sizeof info);
        nds_log("wlan: joined the LAN game as player %d", my_id);
        if (power) { u8 on = S_ON; session_send(p, &on, 1); }
    }
}

/* a new peer of the host: its number, then the invitation */
static void peer_up(Peer *p) {
    p->state = P_UP;
    if (!hosting) return;
    int id = 1;
    while (id < 16 && le32(L->players[id] + 36)) id++;
    if (id > PEERS) { peer_free(p); return; }
    p->player = id;
    nds_zero(L->players[id], PLAYER);
    player_set(id, PL_CONNECTING, 0);
    u8 d[11];
    d[0] = S_INIT;
    p32(d + 1, SESSION_MAGIC);
    p32(d + 5, SESSION_VERSION);
    d[9] = (u8)id; d[10] = PEERS + 1;
    session_send(p, d, sizeof d);
}

/* ------------------------------------------------------------------ radio frames in */
static void null_answer(u8 *f) {
    nds_zero(f, AIR_HEAD + 28);
    f[8] = 0x14; f[9] = (u8)my_channel; p16(f + 10, 28);
    p16(f + 12, 0x0158); p16(f + 14, 0x00F0);
    nds_copy(f + 16, my_parent, 6);
    nds_copy(f + 22, my_mac, 6);
    f[28] = 0x03; f[29] = 0x09; f[30] = 0xBF; f[33] = 0x10;
}

/* A melonDS child lives by the parent's clock: it takes a poll when its own time has come to the poll's, and answers then. It
 * falls behind each time its emulation is slowed and never catches up, until all of its answers come after ANSWER_WAIT.
 * So the parent waits for it: when several answers in a row are late by the radio's clock (one alone is the network), or one
 * is too late to count at all (the child stood still for a moment; it now answers few polls), that clock goes back to about
 * where the child is. */
static void clock_follow(u64 time) {
    static u32 least = ~0u, seen;
    s64 late = (s64)(lan_us() - time);
    if (late < 0) late = 0;
    if (late > 5000000) return;
    if ((u32)late < least) least = (u32)late;
    seen++;
    if (late > ANSWER_WAIT * 1000) least = (u32)late;
    else if (seen < 4) return;
    if (least > 12000) { u32 ms = (least - 8000) / 1000; slip += ms; count.slipped += ms; }
    seen = 0; least = ~0u;
}

static void frame_in(Peer *p, const u8 *d, u32 len) {
    if (len < 24 || le32(d) != FRAME_MAGIC || !power) return;
    u32 kind = le32(d + 8), size = le32(d + 12);
    u64 time = le32(d + 16) | (u64)le32(d + 20) << 32;
    const u8 *f = d + 24;
    if (size > len - 24 || size > LAN_FRAME) return;
    u32 aid = kind >> 16;
    kind &= 0xFFFF;
    if (kind == 2) { /* a child's answer to our poll */
        if (size && aid && cycle_time && lan_ms() - cycle_from < 500) clock_follow(time); /* a parent, here or as the LAN's guest */
        if (cycle_state != CY_WAIT || time + 32 < cycle_time) return;
        if (!size) { cycle_blank |= 1u << p->player; return; }
        if (aid - 1 > 14 || size > LAN_REPLY || size < AIR_HEAD + 28) return;
        nds_copy(L->cycle.data[aid], f, size);
        L->cycle.len[aid] = (u16)size;
        cycle_got |= (u16)(1u << aid);
        return;
    }
    if (size < AIR_HEAD + 24) return;
    int replied = 0;
    if (kind == 1) {
        /* an answer leaves when the poll has gone by (4 us a byte at 2 Mbit/s): melonDS drops the ones dated before */
        u64 after = time + le16(f + 10) * (f[8] == 0x14 ? 4u : 8u);
        if (size < AIR_HEAD + 28 || !my_aid || !same(f + 12 + 10, my_parent, 6) || !(le16(f + 12 + 26) >> my_aid & 1)) {
            frame_send(p, 2, 0, 0, after); /* the parent need not wait for this DS */
            if (size < AIR_HEAD + 28 || !my_aid || !same(f + 12 + 10, my_parent, 6)) return;
        } else if (ev_w - ev_r > EVENTS - 3) {
            /* The game has not looked at its registers for a while (loading) and this poll cannot be kept. An answer would
             * tell the parent that its data arrived; without one it sends the data again. */
            frame_send(p, 2, 0, 0, after);
            count.polls++; count.refused++;
            cmd_kept = 0;
            return;
        } else if (__sync_bool_compare_and_swap(&answer_state, A_READY, A_BUSY)) {
            p16(L->answer + 12 + 22, my_seq); my_seq += 0x10;
            frame_send(p, 2 | my_aid << 16, L->answer, answer_len, after);
            BARRIER();
            answer_state = A_EMPTY;
            replied = 1;
            count.data++;
        } else {
            u8 none[AIR_HEAD + 28];
            null_answer(none);
            p16(none + 12 + 22, my_seq); my_seq += 0x10;
            frame_send(p, 2 | my_aid << 16, none, sizeof none, after);
        }
        count.polls++;
        cmd_kept = 1;
    } else if (kind == 3) {
        if (size < AIR_HEAD + 28 || !cmd_kept || !my_aid || !same(f + 12 + 10, my_parent, 6)) return;
    } else if (kind) return;
    LanEvent *e = event_new();
    if (!e) { static u32 n; if (logging && !(n++ % 100)) nds_log("wlan: event queue full"); return; }
    e->kind = (u8)(kind == 1 ? LAN_CMD : kind == 3 ? LAN_ACK : LAN_BEACON);
    e->sender = (u8)p->player;
    e->replied = (u8)replied;
    e->time = time;
    e->len = size;
    nds_copy(e->f, f, size);
    event_push();
}

/* ------------------------------------------------------------------ ENet: packets in */
static const u8 command_size[C_COUNT] = {0, 8, 48, 44, 8, 4, 6, 8, 24, 8, 12, 16, 24};

static Peer *connect_in(const u8 *c, u32 addr, u32 port) {
    if (!hosting) return 0;
    Peer *p = 0;
    for (int i = 0; i < PEERS; i++) {
        Peer *q = &L->peer[i];
        if (q->state != P_FREE && q->addr == addr && q->port == port) {
            if (q->connect_id == be32(c + 40)) return 0; /* the same request again: the answer is sent again on its own */
            lost(q, "connects anew");
        }
        if (q->state == P_FREE && !p) p = q;
    }
    if (!p) return 0;
    nds_zero(p, sizeof *p);
    p->state = P_ACCEPTING; p->player = -1;
    p->addr = addr; p->port = port;
    p->id = be16(c + 4) & 0xFFF;
    p->connect_id = be32(c + 40);
    p->out_session = (u8)((c[6] + 1) & 3);
    p->in_session = (u8)((c[7] + 1) & 3);
    p->heard = lan_ms();
    u8 v[44] = {C_VERIFY};
    w16(v + 4, (u32)(p - L->peer));
    v[6] = p->out_session; v[7] = p->in_session;
    u32 mtu = be32(c + 8);
    w32(v + 8, mtu < 576 ? 576 : mtu > 1392 ? 1392 : mtu);
    w32(v + 12, 65536);
    w32(v + 16, be32(c + 16) < 2 ? be32(c + 16) : 2);
    nds_copy(v + 28, c + 28, 16); /* the throttle settings and the connection's number, as they came */
    reliable(p, 0xFF, v, sizeof v, 0, 0);
    return p;
}

static void datagram(const u8 *d, u32 len, u32 addr, u32 port) {
    if (len < 4) return;
    u32 id = be16(d), at = id & 0x8000 ? 4 : 2, sent = be16(d + 2), session = id >> 12 & 3;
    int timed = id >> 15;
    if (id & 0x4000) return; /* compressed: melonDS does not */
    id &= 0xFFF;
    Peer *p = 0;
    if (id != 0xFFF) {
        if (id >= PEERS) return;
        p = &L->peer[id];
        if (p->state == P_FREE || p->addr != addr || p->port != port) return;
        if (p->state != P_CONNECTING && session != p->in_session) return;
        p->heard = lan_ms();
    }
    while (at + 4 <= len) {
        const u8 *c = d + at;
        u32 cmd = c[0] & 15, channel = c[1], seq = be16(c + 2);
        if (!cmd || cmd >= C_COUNT || at + command_size[cmd] > len) return;
        at += command_size[cmd];
        const u8 *data = d + at;
        u32 size = 0;
        if (cmd == C_RELIABLE) size = be16(c + 4);
        else if (cmd == C_UNRELIABLE || cmd == C_UNSEQUENCED) size = be16(c + 6);
        else if (cmd == C_FRAGMENT || cmd == C_UNRELIABLE_FRAGMENT) size = be16(c + 6);
        if (size > len - at) return;
        at += size;
        if (!p) {
            if (cmd != C_CONNECT) return;
            p = connect_in(c, addr, port);
            if (!p) return;
        }
        int k = channel == 0xFF ? 2 : channel < 2 ? (int)channel : -1, fresh = 1;
        if (k < 0) continue;
        if (c[0] & 0x80) {
            if (cmd == C_VERIFY && p->state == P_CONNECTING) {
                p->id = be16(c + 4) & 0xFFF;
                p->in_session = c[6]; p->out_session = c[7];
                for (int i = 0; i < QUEUED; i++) p->q[i].used = 0; /* our request is answered */
                p->state = P_UP;
            }
            /* reliable packets are taken in order; a later one is left without acknowledgement and comes again */
            u16 ahead = (u16)(seq - p->seq_in[k]);
            if (ahead > 1 && ahead < 0x8000) continue;
            fresh = ahead == 1;
            if (fresh) p->seq_in[k] = (u16)seq;
            if (timed) {
                u8 a[8] = {C_ACK, (u8)channel};
                w16(a + 2, seq); w16(a + 4, seq); w16(a + 6, sent);
                transmit(p, a, sizeof a);
            }
        }
        if (!fresh) continue;
        switch (cmd) {
        case C_ACK:
            for (int i = 0; i < QUEUED; i++) {
                Reliable *q = &p->q[i];
                if (!q->used || q->channel != channel || q->seq != be16(c + 4)) continue;
                q->used = 0;
                if (p->state == P_ACCEPTING && channel == 0xFF) peer_up(p);
            }
            break;
        case C_DISCONNECT: lost(p, "left"); return;
        case C_RELIABLE: if (channel == 0) session_in(p, data, size); else if (channel == 1 && p->player >= 0) frame_in(p, data, size); break;
        case C_UNRELIABLE: case C_UNSEQUENCED: if (channel == 1 && p->player >= 0) frame_in(p, data, size); break;
        }
        if (p->state == P_FREE) return;
    }
}

/* ------------------------------------------------------------------ the thread */
static void join(void) {
    Peer *p = &L->peer[0];
    nds_zero(p, sizeof *p);
    p->state = P_CONNECTING; p->player = -1;
    p->addr = join_addr; p->port = join_port;
    p->id = 0xFFF;
    p->heard = lan_ms();
    p->connect_id = (u32)os_time_now() * 2654435761u | 1;
    u8 c[48] = {C_CONNECT};
    w16(c + 4, 0);
    c[6] = c[7] = 0xFF;
    w32(c + 8, 1392); w32(c + 12, 65536); w32(c + 16, 2);
    w32(c + 28, 5000); w32(c + 32, 2); w32(c + 36, 2);
    w32(c + 40, p->connect_id);
    reliable(p, 0xFF, c, sizeof c, 0, 0);
}

static void peers_tick(u32 now) {
    for (int i = 0; i < PEERS; i++) {
        Peer *p = &L->peer[i];
        if (p->state == P_FREE) continue;
        if (now - p->heard > (p->state == P_UP ? SILENCE : 5000u)) {
            if (p->state == P_CONNECTING) peer_free(p);
            else lost(p, "no answer");
            continue;
        }
        for (int k = 0; k < QUEUED; k++) {
            Reliable *q = &p->q[k];
            if (!q->used || now - q->sent < 200u * (q->tries < 5 ? q->tries : 5)) continue;
            q->sent = now; q->tries++;
            transmit(p, q->d, q->len);
        }
        if (p->state == P_UP && now - p->pinged >= 500) {
            p->pinged = now;
            u8 c[4] = {C_PING};
            reliable(p, 0xFF, c, sizeof c, 0, 0);
        }
    }
}

/* The time for a frame that leaves now. A melonDS child runs only as far as the last acknowledgement allows and then stands
 * still until it hears its parent again. When the game here stood still (it loads: no polls, where a DS's ARM7 goes on), the
 * child did too: that time does not count for the radio's clock either, or the child is behind by all of it afterwards. */
static u64 radio_time(void) {
    static u64 last;
    u64 t = lan_us();
    if (L->cycle.asked && lan_ms() - cycle_from < 5000 && t > last + 40000 && t < last + 5000000) {
        u32 ms = ((u32)(t - last) - 17000u) / 1000u;
        slip += ms; count.slipped += ms;
        t -= ms * 1000u;
    }
    if (t > last) last = t;
    return t;
}

static void cycle_ack(u16 fail) {
    u8 a[AIR_HEAD + 32];
    nds_zero(a, sizeof a);
    u64 now = cycle_time + 1200u; /* the length of the cycle on the air, about */
    s32 ahead = (s32)cycle_next - 1200 - 128 - 2000; /* how far a child's clock may run before the next poll */
    if (fail || ahead < 0) ahead = 96;
    p32(a, (u32)ahead);
    a[8] = 0x14; a[9] = L->cmd[9]; p16(a + 10, 32);
    p16(a + 12, 0x0218);
    a[16] = 0x03; a[17] = 0x09; a[18] = 0xBF; a[21] = 0x03;
    nds_copy(a + 22, L->cmd + 12 + 10, 6);
    nds_copy(a + 28, L->cmd + 12 + 10, 6);
    p16(a + 12 + 22, le16(L->cmd + 12 + 22) + 0x10u);
    p16(a + 12 + 24, cycle_next / 10u);
    p16(a + 12 + 26, fail);
    frame_send(0, 3, a, sizeof a, now);
}

static void cycle_tick(u32 now) {
    if (cycle_state == CY_ASKED) {
        LanCycle *c = &L->cycle;
        BARRIER();
        for (int i = 0; i < 16; i++) c->len[i] = 0;
        cycle_got = 0; cycle_blank = 0; cycle_from = now;
        u64 t = radio_time();
        /* never back, whatever clock_follow did, and past the last cycle's air time: a late answer to it must not count for this one */
        cycle_time = t > cycle_time + 4000 || !cycle_time ? t : cycle_time + 4000;
        cycle_state = CY_WAIT;
        frame_send(0, 1, L->cmd, cmd_len, cycle_time);
    } else if (cycle_state == CY_WAIT) {
        u16 asked = L->cycle.asked;
        u32 players = 0;
        for (int i = 0; i < PEERS; i++) if (L->peer[i].state == P_UP && L->peer[i].player >= 0) players |= 1u << L->peer[i].player;
        if ((cycle_got & asked) != asked && (players & ~cycle_blank) && now - cycle_from < ANSWER_WAIT) return;
        L->cycle.missing = (u16)(asked & ~cycle_got);
        cycle_ack(L->cycle.missing);
        count.cycles++;
        if (L->cycle.missing) count.missed++;
        BARRIER();
        cycle_state = CY_DONE;
    }
}

static void counts_log(u32 now) {
    static u32 since, last;
    if (last && now - last > count.pause) count.pause = now - last;
    last = now;
    if (now - since < 10000) return;
    since = now;
    if (count.polls) nds_log("wlan: 10 s as a child: %u polls, %u answered with data, %u refused; longest pause %u ms", count.polls, count.data, count.refused, count.pause);
    if (count.cycles) nds_log("wlan: 10 s as the parent: %u polls, %u without an answer; clock held back %u ms; longest pause %u ms", count.cycles, count.missed, count.slipped, count.pause);
    nds_zero(&count, sizeof count);
}

static void lan_thread(void *arg) {
    u32 slow = 0, losses = os_net_losses();
    os_thread_set_high_priority(); /* it sleeps most of the time, and an answer must not wait for a busy thread of its core */
    for (;;) {
        u32 now = lan_ms();
        if (losses != os_net_losses()) { /* the Wi-Fi went away: everybody is gone, and the session starts again when it is back */
            losses = os_net_losses();
            for (int i = 0; i < PEERS; i++) if (L->peer[i].state != P_FREE) lost(&L->peer[i], "no network");
            if (sock != OS_NO_SOCKET) os_udp_close(sock);
            sock = OS_NO_SOCKET;
        }
        if (sock == OS_NO_SOCKET) {
            if (!sock_retry || now - sock_retry > 2000) {
                sock_retry = now | 1;
                sock = hosting ? os_udp_open_port(port_here) : os_udp_open();
                if (sock != OS_NO_SOCKET) nds_log(hosting ? "wlan: LAN host on port %u" : "wlan: looking for the LAN host", port_here);
            }
            os_sleep(50);
            continue;
        }
        if (!hosting && L->peer[0].state == P_FREE && (!slow || now - slow > 1000)) { slow = now | 1; join(); }
        u32 addr, port;
        int n, got = 0;
        while (got < 32 && (n = os_udp_recv(sock, L->packet, sizeof L->packet, &addr, &port)) >= 0) { got++; datagram(L->packet, (u32)n, addr, port); }
        if (power != power_told) {
            power_told = power;
            u8 c = power_told ? S_ON : S_OFF;
            session_all(&c, 1);
        }
        while (out_r != out_w) {
            BARRIER();
            frame_send(0, 0, L->out[out_r % SENDS].f, L->out[out_r % SENDS].len, radio_time());
            BARRIER();
            out_r++;
        }
        now = lan_ms();
        cycle_tick(now);
        peers_tick(now);
        if (logging) counts_log(now);
        os_sleep(power ? 1 : 10);
    }
}

/* ------------------------------------------------------------------ the game's side */
static const char *join_text;
int lan_address(const char *v, u32 *addr, u32 *port);
/* The session starts with the game's wireless, not with the program: on the 3DS the order in which the threads start
 * chooses their core and priority (os_3ds.c), and the ones of the sound and the input come first. */
static void session_start(void) {
    static int started;
    if (started) return;
    started = 1;
    if (join_text && !lan_address(join_text, &join_addr, &join_port)) { nds_log("wlan: no address for %s", join_text); return; }
    if (!os_thread_start(lan_thread, 0, 0x4000)) nds_log("wlan: no thread");
}
void lan_power(int on) {
    if (!L) return;
    power = on;
    if (on) session_start();
    if (!on) { my_aid = 0; lan_answer_back(); }
}
void lan_send(const u8 *f, u32 len) {
    if (!L || out_w - out_r >= SENDS || len > LAN_FRAME) return;
    nds_copy(L->out[out_w % SENDS].f, f, len);
    L->out[out_w % SENDS].len = len;
    BARRIER();
    out_w++;
}
void lan_child(u32 aid, const u8 *mac, const u8 *parent, u32 channel) {
    my_aid = 0;
    lan_answer_back();
    BARRIER();
    if (!aid) return;
    nds_copy(my_mac, mac, 6);
    nds_copy(my_parent, parent, 6);
    my_channel = channel;
    BARRIER();
    my_aid = aid;
}
int lan_answer(const u8 *f, u32 len) {
    if (!L || answer_state != A_EMPTY || len > LAN_FRAME) return 0;
    nds_copy(L->answer, f, len);
    answer_len = len;
    BARRIER();
    answer_state = A_READY;
    return 1;
}
int lan_answer_back(void) { return __sync_bool_compare_and_swap(&answer_state, A_READY, A_EMPTY); }
int lan_cycle(const u8 *f, u32 len, u16 children, u32 next) {
    if (!L || cycle_state != CY_IDLE || len > LAN_FRAME) return 0;
    nds_copy(L->cmd, f, len);
    cmd_len = len;
    L->cycle.asked = children;
    cycle_next = next;
    BARRIER();
    cycle_state = CY_ASKED;
    return 1;
}
LanCycle *lan_cycle_end(void) { if (!L || cycle_state != CY_DONE) return 0; BARRIER(); return &L->cycle; }
void lan_cycle_done(void) { BARRIER(); cycle_state = CY_IDLE; }

int lan_address(const char *v, u32 *addr, u32 *port) { /* ir.c too */
    char host[96];
    u32 n = 0;
    while (v[n] && v[n] != ':' && n < sizeof host - 1) { host[n] = v[n]; n++; }
    host[n] = 0;
    if (v[n] == ':') for (*port = 0, n++; v[n] >= '0' && v[n] <= '9'; n++) *port = *port * 10 + (u32)(v[n] - '0');
    *addr = os_resolve(host);
    return *addr != 0;
}

void lan_init(void) {
    const char *v = 0;
    if (L) return;
    logging = nds_arg("--wlan-log", 0);
    if (nds_arg("--wlan-name", &v) && v && *v) own_name = v;
    v = 0;
    if (nds_arg("--wlan-join", &v) && v && *v) join_text = v;
    else if (nds_arg("--wlan-host", &v)) {
        hosting = 1;
        if (v && *v >= '0' && *v <= '9') for (port_here = 0; *v >= '0' && *v <= '9'; v++) port_here = port_here * 10 + (u32)(*v - '0');
    } else return;
    Lan *l = os_mem_alloc(0, sizeof *l);
    if (!l) { nds_log("wlan: not enough memory"); return; }
    nds_zero(l, sizeof *l);
    L = l;
    for (int i = 0; i < PEERS; i++) L->peer[i].player = -1;
    if (hosting) own_entry(L->players[0], 0, PL_HOST);
    lan_us();
}
