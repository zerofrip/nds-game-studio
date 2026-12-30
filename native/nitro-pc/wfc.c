/* Nintendo Wi-Fi Connection (infrastructure mode) for the games whose WM functions are named wfc_wm_* in
 * patches.json (Pokemon Black 2).
 *
 * The game's own WCM, IP stack (CPS), SSL and DWC run unchanged; this file plays the part of the wireless hardware.
 * A scan finds one virtual access point (an open network that answers to the SSID the game looks for); after the
 * association the game's data frames (DCF) reach a small NAT here: ARP, DHCP and DNS are answered, ICMP echo too, and
 * each TCP connection is carried over a socket of the platform (os_tcp_*), so the 3DS's own Wi-Fi (WPA2 or not) is
 * used. Other UDP is not carried yet.
 *
 * --wfc-host <name>=<host>[:<port>] (repeatable): connect to <host> when the game asks for <name> (to <port> instead of
 * the game's own, for a test server); "*.example.com" matches the sub-domains. Without it the game's own host names
 * are used. --wfc-log: log the traffic.
 * See native/WIFI.md. */
#include "nitro.h"

typedef u64 (*Fn)();

enum { E_SUCCESS = 0, E_OPERATING = 2 };
enum { ST_READY = 0, ST_STOP = 1, ST_IDLE = 2, ST_SCAN = 5, ST_CHILD = 8, ST_DCF_CHILD = 11 };
enum { API_RESET = 1, API_ENABLE = 3, API_DISABLE = 4, API_POWER_ON = 5, API_POWER_OFF = 6, API_END_SCAN = 11,
       API_START_CONNECT = 12, API_DISCONNECT = 13, API_START_DCF = 17, API_SET_DCF_DATA = 18, API_END_DCF = 19,
       API_SET_BEACON_IND = 25, API_SET_LIFETIME = 29, API_START_SCAN_EX = 38, API_SET_WEPKEY_EX = 39 };
enum { SC_PARENT_NOT_FOUND = 4, SC_PARENT_FOUND = 5, SC_CONNECT_START = 6, SC_CONNECTED = 7, SC_DCF_START = 14,
       SC_DCF_IND = 15, SC_DISCONNECTED_FROM_MYSELF = 26 };

#define BSS_BYTES 0x40
#define FRAME_MAX 1536
#define RX_FRAMES 16
#define CB_QUEUE 32
#define MAX_CONN 6
#define OUT_SIZE 4096 /* small: Pokemon Black 2's heap on the 3DS has little room left for its network threads' stacks */
#define MAX_NAMES 32
#define MAX_HOSTS 16

/* the virtual network: gateway (also DNS), the DS, and one made-up address per host name the game resolves */
#define IP_GW 0x0A004D01u   /* 10.0.77.1 */
#define IP_DS 0x0A004D0Au   /* 10.0.77.10 */
#define IP_MASK 0xFFFFFF00u
#define IP_NAMES 0x0A004E00u /* 10.0.78.n: names[n - 1] */

static const u8 ap_mac[6] = {0x02, 0x4E, 0x32, 0x43, 0x00, 0x01};
static const u8 snap[6] = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00};

static int active, logging;
static u32 status;          /* DS address of the WM status block (the game's WM buffer): u16 state first */
static u32 connect_cb, dcf_cb, dcf_buf, dcf_size;
static int connected;
static u8 ds_mac[6];

