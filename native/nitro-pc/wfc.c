/* Nintendo Wi-Fi Connection (infrastructure mode) for the games whose WM functions are named wfc_wm_* in
 * patches.json (Pokemon Black 2), or wcm_* (Pokemon HeartGold, whose local wireless shares them: end of the file). In
 * DSi mode the same games drive the DSi's own wireless (NWM) instead: wfc_nwm_*, over the same access point.
 *
 * The game's own WCM, IP stack (CPS), SSL and DWC run unchanged; this file plays the part of the wireless hardware.
 * A scan finds one virtual access point (an open network that answers to the SSID the game looks for); after the
 * association the game's data frames (DCF) reach a small NAT here: ARP, DHCP and DNS are answered, ICMP echo too, and
 * each TCP connection is carried over a socket of the platform (os_tcp_*), so the 3DS's own Wi-Fi (WPA2 or not) is
 * used; the game's other UDP goes over a socket of the platform per port of the game (os_udp_*), to the servers and
 * to the other players (addresses outside the virtual network go out as they are).
 *
 * --wfc-host <name>=<host>[:<port>] (repeatable): connect to <host> when the game asks for <name> (to <port> instead of
 * the game's own, for a test server); "*.example.com" matches the sub-domains. Without it the game's own host names
 * are used. --wfc-dns <a.b.c.d>[:<port>]: the other names are looked up at that DNS server (a replacement service's, as
 * a DS user would set it in the connection settings), and the connection is made to the address it gave; a name it
 * does not know is resolved by the platform (a missing name there goes to the game as missing). --wfc-text <from>=<to> (repeatable, applied in order): in the game's
 * strings (main memory, printable text), <from> becomes <to>, never longer: the host names and URLs a replacement
 * service wants (its login over plain HTTP: today's servers refuse the DS's SSL 3.0). --wfc-log: log the traffic.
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
#define DNS_WAIT 8
#define DNS_QUERY 300
#define MAX_TEXTS 8
#define MAX_UDP 8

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
static u32 name_addr[MAX_NAMES]; /* the address --wfc-dns gave for names[i], 0 when not asked */
static u32 name_count;
static u32 dns_addr, dns_port = 53, dns_sock = OS_NO_SOCKET;
typedef struct { char from[96], to[96]; u32 from_len, to_len; } Text;
static Text texts[MAX_TEXTS];
static u32 text_count;

/* --wfc-text: rewrite the game's strings in the main memory (its overlays and their copies) */
static int printable(u8 c) { return c >= 0x20 && c < 0x7F; }
static void patch_texts(void) {
    if (!text_count) return;
    u8 *ram = DS(0x02000000u);
    const u32 size = 0x400000u;
    for (u32 k = 0; k < text_count; k++) {
        const Text *x = &texts[k];
        for (u32 i = 0; i + x->from_len < size; i++) {
            if (ram[i] != (u8)x->from[0] || !same_text((const char *)ram + i, x->from, x->from_len)) continue;
            u32 lo = i, end = i + x->from_len;
            while (lo > 0 && printable(ram[lo - 1]) && i - lo < 256) lo--;
            while (end < size && printable(ram[end]) && end - i < 256) end++;
            if ((lo > 0 && ram[lo - 1]) || end >= size || ram[end]) continue; /* not a whole string of text */
            u32 rest = end - i - x->from_len;
            nds_copy(ram + i, x->to, x->to_len);
            for (u32 j = 0; j < rest; j++) ram[i + x->to_len + j] = ram[i + x->from_len + j];
            nds_zero(ram + i + x->to_len + rest, x->from_len - x->to_len);
            if (logging) nds_log("wfc: text at %x: %s", 0x02000000u + lo, (const char *)ram + lo);
        }
    }
}

/* a.b.c.d[:port]: 1 when it is one */
static int read_addr(const char *v, u32 *addr, u32 *port) {
    u32 a = 0;
    for (int part = 0; part < 4; part++) {
        u32 x = 0, digits = 0;
        while (*v >= '0' && *v <= '9' && digits < 4) { x = x * 10 + (u32)(*v++ - '0'); digits++; }
        if (!digits || x > 255 || (part < 3 && *v++ != '.')) return 0;
        a = a << 8 | x;
    }
    if (*v == ':') {
        u32 x = 0, digits = 0;
        for (v++; *v >= '0' && *v <= '9' && digits < 6; v++, digits++) x = x * 10 + (u32)(*v - '0');
        if (!digits || !x || x > 65535) return 0;
        *port = x;
    }
    if (*v) return 0;
    *addr = a;
    return 1;
}

