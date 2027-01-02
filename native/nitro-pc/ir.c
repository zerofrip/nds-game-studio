/* The infrared chip of the Pokemon cartridges (nds_ir), as the game sees it on the card's serial bus (IR.md).
 *
 * The chip sits between the bus and the save memory. The game's ARM9 code drives it by itself through AUXSPICNT and AUXSPIDATA:
 * a command byte, then the data, one byte out and one byte in at a time. 1: the last packet received, its length first (0:
 * none). 2: send a packet. 8: the chip's identity, 0xAA. Command 0 passes on to the save memory: never used here, the save is
 * answered at the ARM7's side (arm7.c).
 *
 * The bytes are carried as they are on the air (the games XOR all of them with 0xAA); what they mean is the game's business, the
 * log's names aside.
 *
 * The packets go through the 3DS's infrared port (os_ir.c); on the other platforms nobody answers, as with no other DS around.
 * --ir-lan <a.b.c.d>[:<port>]: the other side is a program on the network instead (tools/ir_peer.py). A datagram is a number, one byte, then the packet. The games never say a thing twice: one packet lost and the
 * link is over. A Wi-Fi loses some, so the last packet goes out again, with the same number, at each look at the receiver that
 * finds nothing, and the other side answers the same again.
 * --ir-log: each packet in the log. */
#include "nitro.h"
#include "os.h"

#define PACKET 184        /* the games send 183 bytes at most */
#define IR_PORT 7065
#define IDLE 1000         /* ms without a look at the receiver: what came before that is old */
#define HURRY 4           /* frames without a look at the receiver: the game is not listening, no need to hurry it */

u32 lan_ms(void);
int lan_address(const char *v, u32 *addr, u32 *port);

static u32 cmd, pos;      /* the command under way; bytes of it so far, 0: none */
static u8 out[PACKET + 1], in[PACKET], came[PACKET + 1]; /* out, came: the number first */
static u32 in_len, looked, empty, out_len, again;
static int seen = -1;     /* the number of the last packet received */
static int ready, logging;
static u32 look_frame;
static u32 peer_addr, peer_port, sock = OS_NO_SOCKET, losses, retry;

static void log_packet(const char *way, const u8 *p, u32 n) {
    if (logging) nds_log("ir: %u ms %s type %x, %u bytes, %u empty looks before", lan_ms(), way, p[0] ^ 0xAA, n, empty);
    empty = 0;
}

static void start(void) {
    const char *v = 0;
    ready = 1;
    logging = nds_arg("--ir-log", 0);
    peer_port = IR_PORT;
    if (nds_arg("--ir-lan", &v) && v && *v && !lan_address(v, &peer_addr, &peer_port)) nds_log("ir: no address for %s", v);
}

static int link_up(void) {
    if (!peer_addr) return 0;
    if (sock != OS_NO_SOCKET && losses != os_net_losses()) { /* the Wi-Fi went away: this socket is of no use any more */
        os_udp_close(sock);
        sock = OS_NO_SOCKET;
    }
    if (sock == OS_NO_SOCKET && (!retry || lan_ms() - retry > 2000)) {
        retry = lan_ms() | 1;
        losses = os_net_losses();
        sock = os_udp_open_port(IR_PORT);
        if (logging) nds_log("ir: port %u %s", IR_PORT, sock == OS_NO_SOCKET ? "does not open" : "open");
    }
    return sock != OS_NO_SOCKET;
}

/* 1: a packet is there and the game has not looked yet (io.c). The real port only: a PC is not that strict */
int ir_hurry(void) {
    return ready && !peer_addr && os_ir_waiting() && nds_frame - look_frame < HURRY;
}

static void packet_send(u32 n) {
    log_packet("out", out + 1, n);
    if (!peer_addr) { os_ir_send(out + 1, n); return; }
    if (!link_up()) return;
    out[0]++;
    out_len = n + 1;
    again = 4; /* looks; the games wait 100 ms, about 5 of them */
    os_udp_send(sock, peer_addr, peer_port, out, out_len);
}

/* The newest packet only. One at a time, the packets that came while the game was busy would stay ahead of the others, and with a
 * late answer at every turn the game ends the link (100 ms). Once connected there is only one at a time. */
static void packet_look(void) {
    u32 now = lan_ms(), addr, port, skipped = 0;
    int old = now - looked > IDLE, n;
    looked = now;
    look_frame = nds_frame;
    in_len = 0;
    if (!peer_addr) {
        n = os_ir_recv(in, sizeof in);
        if (n > 0 && !old) in_len = (u32)n, log_packet("in", in, in_len);
        else empty++;
        return;
    }
    if (!link_up()) return;
    for (int i = 0; i < 64 && (n = os_udp_recv(sock, came, sizeof came, &addr, &port)) >= 0; i++) {
        if (old || n < 2 || addr != peer_addr || came[0] == seen) continue;
        seen = came[0];
        skipped += in_len != 0;
        in_len = (u32)n - 1;
        nds_copy(in, came + 1, in_len);
    }
    if (in_len) {
        again = 0;
        log_packet("in", in, in_len);
    } else {
        empty++;
        if (again) { again--; os_udp_send(sock, peer_addr, peer_port, out, out_len); }
    }
    if (skipped && logging) nds_log("ir: %u older ones skipped", skipped);
}

/* One byte on the bus; more: the chip stays selected after it (AUXSPICNT bit 6). Returns the chip's byte. */
u8 ir_spi(u8 byte, int more) {
    u8 answer = 0;
    if (!ready) start();
    if (!pos) {
        cmd = byte;
        if (cmd == 1) packet_look();
    } else if (cmd == 1) {
        answer = pos == 1 ? (u8)in_len : pos - 2 < in_len ? in[pos - 2] : 0;
    } else if (cmd == 2) {
        if (pos <= PACKET) out[pos] = byte;
    } else if (cmd == 8) {
        answer = 0xAA;
    }
    pos++;
    if (!more) {
        if (cmd == 2 && pos > 1 && pos - 1 <= PACKET) packet_send(pos - 1);
        pos = 0;
    }
    return answer;
}

/* "gates" of patches.json: the game's two functions for one byte, out and in. Each waits 50 us first, measured with the system clock,
 * which takes 118 us here: 28 ms for a packet in and one out, out of the 100 ms that the other side waits. This chip needs no wait.
 * transfer: +4 the next byte to send, +8 where the next byte received goes. */
static u8 spi_now(u8 byte) { return ir_spi(byte, (REG16(0x040001A0) & 0x40) != 0); }
u64 nds_gate_ret_ir_put(u32 transfer, u32 b, u32 c, u32 d) {
    return spi_now(REG8(REG32(transfer + 4)++));
}
u64 nds_gate_ret_ir_get(u32 transfer, u32 b, u32 c, u32 d) {
    REG8(REG32(transfer + 8)++) = spi_now(0);
    return 0;
}