/* ------------------------------------------------------------------ small helpers */
static u32 str_len(const char *s) { u32 n = 0; while (s[n]) n++; return n; }
static int same_text(const char *a, const char *b, u32 n) {
    for (u32 i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return 1;
}
static u16 be16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static void put16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void put32(u8 *p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static void set_state(u16 s) { if (status) *(u16 *)DS(status) = s; }

static u32 sum16(const u8 *p, u32 n, u32 s) {
    for (u32 i = 0; i + 1 < n; i += 2) s += (u32)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (u32)p[n - 1] << 8;
    return s;
}
static u16 fold(u32 s) { while (s >> 16) s = (s & 0xFFFF) + (s >> 16); return (u16)~s; }

/* ------------------------------------------------------------------ host names (--wfc-host) */
typedef struct { char name[96]; u32 name_len; char host[96]; } Host;
static Host hosts[MAX_HOSTS];
static u32 host_count;
static char names[MAX_NAMES][96];
static u32 name_count;

static void read_hosts(void) {
    const char *argv[32];
    int argc = os_get_args(argv, 32);
    for (int i = 1; i + 1 < argc; i++) {
        const char *a = argv[i];
        if (str_len(a) != 10 || !same_text(a, "--wfc-host", 10)) continue;
        const char *v = argv[i + 1], *eq = v;
        while (*eq && *eq != '=') eq++;
        u32 n = (u32)(eq - v), m = *eq ? str_len(eq + 1) : 0;
        if (!*eq || !n || !m || n >= sizeof hosts[0].name || m >= sizeof hosts[0].host || host_count >= MAX_HOSTS) continue;
        Host *h = &hosts[host_count++];
        nds_copy(h->name, v, n); h->name[n] = 0; h->name_len = n;
        nds_copy(h->host, eq + 1, m); h->host[m] = 0;
    }
}

/* the host to connect to for a name the game resolved */
static const char *host_for(const char *name) {
    u32 n = str_len(name);
    for (u32 i = 0; i < host_count; i++) {
        const Host *h = &hosts[i];
        if (h->name[0] == '*' && h->name[1] == '.') {
            u32 k = h->name_len - 1; /* ".suffix" */
            if (n > k && same_text(name + n - k, h->name + 1, k)) return h->host;
        } else if (n == h->name_len && same_text(name, h->name, n)) return h->host;
    }
    return name;
}

static u32 ip_for_name(const char *name, u32 n) {
    for (u32 i = 0; i < name_count; i++)
        if (str_len(names[i]) == n && same_text(names[i], name, n)) return IP_NAMES + i + 1;
    if (name_count >= MAX_NAMES || n >= sizeof names[0]) return 0;
    nds_copy(names[name_count], name, n);
    names[name_count][n] = 0;
    name_count++;
    return IP_NAMES + name_count;
}

static const char *name_for_ip(u32 ip) {
    u32 k = ip - IP_NAMES;
    return (ip & IP_MASK) == IP_NAMES && k >= 1 && k <= name_count ? names[k - 1] : 0;
}

/* ------------------------------------------------------------------ callbacks to the game: later, from the interrupt, as on the console */
typedef struct { u32 cb, due; u16 d[0x40]; } Post; /* due: first image it may be delivered at */
static Post posts[CB_QUEUE];
static u32 post_r, post_w;

static u16 *post(u32 cb, u16 api) {
    static u16 discard[0x40];
    if (!cb || post_w - post_r >= CB_QUEUE) return discard;
    Post *p = &posts[post_w++ % CB_QUEUE];
    p->cb = cb;
    p->due = nds_frame;
    nds_zero(p->d, sizeof p->d);
    p->d[0] = api;
    p->d[1] = E_SUCCESS;
    return p->d;
}

/* a scan answers after a few images, as a real one (a channel takes tens of milliseconds): answered at once, the game
 * starts the next scan from the callback at every interrupt and the main thread no longer gets the processor */
#define SCAN_IMAGES 4
static void delay_last(u32 images) { posts[(post_w - 1) % CB_QUEUE].due = nds_frame + images; }

static void call_game(u32 cb, const u16 *src, u32 size) {
    /* the game reads the message at a DS address: it goes through the stack, which is in the DS memory */
    u16 data[0x40] __attribute__((aligned(4)));
    nds_copy(data, src, size);
    ((Fn)nds_call_target(cb))(HOST2DS(data), 0, 0, 0);
}

/* ------------------------------------------------------------------ frames to the game (DCF indications) */
typedef struct { u32 len; u8 body[FRAME_MAX]; } Frame;
static Frame rx[RX_FRAMES];
static u32 rx_r, rx_w;

static u32 rx_free(void) { return RX_FRAMES - (rx_w - rx_r); }

/* an IPv4 packet from (src) to the DS: LLC/SNAP + IP header + payload */
static void ip_out(u8 proto, u32 src, const u8 *payload, u32 len, u32 dst) {
    if (!rx_free() || 8 + 20 + len > FRAME_MAX) return;
    Frame *f = &rx[rx_w % RX_FRAMES];
    u8 *b = f->body;
    static u16 ident;
    nds_copy(b, snap, 6);
    b[6] = 0x08; b[7] = 0x00;
    u8 *ip = b + 8;
    nds_zero(ip, 20);
    ip[0] = 0x45;
    put16(ip + 2, 20 + len);
    put16(ip + 4, ident++);
    ip[8] = 64;
    ip[9] = proto;
    put32(ip + 12, src);
    put32(ip + 16, dst);
    put16(ip + 10, fold(sum16(ip, 20, 0)));
    nds_copy(ip + 20, payload, len);
    f->len = 8 + 20 + len;
    rx_w++;
}

static void udp_out(u32 src, u16 sport, u32 dst, u16 dport, const u8 *data, u32 len) {
    u8 seg[FRAME_MAX];
    if (8 + len > sizeof seg - 28) return;
    put16(seg, sport); put16(seg + 2, dport); put16(seg + 4, 8 + len); put16(seg + 6, 0);
    nds_copy(seg + 8, data, len);
    u8 ph[12];
    put32(ph, src); put32(ph + 4, dst); ph[8] = 0; ph[9] = 17; put16(ph + 10, 8 + len);
    u16 c = fold(sum16(seg, 8 + len, sum16(ph, 12, 0)));
    put16(seg + 6, c ? c : 0xFFFF);
    ip_out(17, src, seg, 8 + len, dst);
}

/* ------------------------------------------------------------------ ARP, DHCP, DNS, ICMP */
static void arp_in(const u8 *a, u32 len) {
    if (len < 28 || be16(a + 6) != 1) return; /* requests only */
    u32 target = be32(a + 24);
    if (target == IP_DS || target == be32(a + 14)) return; /* the DS checking its own address: nobody else has it */
    if (!rx_free()) return;
    Frame *f = &rx[rx_w % RX_FRAMES];
    u8 *b = f->body;
    nds_copy(b, snap, 6);
    b[6] = 0x08; b[7] = 0x06;
    u8 *r = b + 8;
    put16(r, 1); put16(r + 2, 0x0800); r[4] = 6; r[5] = 4; put16(r + 6, 2);
    nds_copy(r + 8, ap_mac, 6); put32(r + 14, target);
    nds_copy(r + 18, a + 8, 6); nds_copy(r + 24, a + 14, 4);
    f->len = 8 + 28;
    rx_w++;
}

static void dhcp_in(const u8 *d, u32 len) {
    if (len < 240 || d[0] != 1 || be32(d + 236) != 0x63825363u) return;
    u32 type = 0;
    for (u32 i = 240; i + 1 < len && d[i] != 255;) {
        if (d[i] == 0) { i++; continue; }
        if (d[i] == 53 && i + 2 < len) type = d[i + 2];
        i += 2u + d[i + 1];
    }
    u32 reply = type == 1 ? 2 : type == 3 ? 5 : 0; /* discover -> offer, request -> ack */
    if (!reply) return;
    u8 o[300];
    nds_zero(o, sizeof o);
    o[0] = 2; o[1] = 1; o[2] = 6;
    nds_copy(o + 4, d + 4, 4);    /* xid */
    nds_copy(o + 10, d + 10, 2);  /* flags */
    put32(o + 16, IP_DS);
    put32(o + 20, IP_GW);
    nds_copy(o + 28, d + 28, 16); /* chaddr */
    put32(o + 236, 0x63825363u);
    u8 *p = o + 240;
    *p++ = 53; *p++ = 1; *p++ = (u8)reply;
    *p++ = 54; *p++ = 4; put32(p, IP_GW); p += 4;
    *p++ = 51; *p++ = 4; put32(p, 86400); p += 4;
    *p++ = 1; *p++ = 4; put32(p, IP_MASK); p += 4;
    *p++ = 3; *p++ = 4; put32(p, IP_GW); p += 4;
    *p++ = 6; *p++ = 4; put32(p, IP_GW); p += 4;
    *p++ = 255;
    udp_out(IP_GW, 67, 0xFFFFFFFFu, 68, o, (u32)(p - o));
    if (logging) nds_log("wfc: dhcp %s", reply == 2 ? "offer" : "ack");
}

static void dns_in(const u8 *q, u32 len, u16 sport) {
    if (len < 17 || (q[2] & 0x80) || be16(q + 4) != 1) return;
    char name[96];
    u32 n = 0, i = 12;
    while (i < len && q[i]) {
        u32 l = q[i++];
        if (l > 63 || i + l > len || n + l + 1 >= sizeof name) return;
        if (n) name[n++] = '.';
        nds_copy(name + n, q + i, l);
        n += l;
        i += l;
    }
    if (i + 5 > len) return;
    u32 qend = i + 5;
    u16 qtype = be16(q + i + 1), qclass = be16(q + i + 3);
    name[n] = 0;
    u8 r[FRAME_MAX];
    if (qend + 16 > sizeof r - 64) return;
    nds_copy(r, q, qend);
    u32 ip = qtype == 1 && qclass == 1 ? ip_for_name(name, n) : 0;
    r[2] = 0x81; r[3] = ip || qtype != 1 ? 0x80 : 0x82; /* answer; recursion available; no such name when full */
    put16(r + 6, ip ? 1 : 0); put16(r + 8, 0); put16(r + 10, 0);
    u32 m = qend;
    if (ip) {
        put16(r + m, 0xC00C); put16(r + m + 2, 1); put16(r + m + 4, 1); put32(r + m + 6, 60); put16(r + m + 10, 4);
        put32(r + m + 12, ip);
        m += 16;
    }
    udp_out(IP_GW, 53, IP_DS, sport, r, m);
    if (logging) nds_log("wfc: dns %s -> %s (10.0.78.%u)", name, host_for(name), ip ? ip & 0xFF : 0);
}

static void icmp_in(const u8 *ip, const u8 *m, u32 len) {
    if (len < 8 || m[0] != 8) return;
    u8 r[FRAME_MAX];
    if (len > sizeof r - 64) return;
    nds_copy(r, m, len);
    r[0] = 0; r[2] = r[3] = 0;
    put16(r + 2, fold(sum16(r, len, 0)));
    ip_out(1, be32(ip + 16), r, len, IP_DS);
}

/* ------------------------------------------------------------------ TCP: each connection of the game is carried over a socket */
enum { TC_FREE = 0, TC_SYN_RCVD, TC_OPEN };
enum { F_FIN = 1, F_SYN = 2, F_RST = 4, F_PSH = 8, F_ACK = 16 };
typedef struct {
    int state;
    u32 sock, rip;
    u16 rport, lport;
    u32 iss, snd_una, snd_nxt, rcv_nxt;
    u32 wnd, mss;
    u32 out_len;
    int remote_eof, fin_sent, game_fin;
    u32 last_tx;
    u8 out[OUT_SIZE]; /* bytes from the server; out[0] is the one at snd_una (last: the rest is zeroed alone) */
} Conn;
static Conn conns[MAX_CONN];

static void tcp_send(u32 rip, u16 rport, u16 lport, u32 seq, u32 ack, u8 flags, const u8 *data, u32 len, int mss_opt) {
    u8 seg[FRAME_MAX];
    u32 h = mss_opt ? 24 : 20;
    if (h + len > sizeof seg - 28) return;
    nds_zero(seg, h);
    put16(seg, rport); put16(seg + 2, lport);
    put32(seg + 4, seq); put32(seg + 8, ack);
    seg[12] = (u8)((h / 4) << 4);
    seg[13] = flags;
    put16(seg + 14, 16384);
    if (mss_opt) { seg[20] = 2; seg[21] = 4; put16(seg + 22, 1400); }
    if (len) nds_copy(seg + h, data, len);
    u8 ph[12];
    put32(ph, rip); put32(ph + 4, IP_DS); ph[8] = 0; ph[9] = 6; put16(ph + 10, h + len);
    put16(seg + 16, fold(sum16(seg, h + len, sum16(ph, 12, 0))));
    ip_out(6, rip, seg, h + len, IP_DS);
}

static void conn_out(Conn *c, u8 flags, const u8 *data, u32 len, u32 seq) {
    tcp_send(c->rip, c->rport, c->lport, seq, c->rcv_nxt, flags, data, len, 0);
    c->last_tx = nds_frame;
}

static void conn_free(Conn *c) {
    if (c->sock != OS_NO_SOCKET) os_tcp_close(c->sock);
    c->sock = OS_NO_SOCKET;
    c->state = TC_FREE;
}

static void tcp_in(const u8 *ip, const u8 *t, u32 len) {
    if (len < 20) return;
    u32 rip = be32(ip + 16), seq = be32(t + 4), ack = be32(t + 8);
    u16 lport = be16(t), rport = be16(t + 2);
    u32 h = (u32)(t[12] >> 4) * 4;
    u8 flags = t[13];
    if (h < 20 || h > len) return;
    const u8 *data = t + h;
    u32 dlen = len - h;
    Conn *c = 0;
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].state != TC_FREE && conns[i].lport == lport && conns[i].rip == rip && conns[i].rport == rport) c = &conns[i];
    if (flags & F_RST) { if (c) conn_free(c); return; }
    if ((flags & F_SYN) && !(flags & F_ACK)) {
        if (!c) {
            for (int i = 0; i < MAX_CONN && !c; i++) if (conns[i].state == TC_FREE) c = &conns[i];
            const char *name = name_for_ip(rip), *to = name ? host_for(name) : "?";
            char host[96];
            u32 n = 0, port = rport;
            while (to[n] && to[n] != ':' && n < sizeof host - 1) { host[n] = to[n]; n++; }
            host[n] = 0;
            if (to[n] == ':') for (port = 0, n++; to[n] >= '0' && to[n] <= '9'; n++) port = port * 10 + (u32)(to[n] - '0');
            u32 s = c && name ? os_tcp_connect(host, port) : OS_NO_SOCKET;
            if (logging) nds_log("wfc: tcp %s:%u %s", host, port, s == OS_NO_SOCKET ? "refused" : "connecting");
            if (s == OS_NO_SOCKET) { tcp_send(rip, rport, lport, 0, seq + 1, F_RST | F_ACK, 0, 0, 0); return; }
            nds_zero(c, sizeof *c - sizeof c->out);
            c->sock = s; c->rip = rip; c->rport = rport; c->lport = lport;
            c->iss = 0x10000u + nds_frame * 0x101u;
            c->rcv_nxt = seq + 1;
            c->mss = 536;
            for (u32 i = 20; i + 1 < h;) { /* the game's MSS */
                if (t[i] == 0) break;
                if (t[i] == 1) { i++; continue; }
                if (t[i] == 2 && i + 3 < h) c->mss = be16(t + i + 2);
                if (t[i + 1] < 2) break;
                i += t[i + 1];
            }
            if (c->mss > 1400) c->mss = 1400;
            c->state = TC_SYN_RCVD;
        }
        c->snd_una = c->iss;
        c->snd_nxt = c->iss + 1;
        c->wnd = be16(t + 14);
        tcp_send(rip, rport, lport, c->iss, c->rcv_nxt, F_SYN | F_ACK, 0, 0, 1);
        c->last_tx = nds_frame;
        return;
    }
    if (!c) { if (!(flags & F_RST)) tcp_send(rip, rport, lport, ack, seq + dlen + ((flags & (F_SYN | F_FIN)) ? 1 : 0), F_RST | F_ACK, 0, 0, 0); return; }
    if (flags & F_ACK) {
        if (c->state == TC_SYN_RCVD && ack == c->iss + 1) {
            c->state = TC_OPEN;
            c->snd_una = c->snd_nxt = ack;
        } else if (c->state == TC_OPEN && (s32)(ack - c->snd_una) > 0 && (s32)(ack - c->snd_nxt) <= 0) {
            u32 n = ack - c->snd_una;
            if (c->fin_sent && ack == c->snd_nxt) n--; /* our FIN took one number */
            if (n > c->out_len) n = c->out_len;
            for (u32 i = n; i < c->out_len; i++) c->out[i - n] = c->out[i];
            c->out_len -= n;
            c->snd_una = ack;
            c->last_tx = nds_frame;
        }
        c->wnd = be16(t + 14);
    }
    if (c->state != TC_OPEN) return;
    int reply = 0;
    if (dlen) {
        if (seq == c->rcv_nxt) {
            int k = os_tcp_send(c->sock, data, dlen);
            if (k < 0) { tcp_send(rip, rport, lport, c->snd_nxt, c->rcv_nxt, F_RST | F_ACK, 0, 0, 0); conn_free(c); return; }
            c->rcv_nxt += (u32)k; /* what the socket did not take comes again from the game */
        }
        reply = 1;
    }
    if ((flags & F_FIN) && seq + dlen == c->rcv_nxt && !c->game_fin) {
        c->rcv_nxt++;
        c->game_fin = 1;
        reply = 1;
    }
    if (reply) tcp_send(rip, rport, lport, c->snd_nxt, c->rcv_nxt, F_ACK, 0, 0, 0);
}