static void read_hosts(void) {
    const char *argv[32];
    int argc = os_get_args(argv, 32);
    for (int i = 1; i + 1 < argc; i++) {
        const char *a = argv[i];
        if (str_len(a) == 9 && same_text(a, "--wfc-dns", 9)) {
            if (!read_addr(argv[i + 1], &dns_addr, &dns_port)) nds_log("wfc: --wfc-dns %s: not an a.b.c.d[:port] address", argv[i + 1]);
            continue;
        }
        if (str_len(a) == 10 && same_text(a, "--wfc-text", 10)) {
            const char *v = argv[i + 1], *eq = v;
            while (*eq && *eq != '=') eq++;
            u32 n = (u32)(eq - v), m = *eq ? str_len(eq + 1) : 0;
            if (*eq && n && m <= n && n < sizeof texts[0].from && text_count < MAX_TEXTS) {
                Text *x = &texts[text_count++];
                nds_copy(x->from, v, n); x->from[n] = 0; x->from_len = n;
                nds_copy(x->to, eq + 1, m); x->to[m] = 0; x->to_len = m;
            } else nds_log("wfc: --wfc-text %s: <from>=<to>, <to> not longer than <from>", v);
            continue;
        }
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
#define POST_BYTES 0x80
#define POST_MAX 0xD0 /* the DSi's scan event */
typedef struct { u32 cb, due, size; u16 d[POST_MAX / 2]; } Post; /* due: first image it may be delivered at */
static Post posts[CB_QUEUE];
static u32 post_r, post_w;

static u16 *post(u32 cb, u16 api) {
    static u16 discard[POST_MAX / 2];
    if (!cb || post_w - post_r >= CB_QUEUE) return discard;
    Post *p = &posts[post_w++ % CB_QUEUE];
    p->cb = cb;
    p->due = nds_frame;
    p->size = POST_BYTES;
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
    u16 data[POST_MAX / 2] __attribute__((aligned(4)));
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

/* the answer to the game's query q (qend bytes: header and question): address ip, or none with that error code */
static void dns_answer(const u8 *q, u32 qend, u16 sport, u32 ip, u32 rcode) {
    u8 r[FRAME_MAX];
    nds_copy(r, q, qend);
    const char *name = name_for_ip(ip);
    if (rcode) ip = 0;
    r[2] = 0x81; r[3] = (u8)(0x80 | rcode); /* answer; recursion available */
    put16(r + 6, ip ? 1 : 0); put16(r + 8, 0); put16(r + 10, 0);
    u32 m = qend;
    if (ip) {
        put16(r + m, 0xC00C); put16(r + m + 2, 1); put16(r + m + 4, 1); put32(r + m + 6, 60); put16(r + m + 10, 4);
        put32(r + m + 12, ip);
        m += 16;
    }
    udp_out(IP_GW, 53, IP_DS, sport, r, m);
    if (logging) {
        u32 a = ip ? name_addr[(ip & 0xFF) - 1] : 0;
        nds_log("wfc: dns %s -> %s (10.0.78.%u, %u.%u.%u.%u) rcode %u", name ? name : "?", name ? host_for(name) : "?", ip & 0xFF,
                a >> 24, a >> 16 & 0xFF, a >> 8 & 0xFF, a & 0xFF, rcode);
    }
}

/* ------------------------------------------------------------------ --wfc-dns: the game's query goes on to that server */
typedef struct { int used; u16 id, sport; u32 ip, sent, len; u8 q[DNS_QUERY]; } DnsWait;
static DnsWait dns_wait[DNS_WAIT];
static u16 dns_next_id = 0x4E32;

static int dns_ask(const u8 *q, u32 qend, u16 sport, u32 ip) {
    if (dns_sock == OS_NO_SOCKET) dns_sock = os_udp_open();
    if (dns_sock == OS_NO_SOCKET) { if (logging) nds_log("wfc: no UDP socket for --wfc-dns"); return 0; }
    DnsWait *w = &dns_wait[0];
    for (int i = 0; i < DNS_WAIT; i++) {
        if (!dns_wait[i].used) { w = &dns_wait[i]; break; }
        if ((s32)(dns_wait[i].sent - w->sent) < 0) w = &dns_wait[i]; /* all waiting: the oldest gives way */
    }
    u8 out[DNS_QUERY];
    nds_copy(out, q, qend);
    put16(out, dns_next_id);
    put16(out + 2, 0x0100); /* a standard query, recursion desired */
    put16(out + 6, 0); put16(out + 8, 0); put16(out + 10, 0);
    if (os_udp_send(dns_sock, dns_addr, dns_port, out, qend) != 1) { if (logging) nds_log("wfc: the query to --wfc-dns did not leave"); return 0; }
    w->used = 1; w->id = dns_next_id++; w->sport = sport; w->ip = ip; w->sent = nds_frame; w->len = qend;
    nds_copy(w->q, q, qend);
    return 1;
}

/* the first address (type A) of an answer, 0 when there is none */
static u32 dns_first_a(const u8 *r, u32 len) {
    u32 i = 12, qd = be16(r + 4), an = be16(r + 6);
    for (u32 k = 0; k < qd + an; k++) {
        while (i < len && r[i] && (r[i] & 0xC0) != 0xC0) i += 1u + r[i];
        i += i < len && r[i] ? 2 : 1;
        if (k < qd) { i += 4; continue; }
        if (i + 10 > len) return 0;
        u32 type = be16(r + i), class_ = be16(r + i + 2), size = be16(r + i + 8);
        i += 10;
        if (i + size > len) return 0;
        if (type == 1 && class_ == 1 && size == 4) return be32(r + i);
        i += size;
    }
    return 0;
}

static void dns_poll(void) {
    if (dns_sock == OS_NO_SOCKET) return;
    u8 r[FRAME_MAX];
    u32 from, port;
    int n;
    while ((n = os_udp_recv(dns_sock, r, sizeof r, &from, &port)) >= 0) {
        if (n < 12 || from != dns_addr || port != dns_port || !(r[2] & 0x80)) continue;
        for (int i = 0; i < DNS_WAIT; i++) {
            DnsWait *w = &dns_wait[i];
            if (!w->used || w->id != be16(r)) continue;
            w->used = 0;
            u32 rcode = r[3] & 15, a = rcode ? 0 : dns_first_a(r, (u32)n);
            /* a name that server does not know (a replacement service's DNS knows its own zones: Wiimmfi sends Pokemon
             * Black 2's Mystery Gift to another service's host) is resolved by the platform, as anywhere else */
            if (!a) a = os_resolve(names[(w->ip & 0xFF) - 1]);
            if (a) name_addr[(w->ip & 0xFF) - 1] = a;
            dns_answer(w->q, w->len, w->sport, w->ip, a ? 0 : rcode ? rcode : 3);
        }
    }
    /* no answer in 3 seconds: the game asks again by itself */
    for (int i = 0; i < DNS_WAIT; i++) if (dns_wait[i].used && nds_frame - dns_wait[i].sent > 180) dns_wait[i].used = 0;
}

static void dns_in(const u8 *q, u32 len, u16 sport) {
    patch_texts(); /* the game resolves a name before each connection: the overlays it needs are loaded by then */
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
    if (qend > DNS_QUERY) return;
    u32 ip = qtype == 1 && qclass == 1 ? ip_for_name(name, n) : 0;
    if (ip && dns_addr && host_for(name) == name && !name_addr[(ip & 0xFF) - 1] && dns_ask(q, qend, sport, ip)) return;
    dns_answer(q, qend, sport, ip, ip || qtype != 1 ? 0 : 2);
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
    u32 from_game, from_server; /* bytes, for the log */
    u8 head_game[6], head_server[6];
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

static void conn_free(Conn *c, const char *why) {
    if (logging) {
        const u8 *g = c->head_game, *s = c->head_server;
        nds_log("wfc: tcp port %u closed (%s): %u bytes from the game (%02x %02x %02x %02x %02x %02x), %u from the server (%02x %02x %02x %02x %02x %02x)",
                c->rport, why, c->from_game, g[0], g[1], g[2], g[3], g[4], g[5], c->from_server, s[0], s[1], s[2], s[3], s[4], s[5]);
    }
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
    if (flags & F_RST) { if (c) conn_free(c, "reset by the game"); return; }
    if ((flags & F_SYN) && !(flags & F_ACK)) {
        if (!c) {
            for (int i = 0; i < MAX_CONN && !c; i++) if (conns[i].state == TC_FREE) c = &conns[i];
            const char *name = name_for_ip(rip), *to = name ? host_for(name) : "?";
            char given[16];
            u32 a = name ? name_addr[(rip & 0xFF) - 1] : 0;
            if (!name && (rip >> 24) != 10 && rip) { a = rip; name = to = ""; } /* another player, or a server by address */
            if (a && to == name) {
                u32 k = 0;
                for (int part = 3; part >= 0; part--) {
                    u32 x = a >> (part * 8) & 0xFF;
                    if (x >= 100) given[k++] = (char)('0' + x / 100);
                    if (x >= 10) given[k++] = (char)('0' + x / 10 % 10);
                    given[k++] = (char)('0' + x % 10);
                    if (part) given[k++] = '.';
                }
                given[k] = 0;
                to = given;
            }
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
            if (k < 0) { tcp_send(rip, rport, lport, c->snd_nxt, c->rcv_nxt, F_RST | F_ACK, 0, 0, 0); conn_free(c, "socket error"); return; }
            for (u32 i = 0; i < (u32)k && c->from_game + i < 6; i++) c->head_game[c->from_game + i] = data[i];
            c->from_game += (u32)k;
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
            if (r > 0) {
                for (u32 k = 0; k < (u32)r && c->from_server + k < 6; k++) c->head_server[c->from_server + k] = c->out[c->out_len + k];
                c->from_server += (u32)r;
                c->out_len += (u32)r;
            }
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
        if (c->fin_sent && c->game_fin && c->snd_una == c->snd_nxt) conn_free(c, c->remote_eof ? "closed by both" : "closed");
    }
}

/* ------------------------------------------------------------------ UDP: one socket of the platform per port of the game */
typedef struct { int used; u16 lport; u32 sock, last; } UdpMap;
static UdpMap udp_maps[MAX_UDP];

/* the real address of a destination of the game: a made-up one is its name's (--wfc-dns, --wfc-host, or resolved now) */
static u32 udp_addr(u32 dst, u16 *dport) {
    if ((dst & IP_MASK) == (IP_GW & IP_MASK) || dst == 0xFFFFFFFFu) return 0;
    const char *name = name_for_ip(dst);
    if (!name) return (dst >> 24) == 10 ? 0 : dst;
    u32 *a = &name_addr[(dst & 0xFF) - 1];
    const char *to = host_for(name);
    if (to != name) {
        char host[96];
        u32 n = 0, port = 0;
        while (to[n] && to[n] != ':' && n < sizeof host - 1) { host[n] = to[n]; n++; }
        host[n] = 0;
        if (to[n] == ':') for (n++; to[n] >= '0' && to[n] <= '9'; n++) port = port * 10 + (u32)(to[n] - '0');
        if (port) *dport = (u16)port;
        if (!*a) *a = os_resolve(host); /* kept: the replies are then from the made-up address (udp_from) */
        return *a;
    }
    if (!*a) *a = os_resolve(name);
    return *a;
}

static void udp_in(u32 dst, u16 sport, u16 dport, const u8 *data, u32 len) {
    u32 a = udp_addr(dst, &dport);
    if (!a) { if (logging) nds_log("wfc: udp to %x:%u: no address", dst, dport); return; }
    UdpMap *m = 0;
    for (int i = 0; i < MAX_UDP && !m; i++) if (udp_maps[i].used && udp_maps[i].lport == sport) m = &udp_maps[i];
    if (!m) {
        m = &udp_maps[0];
        for (int i = 0; i < MAX_UDP; i++) {
            if (!udp_maps[i].used) { m = &udp_maps[i]; break; }
            if ((s32)(udp_maps[i].last - m->last) < 0) m = &udp_maps[i]; /* all in use: the one quiet the longest */
        }
        if (m->used) os_udp_close(m->sock);
        m->used = 0;
        u32 s = os_udp_open();
        if (s == OS_NO_SOCKET) { if (logging) nds_log("wfc: no UDP socket for port %u", sport); return; }
        m->used = 1; m->lport = sport; m->sock = s;
        if (logging) nds_log("wfc: udp port %u -> %u.%u.%u.%u:%u", sport, a >> 24, a >> 16 & 0xFF, a >> 8 & 0xFF, a & 0xFF, dport);
    }
    m->last = nds_frame;
    os_udp_send(m->sock, a, dport, data, len);
}

/* the made-up address of a sender that is one of the names the game resolved, else its own */
static u32 udp_from(u32 a) {
    for (u32 i = 0; i < name_count; i++) if (name_addr[i] == a) return IP_NAMES + i + 1;
    return a;
}

static void udp_poll(void) {
    u8 d[FRAME_MAX];
    for (int i = 0; i < MAX_UDP; i++) {
        UdpMap *m = &udp_maps[i];
        u32 a, port;
        int n;
        while (m->used && rx_free() > 2 && (n = os_udp_recv(m->sock, d, FRAME_MAX - 64, &a, &port)) >= 0) {
            m->last = nds_frame;
            udp_out(udp_from(a), (u16)port, IP_DS, m->lport, d, (u32)n);
        }
    }
}

static void nat_reset(void) {
    for (int i = 0; i < MAX_CONN; i++) if (conns[i].state != TC_FREE) conn_free(&conns[i], "reset");
    rx_r = rx_w = 0;
    for (int i = 0; i < DNS_WAIT; i++) dns_wait[i].used = 0;
    for (int i = 0; i < MAX_UDP; i++) if (udp_maps[i].used) { os_udp_close(udp_maps[i].sock); udp_maps[i].used = 0; }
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
        else udp_in(dst, sport, dport, q + 8, ql - 8);
    }
}



/* a received frame for the DSi's wireless (wfc_nwm_*): an 802.3 header (the two addresses, the length), then the body */
static u32 nwm_cb, nwm_buf, nwm_size; /* the game's receive buffer and its callback, 0 in DS mode */
enum { NWM_RECV_IND = 11, NWM_SET_RECEIVING_BUF = 10 };
static void nwm_deliver(const Frame *f) {
    if (14 + f->len > nwm_size) return;
    u8 *r = DS(nwm_buf);
    nds_copy(r, ds_mac, 6);
    nds_copy(r + 6, ap_mac, 6);
    put16(r + 12, f->len);
    nds_copy(r + 14, f->body, f->len);
    u16 d[8] __attribute__((aligned(4))) = {NWM_SET_RECEIVING_BUF, NWM_RECV_IND, 0, 0x30}; /* port 0 (IPv4 and ARP), signal strength */
    *(u32 *)(d + 4) = 14 + f->len;
    *(u32 *)(d + 6) = nwm_buf;
    call_game(nwm_cb, d, sizeof d);
}

/* a received frame for WM's receive buffer: its header, then the body */
static void dcf_frame(u8 *r, const Frame *f) {
    nds_zero(r, 0x2C);
    *(u16 *)(r + 6) = (u16)f->len;
    r[0xF] = 0x30;                        /* signal strength */
    r[0x14] = 0x08; r[0x15] = 0x02;       /* 802.11 data frame from the access point */
    nds_copy(r + 0x18, ds_mac, 6);
    nds_copy(r + 0x1E, ap_mac, 6);
    nds_copy(r + 0x24, ap_mac, 6);
    nds_copy(r + 0x2C, f->body, f->len);
}

/* ------------------------------------------------------------------ interrupt: callbacks, then frames */
void wfc_irq(void) {
    if (!active) return;
    static u32 polled = 0xFFFFFFFFu;
    if (connected && polled != nds_frame) { polled = nds_frame; tcp_poll(); dns_poll(); udp_poll(); }
    if (post_r == post_w && (rx_r == rx_w || !(dcf_cb || nwm_cb))) return;
    /* the game's callbacks run on the interrupt's own stack, as the interrupt handler (io.c): the interrupted
     * function may be using the stack below nds_sp */
    u32 saved_sp = nds_sp, saved_lr = nds_lr;
    nds_sp = nds_dtcm_base() + 0x3F80u;
    u32 end = post_w;
    while (post_r != end && (s32)(nds_frame - posts[post_r % CB_QUEUE].due) >= 0) {
        Post *p = &posts[post_r % CB_QUEUE];
        post_r++;
        call_game(p->cb, p->d, p->size);
    }
    for (int k = 0; k < 4 && rx_r != rx_w && nwm_cb && nwm_buf; k++) nwm_deliver(&rx[rx_r++ % RX_FRAMES]);
    for (int k = 0; k < 4 && rx_r != rx_w && dcf_cb && dcf_buf; k++) {
        Frame *f = &rx[rx_r % RX_FRAMES];
        rx_r++;
        if (0x2C + f->len > dcf_size) continue;
        dcf_frame(DS(dcf_buf), f);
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

/* ------------------------------------------------------------------ the WM functions (layouts as read in Pokemon Black 2
 * and Pokemon HeartGold: the same in both SDKs, except the shared area) */
extern const u32 nds_twl_shared;
#define SHARED_MAC (nds_twl_shared ? 0x02FFFCF4u : 0x027FFCF4u)

u32 wfc_wm_init(u32 buf, u32 dma) {
    if (!active) {
        active = 1;
        logging = nds_arg("--wfc-log", 0);
        read_hosts();
    }
    patch_texts();
    status = buf;
    set_state(ST_READY);
    nds_copy(ds_mac, DS(SHARED_MAC), 6);
    if (!(ds_mac[0] | ds_mac[1] | ds_mac[2] | ds_mac[3] | ds_mac[4] | ds_mac[5])) {
        static const u8 own[6] = {0x00, 0x09, 0xBF, 0x4E, 0x32, 0x43};
        nds_copy(ds_mac, own, 6);
        nds_copy(DS(SHARED_MAC), own, 6);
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

/* the access point as a scan result (the same layout for WM and NWM but the length's unit: *(u16 *)b, left to the caller) */
static void bss_fill(u8 *b, const u8 *bssid, const u8 *ssid, u32 ssid_len, u32 channel) {
    nds_zero(b, BSS_BYTES);
    *(u16 *)(b + 2) = 0x30;
    int any = 1;
    for (int i = 0; i < 6; i++) if (bssid[i] != 0xFF) any = 0;
    nds_copy(b + 4, any ? ap_mac : bssid, 6);
    static const char own_ssid[] = "NDS-WFC";
    if (ssid_len > 32) ssid_len = 32;
    if (ssid_len) nds_copy(b + 0xC, ssid, ssid_len);
    else nds_copy(b + 0xC, own_ssid, ssid_len = sizeof own_ssid - 1);
    *(u16 *)(b + 0xA) = (u16)ssid_len;
    *(u16 *)(b + 0x2C) = 0x0001;              /* capability: access point, no privacy */
    *(u16 *)(b + 0x2E) = 0x0003;              /* rates: basic 1 and 2 Mbit/s */
    *(u16 *)(b + 0x30) = 0x0003;
    *(u16 *)(b + 0x32) = 100;                 /* beacon period */
    *(u16 *)(b + 0x34) = 1;                   /* DTIM period */
    *(u16 *)(b + 0x36) = (u16)channel;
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
    bss_fill(b, p + 0xA, p + 0x14, ssid_len, channel);
    *(u16 *)b = BSS_BYTES / 2;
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

/* ------------------------------------------------------------------ the access point alone, for a game with its own WM
 * library (wmsp.c) */
void wfc_ap_connect(int on) { nat_reset(); connected = on; if (logging) nds_log("wfc: %s", on ? "associated" : "left"); }
int wfc_ap_is(const u8 *bssid) { for (int i = 0; i < 6; i++) if (bssid[i] != ap_mac[i]) return 0; return 1; }
void wfc_ap_describe(u8 *b, const u8 *bssid, const u8 *ssid, u32 ssid_len, u32 channel) {
    bss_fill(b, bssid, ssid, ssid_len, channel);
    *(u16 *)b = BSS_BYTES / 2;
}
void wfc_ap_send(u32 data, u32 size) { if (size <= FRAME_MAX) nat_in(DS(data), size); }
/* the next frame for the game, with the header of WM's receive buffer; its size, 0 when there is none */
u32 wfc_ap_receive(u8 *r, u32 max) {
    while (rx_r != rx_w) {
        const Frame *f = &rx[rx_r++ % RX_FRAMES];
        if (0x2C + f->len <= max) { dcf_frame(r, f); return 0x2C + f->len; }
    }
    return 0;
}

/* ------------------------------------------------------------------ the DSi's wireless (TwlSDK's NWM), in DSi mode
 * The game's WCM takes NWM instead of WM when it runs in DSi mode. Its commands go to the ARM7 and end with an event that
 * the command's callback gets: u16 command, u16 result, then the command's own fields. A command that does not fit the
 * state is refused, as by the library. The connection the game asks for is open or not: the access point takes any key. */
enum { NW_NONE = 0, NW_INITIALIZED, NW_LOADED, NW_DISCONNECTED, NW_CONNECTED };
enum { NWM_LOAD = 3, NWM_UNLOAD = 4, NWM_OPEN = 5, NWM_CLOSE = 6, NWM_SCAN = 7, NWM_CONNECT = 8, NWM_DISCONNECT = 9,
       NWM_SEND_FRAME = 11, NWM_UNSET_RECEIVING_BUF = 12, NWM_SET_WEPKEY = 13, NWM_SET_PS_MODE = 14, NWM_SET_WPA_PSK = 18 };
enum { NWM_E_ILLEGAL = 3, NWM_E_PARAM = 5 };
static u32 nwm_state;

static u32 nwm_command(const char *what, u32 cb, u16 api, u32 from, u32 to) {
    if (logging && api != NWM_SEND_FRAME) nds_log("wfc: nwm %s(%x) state %u image %u", what, cb, nwm_state, nds_frame);
    if (nwm_state != from) return NWM_E_ILLEGAL;
    nwm_state = to;
    post(cb, api);
    return E_OPERATING;
}
static void nwm_leave(void) { nat_reset(); connected = 0; nwm_cb = nwm_buf = 0; }

u32 wfc_nwm_init(u32 buf, u32 size, u32 dma) {
    if (nwm_state != NW_NONE) return NWM_E_ILLEGAL;
    if (!buf || (buf & 31)) return NWM_E_PARAM;
    wfc_wm_init(0, dma); /* the arguments, the game's texts, the MAC address; no WM status block */
    nwm_state = NW_INITIALIZED;
    return E_SUCCESS;
}
u32 wfc_nwm_end(void) {
    if (nwm_state != NW_INITIALIZED) return NWM_E_ILLEGAL;
    nwm_state = NW_NONE;
    return E_SUCCESS;
}
u32 wfc_nwm_state(void) { return nwm_state; }
u32 wfc_nwm_allowed_channel(void) { return 0x3FFE; } /* channels 1 to 13 (channel n at bit n) */
u32 wfc_nwm_scan_period(u32 type) { return type == 1 ? 30 : 105; } /* milliseconds */
u32 wfc_nwm_load(u32 cb) { return nwm_command("load", cb, NWM_LOAD, NW_INITIALIZED, NW_LOADED); }
u32 wfc_nwm_unload(u32 cb) { return nwm_command("unload", cb, NWM_UNLOAD, NW_LOADED, NW_INITIALIZED); }
u32 wfc_nwm_open(u32 cb) { return nwm_command("open", cb, NWM_OPEN, NW_LOADED, NW_DISCONNECTED); }
u32 wfc_nwm_close(u32 cb) { return nwm_command("close", cb, NWM_CLOSE, NW_DISCONNECTED, NW_LOADED); }
u32 wfc_nwm_set_wep_key(u32 cb) { return nwm_command("set_wep_key", cb, NWM_SET_WEPKEY, NW_DISCONNECTED, NW_DISCONNECTED); }
u32 wfc_nwm_set_wpa_psk(u32 cb) { return nwm_command("set_wpa_psk", cb, NWM_SET_WPA_PSK, NW_DISCONNECTED, NW_DISCONNECTED); }
u32 wfc_nwm_set_power_save(u32 cb) {
    return nwm_command("set_power_save", cb, NWM_SET_PS_MODE, nwm_state == NW_CONNECTED ? NW_CONNECTED : NW_DISCONNECTED, nwm_state);
}

u32 wfc_nwm_scan(u32 cb, u32 param) {
    static u32 scans;
    if (nwm_state != NW_DISCONNECTED) return NWM_E_ILLEGAL;
    if (!param) return NWM_E_PARAM;
    const u8 *p = DS(param); /* buffer, its size, channels, time, kind, BSSID, SSID length, SSID, length to compare */
    u32 buf = *(const u32 *)p, size = *(const u16 *)(p + 4), channels = *(const u16 *)(p + 6), ssid_len = *(const u16 *)(p + 0x12);
    if (!buf || ssid_len > 32) return NWM_E_PARAM;
    if (logging && !(scans++ % 60)) nds_log("wfc: nwm scan(%x) channels %x, ssid length %u, image %u", cb, channels, ssid_len, nds_frame);
    u32 queued = post_w;
    u16 *d = post(cb, NWM_SCAN);
    if (post_w != queued) { delay_last(SCAN_IMAGES); posts[queued % CB_QUEUE].size = POST_MAX; }
    *(u32 *)(d + 2) = channels;
    u32 channel = 1; /* channel n at bit n - 1 */
    while (channel < 16 && !(channels & (1u << (channel - 1)))) channel++;
    if (channel > 14 || size < BSS_BYTES) return E_OPERATING; /* nothing found */
    u8 *b = DS(buf);
    bss_fill(b, p + 0xC, p + 0x14, ssid_len, channel);
    *(u16 *)b = BSS_BYTES;
    d[5] = 1;
    *(u32 *)(d + 6) = BSS_BYTES;
    *(u32 *)(d + 8) = buf;
    d[0x90 / 2] = 3; /* link level */
    return E_OPERATING;
}

u32 wfc_nwm_connect(u32 cb, u32 type, u32 bss) {
    if (logging) nds_log("wfc: nwm connect(%x) type %u image %u", cb, type, nds_frame);
    if (nwm_state != NW_DISCONNECTED) return NWM_E_ILLEGAL;
    if (!bss || !*(const u16 *)DS(bss + 0xA)) return NWM_E_PARAM;
    u16 *d = post(cb, NWM_CONNECT);
    d[2] = *(const u16 *)DS(bss + 0x36);   /* channel */
    nds_copy((u8 *)d + 6, DS(bss + 4), 6);
    d[6] = 0x30;                           /* signal strength */
    d[7] = 1;                              /* association ID */
    connected = 1;
    nwm_state = NW_CONNECTED;
    if (logging) nds_log("wfc: associated");
    return E_OPERATING;
}
u32 wfc_nwm_disconnect(u32 cb) {
    if (nwm_state == NW_CONNECTED) nwm_leave();
    return nwm_command("disconnect", cb, NWM_DISCONNECT, NW_CONNECTED, NW_DISCONNECTED);
}

/* the frame: an 802.3 header (its addresses are the library's to fill, nobody reads them here), then LLC/SNAP */
u32 wfc_nwm_send_frame(u32 cb, u32 dst, u32 frame, u32 size) {
    size = (u16)size;
    if (nwm_state != NW_CONNECTED) return NWM_E_ILLEGAL;
    if (size > 0x5F2 || size < 14) return NWM_E_PARAM;
    nat_in(DS(frame + 14), size - 14);
    return nwm_command("send_frame", cb, NWM_SEND_FRAME, NW_CONNECTED, NW_CONNECTED);
}
u32 wfc_nwm_set_receiving_buffer(u32 cb, u32 buf, u32 size, u32 port) {
    if (logging) nds_log("wfc: nwm receive buffer %x (%u bytes) port %u image %u", buf, size & 0xFFFF, port & 0xFFFF, nds_frame);
    if (nwm_state != NW_DISCONNECTED && nwm_state != NW_CONNECTED) return NWM_E_ILLEGAL;
    if (!buf) return NWM_E_PARAM;
    if (!(u16)port) { nwm_cb = cb; nwm_buf = buf; nwm_size = (u16)size; } /* port 0: IPv4 and ARP; nothing comes for the others */
    post(cb, NWM_SET_RECEIVING_BUF)[2] = (u16)port;
    return E_OPERATING;
}
u32 wfc_nwm_unset_receiving_buffer(u32 cb, u32 port) {
    if (!(u16)port) nwm_cb = nwm_buf = 0;
    return nwm_command("unset_receive_buffer", cb, NWM_UNSET_RECEIVING_BUF, nwm_state == NW_CONNECTED ? NW_CONNECTED : NW_DISCONNECTED, nwm_state);
}

/* ------------------------------------------------------------------ WM functions shared with the local wireless (NitroSDK)
 * Pokemon HeartGold calls the same WM functions from its infrastructure library (WCM) and from its local wireless
 * (net.c). WCM passes callbacks of its own code: patches.json gives its range (values nds_wcm_start, nds_wcm_end), and
 * a call with such a callback comes here. The others are the local wireless: net.c for the functions it has, and for
 * the rest the answer of a console with nobody around. The game needs it at its main menu already, which listens for
 * a gift nearby (initialize, scan, reset, end) and stops for good if a step is refused. */
extern const u32 nds_wcm_start, nds_wcm_end;
u32 net_wm_done(u32 cb, u16 api); /* net.c: calls cb with (api, success) at the next interrupt; returns "operating" */
u32 WM_Init(u32 buf, u32 dma);
u32 WM_Enable(u32 cb);
u32 WM_PowerOn(u32 cb);
u32 WM_Reset(u32 cb);
u32 WM_End(u32 cb);
u32 WM_EndScan(u32 cb);
u32 WM_StartConnectEx(u32 cb, u32 bss, u32 ssid, u32 power_save, u32 auth);
u32 WM_Disconnect(u32 cb, u32 aid);

enum { E_ILLEGAL = 3, API_INITIALIZE = 0, API_SET_GAMEINFO = 24 };
static int wcm_on;  /* WCM has started the wireless (its first call with a callback) and not finished it */
static u32 wm_buf;  /* the game's WM buffer from WM_Init to WM_Finish or WM_End: whose it is shows at the first callback */

static int from_wcm(u32 cb) { return cb - nds_wcm_start < nds_wcm_end - nds_wcm_start; }
static int for_wcm(u32 cb) { return wcm_on && from_wcm(cb); }
static u32 local_done(u32 cb, u16 api) { return wm_buf && !wcm_on ? net_wm_done(cb, api) : E_ILLEGAL; }

u32 wcm_init(u32 buf, u32 dma) { wcm_on = 0; wm_buf = buf; return WM_Init(buf, dma); }
u32 wcm_initialize(u32 buf, u32 cb, u32 dma) { wcm_init(buf, dma); return local_done(cb, API_INITIALIZE); }
u32 wcm_set_ind_callback(u32 cb) {
    if (!wm_buf) return E_ILLEGAL;
    if (!from_wcm(cb)) return wcm_on ? E_ILLEGAL : E_SUCCESS;
    if (!wcm_on) { wfc_wm_init(wm_buf, 0); wcm_on = 1; }
    return wfc_wm_set_ind_callback(cb);
}
u32 wcm_finish(void) {
    if (!wm_buf) return E_ILLEGAL;
    wm_buf = 0;
    if (!wcm_on) return E_SUCCESS;
    wcm_on = 0;
    return wfc_wm_finish();
}
u32 wcm_end(u32 cb) { wm_buf = 0; wcm_on = 0; return WM_End(cb); } /* WCM does not call it */
u32 wcm_status(void) { return wcm_on ? wfc_wm_status() : wm_buf; } /* the local wireless clears a field of the block */

/* where the players' data would be reported (port, callback, argument): there are none (net.c shares data another way) */
u32 wcm_set_port_callback(void) { return wm_buf && !wcm_on ? E_SUCCESS : E_ILLEGAL; }

u32 wcm_enable(u32 cb) { return for_wcm(cb) ? wfc_wm_enable(cb) : WM_Enable(cb); }
u32 wcm_disable(u32 cb) { return for_wcm(cb) ? wfc_wm_disable(cb) : local_done(cb, API_DISABLE); }
u32 wcm_power_on(u32 cb) { return for_wcm(cb) ? wfc_wm_power_on(cb) : WM_PowerOn(cb); }
u32 wcm_power_off(u32 cb) { return for_wcm(cb) ? wfc_wm_power_off(cb) : local_done(cb, API_POWER_OFF); }
u32 wcm_reset(u32 cb) { return for_wcm(cb) ? wfc_wm_reset(cb) : WM_Reset(cb); }
u32 wcm_start_scan_ex(u32 cb, u32 param) { return for_wcm(cb) ? wfc_wm_start_scan_ex(cb, param) : E_ILLEGAL; }
u32 wcm_end_scan(u32 cb) { return for_wcm(cb) ? wfc_wm_end_scan(cb) : WM_EndScan(cb); }
u32 wcm_start_connect_ex(u32 cb, u32 bss, u32 ssid, u32 power_save, u32 auth) {
    return for_wcm(cb) ? wfc_wm_start_connect_ex(cb, bss, ssid, power_save, auth) : WM_StartConnectEx(cb, bss, ssid, power_save, auth);
}
u32 wcm_disconnect(u32 cb, u32 aid) { return for_wcm(cb) ? wfc_wm_disconnect(cb, aid) : WM_Disconnect(cb, aid); }
u32 wcm_start_dcf(u32 cb, u32 buf, u32 size) { return for_wcm(cb) ? wfc_wm_start_dcf(cb, buf, size) : E_ILLEGAL; }
u32 wcm_set_dcf_data(u32 cb, u32 dst, u32 data, u32 size) { return for_wcm(cb) ? wfc_wm_set_dcf_data(cb, dst, data, size) : E_ILLEGAL; }
u32 wcm_end_dcf(u32 cb) { return for_wcm(cb) ? wfc_wm_end_dcf(cb) : E_ILLEGAL; }
u32 wcm_set_wep_key_ex(u32 cb) { return for_wcm(cb) ? wfc_wm_set_wep_key_ex(cb) : E_ILLEGAL; }
u32 wcm_set_game_info(u32 cb) { return local_done(cb, API_SET_GAMEINFO); }
u32 wcm_set_beacon_ind(u32 cb) { return for_wcm(cb) ? wfc_wm_set_beacon_ind(cb) : local_done(cb, API_SET_BEACON_IND); }
u32 wcm_set_lifetime(u32 cb) { return for_wcm(cb) ? wfc_wm_set_lifetime(cb) : local_done(cb, API_SET_LIFETIME); }