static void tcp_poll(void) {
    for (int i = 0; i < MAX_CONN; i++) {
        Conn *c = &conns[i];
        if (c->state == TC_SYN_RCVD && nds_frame - c->last_tx > 60) {
            tcp_send(c->rip, c->rport, c->lport, c->iss, c->rcv_nxt, F_SYN | F_ACK, 0, 0, 1);
            c->last_tx = nds_frame;
        }
        if (c->state != TC_OPEN) continue;
        if (!c->remote_eof && c->out_len < OUT_SIZE) {
            int r = os_tcp_recv(c->sock, c->out + c->out_len, OUT_SIZE - c->out_len);
            if (r > 0) c->out_len += (u32)r;
            else if (r == 0) c->remote_eof = 1;
        }
        /* go back to the oldest byte when the game has not answered for a second */
        if (c->snd_nxt != c->snd_una && nds_frame - c->last_tx > 60) {
            c->snd_nxt = c->snd_una;
            c->fin_sent = 0;
        }
        u32 sent = c->snd_nxt - c->snd_una;
        if (c->fin_sent) sent--;
        while (sent < c->out_len && sent < c->wnd && rx_free() > 2) {
            u32 n = c->out_len - sent;
            if (n > c->mss) n = c->mss;
            if (n > c->wnd - sent) n = c->wnd - sent;
            conn_out(c, F_ACK | F_PSH, c->out + sent, n, c->snd_una + sent);
            sent += n;
            c->snd_nxt = c->snd_una + sent;
        }
        if (c->remote_eof && !c->fin_sent && sent == c->out_len && rx_free()) {
            conn_out(c, F_FIN | F_ACK, 0, 0, c->snd_nxt);
            c->snd_nxt++;
            c->fin_sent = 1;
        }
        if (c->fin_sent && c->game_fin && c->snd_una == c->snd_nxt) conn_free(c);
    }
}

static void nat_reset(void) {
    for (int i = 0; i < MAX_CONN; i++) if (conns[i].state != TC_FREE) conn_free(&conns[i]);
    rx_r = rx_w = 0;
}

/* a frame body from the game: LLC/SNAP, then ARP or IPv4 */
static void nat_in(const u8 *b, u32 len) {
    if (len < 8 || b[0] != 0xAA || b[1] != 0xAA || b[2] != 0x03) return;
    u16 type = be16(b + 6);
    const u8 *p = b + 8;
    len -= 8;
    if (type == 0x0806) { arp_in(p, len); return; }
    if (type != 0x0800 || len < 20 || (p[0] >> 4) != 4) return;
    u32 hl = (u32)(p[0] & 15) * 4, tl = be16(p + 2);
    if (hl < 20 || tl > len || tl < hl) return;
    const u8 *q = p + hl;
    u32 ql = tl - hl, dst = be32(p + 16);
    if (p[9] == 6) tcp_in(p, q, ql);
    else if (p[9] == 1 && dst == IP_GW) icmp_in(p, q, ql);
    else if (p[9] == 17 && ql >= 8) {
        u16 sport = be16(q), dport = be16(q + 2);
        if (dport == 67) dhcp_in(q + 8, ql - 8);
        else if (dport == 53 && dst == IP_GW) dns_in(q + 8, ql - 8, sport);
        else if (logging) nds_log("wfc: udp to port %u not carried", dport);
    }
}



/* ------------------------------------------------------------------ interrupt: callbacks, then frames */
void wfc_irq(void) {
    if (!active) return;
    static u32 polled = 0xFFFFFFFFu;
    if (connected && polled != nds_frame) { polled = nds_frame; tcp_poll(); }
    if (post_r == post_w && (rx_r == rx_w || !dcf_cb)) return;
    /* the game's callbacks run on the interrupt's own stack, as the interrupt handler (io.c): the interrupted
     * function may be using the stack below nds_sp */
    u32 saved_sp = nds_sp, saved_lr = nds_lr;
    nds_sp = nds_dtcm_base() + 0x3F80u;
    u32 end = post_w;
    while (post_r != end && (s32)(nds_frame - posts[post_r % CB_QUEUE].due) >= 0) {
        Post *p = &posts[post_r % CB_QUEUE];
        post_r++;
        call_game(p->cb, p->d, sizeof p->d);
    }
    for (int k = 0; k < 4 && rx_r != rx_w && dcf_cb && dcf_buf; k++) {
        Frame *f = &rx[rx_r % RX_FRAMES];
        rx_r++;
        if (0x2C + f->len > dcf_size) continue;
        u8 *r = DS(dcf_buf);
        nds_zero(r, 0x2C);
        *(u16 *)(r + 6) = (u16)f->len;
        r[0xF] = 0x30;                        /* signal strength */
        r[0x14] = 0x08; r[0x15] = 0x02;       /* 802.11 data frame from the access point */
        nds_copy(r + 0x18, ds_mac, 6);
        nds_copy(r + 0x1E, ap_mac, 6);
        nds_copy(r + 0x24, ap_mac, 6);
        nds_copy(r + 0x2C, f->body, f->len);
        u16 d[0x40] __attribute__((aligned(4)));
        nds_zero(d, sizeof d);
        d[0] = API_START_DCF;
        d[2] = SC_DCF_IND;
        *(u32 *)(d + 4) = dcf_buf;
        call_game(dcf_cb, d, sizeof d);
    }
    nds_sp = saved_sp;
    nds_lr = saved_lr;
}

/* ------------------------------------------------------------------ the WM functions (TwlSDK layouts, as read in Pokemon Black 2) */
u32 wfc_wm_init(u32 buf, u32 dma) {
    if (!active) {
        active = 1;
        logging = nds_arg("--wfc-log", 0);
        read_hosts();
    }
    status = buf;
    set_state(ST_READY);
    nds_copy(ds_mac, DS(0x2FFFCF4), 6);
    if (!(ds_mac[0] | ds_mac[1] | ds_mac[2] | ds_mac[3] | ds_mac[4] | ds_mac[5])) {
        static const u8 own[6] = {0x00, 0x09, 0xBF, 0x4E, 0x32, 0x43};
        nds_copy(ds_mac, own, 6);
        nds_copy(DS(0x2FFFCF4), own, 6);
    }
    if (logging) nds_log("wfc: init, %u host names redirected", host_count);
    return E_SUCCESS;
}

u32 wfc_wm_finish(void) { if (logging) nds_log("wfc: finish image %u", nds_frame); set_state(ST_READY); status = 0; return E_SUCCESS; }
u32 wfc_wm_status(void) { if (logging) nds_log("wfc: status image %u", nds_frame); return status; }
u32 wfc_wm_set_ind_callback(u32 cb) { if (logging) nds_log("wfc: set_ind_callback(%x) image %u", cb, nds_frame); return E_SUCCESS; }
u32 wfc_wm_allowed_channel(void) { return 0x1FFF; } /* channels 1 to 13 (channel n at bit n - 1) */

u32 wfc_wm_enable(u32 cb) { if (logging) nds_log("wfc: enable(%x) image %u", cb, nds_frame); set_state(ST_STOP); post(cb, API_ENABLE); return E_OPERATING; }
u32 wfc_wm_disable(u32 cb) { if (logging) nds_log("wfc: disable(%x) image %u", cb, nds_frame); set_state(ST_READY); post(cb, API_DISABLE); return E_OPERATING; }
u32 wfc_wm_power_on(u32 cb) { if (logging) nds_log("wfc: power_on(%x) image %u", cb, nds_frame); set_state(ST_IDLE); post(cb, API_POWER_ON); return E_OPERATING; }
u32 wfc_wm_power_off(u32 cb) { if (logging) nds_log("wfc: power_off(%x) image %u", cb, nds_frame); set_state(ST_STOP); post(cb, API_POWER_OFF); return E_OPERATING; }

u32 wfc_wm_reset(u32 cb) {
    if (logging) nds_log("wfc: reset(%x) image %u", cb, nds_frame);
    nat_reset();
    connected = 0;
    dcf_cb = 0;
    set_state(ST_IDLE);
    post(cb, API_RESET);
    return E_OPERATING;
}

/* one access point, on the channel scanned (the first of the list), answering to the SSID (and BSSID) the game asks for */
u32 wfc_wm_start_scan_ex(u32 cb, u32 param) {
    static u32 scans;
    int log_scan = logging && !(scans++ % 60); /* one scan in 60 in the log: the game scans without pause */
    if (log_scan) nds_log("wfc: start_scan_ex(%x) image %u, scan %u", cb, nds_frame, scans);
    const u8 *p = DS(param);
    u32 buf = *(const u32 *)p, size = *(const u16 *)(p + 4), channels = *(const u16 *)(p + 6);
    u32 ssid_len = *(const u16 *)(p + 0x12);
    set_state(ST_SCAN);
    u32 queued = post_w;
    u16 *d = post(cb, API_START_SCAN_EX);
    if (post_w != queued) delay_last(SCAN_IMAGES);
    d[5] = (u16)channels;
    if (log_scan) nds_log("wfc: scan, channels %x, buffer %x (%u bytes), ssid length %u", channels, buf, size, ssid_len);
    u32 channel = 1; /* channel n at bit n - 1 */
    while (channel < 16 && !(channels & (1u << (channel - 1)))) channel++;
    if (channel > 14 || !buf || size < BSS_BYTES) {
        d[4] = SC_PARENT_NOT_FOUND;
        return E_OPERATING;
    }
    u8 *b = DS(buf);
    nds_zero(b, BSS_BYTES);
    *(u16 *)b = BSS_BYTES / 2;
    *(u16 *)(b + 2) = 0x30;
    int any = 1;
    for (int i = 0; i < 6; i++) if (p[0xA + i] != 0xFF) any = 0;
    nds_copy(b + 4, any ? ap_mac : p + 0xA, 6);
    static const char own_ssid[] = "NDS-WFC";
    if (ssid_len > 32) ssid_len = 32;
    if (ssid_len) nds_copy(b + 0xC, p + 0x14, ssid_len);
    else nds_copy(b + 0xC, own_ssid, ssid_len = sizeof own_ssid - 1);
    *(u16 *)(b + 0xA) = (u16)ssid_len;
    *(u16 *)(b + 0x2C) = 0x0001;              /* capability: access point, no privacy */
    *(u16 *)(b + 0x2E) = 0x0003;              /* rates: basic 1 and 2 Mbit/s */
    *(u16 *)(b + 0x30) = 0x0003;
    *(u16 *)(b + 0x32) = 100;                 /* beacon period */
    *(u16 *)(b + 0x34) = 1;                   /* DTIM period */
    *(u16 *)(b + 0x36) = (u16)channel;
    d[4] = SC_PARENT_FOUND;
    d[7] = 1;
    *(u32 *)((u8 *)d + 0x10) = buf;
    d[0x50 / 2] = 3;                          /* link level */
    if (log_scan) nds_log("wfc: access point found");
    return E_OPERATING;
}

u32 wfc_wm_end_scan(u32 cb) { if (logging) nds_log("wfc: end_scan(%x) image %u", cb, nds_frame); set_state(ST_IDLE); post(cb, API_END_SCAN); return E_OPERATING; }

u32 wfc_wm_start_connect_ex(u32 cb, u32 bss, u32 ssid, u32 power_save, u32 auth) {
    if (logging) nds_log("wfc: start_connect_ex(%x) image %u", cb, nds_frame);
    connect_cb = cb;
    post(cb, API_START_CONNECT)[4] = SC_CONNECT_START;
    u16 *d = post(cb, API_START_CONNECT);
    d[4] = SC_CONNECTED;
    d[5] = 1; /* aid */
    nds_copy((u8 *)d + 0xE, ap_mac, 6);
    connected = 1;
    set_state(ST_CHILD);
    if (logging) nds_log("wfc: associated");
    return E_OPERATING;
}

u32 wfc_wm_disconnect(u32 cb, u32 aid) {
    if (logging) nds_log("wfc: disconnect(%x) image %u", cb, nds_frame);
    nat_reset();
    dcf_cb = 0;
    if (connected) post(connect_cb, API_START_CONNECT)[4] = SC_DISCONNECTED_FROM_MYSELF;
    connected = 0;
    set_state(ST_IDLE);
    post(cb, API_DISCONNECT);
    return E_OPERATING;
}

u32 wfc_wm_start_dcf(u32 cb, u32 buf, u32 size) {
    if (logging) nds_log("wfc: start_dcf(%x) image %u", cb, nds_frame);
    dcf_cb = cb;
    dcf_buf = buf;
    dcf_size = size;
    set_state(ST_DCF_CHILD);
    post(cb, API_START_DCF)[2] = SC_DCF_START; /* the DCF callback has its state at +4 */
    return E_OPERATING;
}

u32 wfc_wm_set_dcf_data(u32 cb, u32 dst, u32 data, u32 size) {
    if (logging) nds_log("wfc: set_dcf_data(%x) image %u", cb, nds_frame);
    if (size <= FRAME_MAX) nat_in(DS(data), size);
    post(cb, API_SET_DCF_DATA);
    return E_OPERATING;
}

u32 wfc_wm_end_dcf(u32 cb) {
    if (logging) nds_log("wfc: end_dcf(%x) image %u", cb, nds_frame);
    dcf_cb = 0;
    set_state(ST_CHILD);
    post(cb, API_END_DCF);
    return E_OPERATING;
}

u32 wfc_wm_set_wep_key_ex(u32 cb) { if (logging) nds_log("wfc: set_wep_key_ex(%x) image %u", cb, nds_frame); post(cb, API_SET_WEPKEY_EX); return E_OPERATING; }
u32 wfc_wm_set_beacon_ind(u32 cb) { if (logging) nds_log("wfc: set_beacon_ind(%x) image %u", cb, nds_frame); post(cb, API_SET_BEACON_IND); return E_OPERATING; }
u32 wfc_wm_set_lifetime(u32 cb) { if (logging) nds_log("wfc: set_lifetime(%x) image %u", cb, nds_frame); post(cb, API_SET_LIFETIME); return E_OPERATING; }

/* WM_Initialize (and the listening variant): init, enable and power on in one call, one callback (api 0) */
u32 wfc_wm_initialize(u32 buf, u32 cb, u32 dma, u32 flags) {
    wfc_wm_init(buf, dma);
    if (logging) nds_log("wfc: initialize(%x) image %u", cb, nds_frame);
    set_state(ST_IDLE);
    post(cb, 0);
    return E_OPERATING;
}

u32 wfc_wm_end(u32 cb) {
    if (logging) nds_log("wfc: end(%x) image %u", cb, nds_frame);
    nat_reset();
    connected = 0;
    dcf_cb = 0;
    set_state(ST_READY);
    post(cb, 2);
    return E_OPERATING;
}

/* the local wireless (parent, MP, data sharing) of these games is not carried: the call fails as before (illegal
 * state, the game's own WM library being unused), and the log says which one was asked */
static u32 local_call(const char *what) {
    if (logging) nds_log("wfc: %s (local wireless) not carried, image %u", what, nds_frame);
    return 3;
}
u32 wfc_wm_set_p_param(void) { return local_call("set_parent_parameter"); }
u32 wfc_wm_start_parent(void) { return local_call("start_parent"); }
u32 wfc_wm_end_parent(void) { return local_call("end_parent"); }
u32 wfc_wm_start_mp(void) { return local_call("start_mp"); }
u32 wfc_wm_set_mp_data(void) { return local_call("set_mp_data"); }
u32 wfc_wm_end_mp(void) { return local_call("end_mp"); }
u32 wfc_wm_set_game_info(void) { return local_call("set_game_info"); }
u32 wfc_wm_measure_channel(void) { return local_call("measure_channel"); }
