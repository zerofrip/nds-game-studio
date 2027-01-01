/* Checks of the 3DS's infrared port without a game (native/IR.md, R3 and R4), with the runtime's own os_ir.c.
 *
 * By itself: packets sent straight through the chip while it receives (the port hears itself when both ways are on), the port opened
 * and closed 50 times with a look at ir:rst (ZL, ZR, C-stick) after each, packets sent by os_ir.c. Then it listens for a DS: 0x56 is a
 * game that searches, answered with "ask" (0xFA), and 0xF8 is its "agree".
 * A: answers or only listens. X: calls too (0x56 every 100 ms). START: end. Log: sdmc:/nds2cia/ir_probe.txt (lengths, types, times). */
#include <3ds.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

int os_ir_send(const void *data, unsigned size);
int os_ir_recv(void *buf, unsigned max);
void os_ir_close(void);

static FILE *log_file;
static u64 begin;

void nds_log(const char *fmt, ...) {
    char line[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    printf("%s\n", line);
    if (log_file) { fprintf(log_file, "%7lu %s\n", (unsigned long)(osGetTime() - begin), line); fflush(log_file); }
}

/* does ir:rst still write its samples? It does every few ms, pressed or not */
static int irrst_runs(void) {
    if (!irrstSharedMem) return 0;
    u64 a = *(vu64 *)irrstSharedMem;
    for (int i = 0; i < 20; i++) {
        svcSleepThread(10000000);
        if (*(vu64 *)irrstSharedMem != a) return 1;
    }
    return 0;
}

static u8 *ring;
#define RING 0x1000

static void open_close(void) {
    int good = 0, alive = 0;
    Result bad = 0;
    for (int i = 0; i < 50; i++) {
        u32 n;
        Result r = iruInit((u32 *)ring, RING);
        if (R_SUCCEEDED(r)) {
            r = IRU_SetBitRate(3);
            if (R_SUCCEEDED(r)) r = IRU_StartRecvTransfer(RING, 1);
            svcSleepThread(5000000);
            IRU_WaitRecvTransfer(&n);
            iruExit();
        }
        if (R_SUCCEEDED(r)) good++;
        else bad = r;
        alive += irrst_runs();
    }
    nds_log("opened and closed: %d of 50, last error %lx; ir:rst went on after %d of 50", good, (unsigned long)bad, alive);
}

static int since(u64 t) { return (int)((svcGetSystemTick() - t) * 1000000 / SYSCLOCK_ARM11); }

/* ---- the chip itself (an SC16IS750: NXP's data sheet), through i2c::IR, device 13; the register number is shifted by 3 */
static Handle i2c;
/* i2c::IR has one session, held by the system's infrared module: asking for another waits for ever. Luma3DS's own system call 0xB0,
 * operation 0, gives a handle to the session there is. */
static Result __attribute__((naked, noinline)) session_share(u32 operation, Handle *out, const char *name) {
    __asm__ volatile("svc 0xB0\n bx lr");
}
static Result reg_write(unsigned reg, unsigned v) {
    u32 *c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(5, 3, 0), c[1] = 13, c[2] = reg << 3, c[3] = v;
    Result r = svcSendSyncRequest(i2c);
    return R_FAILED(r) ? r : (Result)c[1];
}
static unsigned reg_read(unsigned reg) {
    u32 *c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(9, 2, 0), c[1] = 13, c[2] = reg << 3;
    Result r = svcSendSyncRequest(i2c);
    if (R_SUCCEEDED(r)) r = (Result)c[1];
    return R_FAILED(r) ? 0xF00 : c[2] & 0xFF;
}
static Result fifo_write(const u8 *p, unsigned n) {
    u32 *c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(0xB, 3, 2), c[1] = 13, c[2] = 0, c[3] = n, c[4] = IPC_Desc_StaticBuffer(n, 1), c[5] = (u32)p;
    Result r = svcSendSyncRequest(i2c);
    return R_FAILED(r) ? r : (Result)c[1];
}
static Result fifo_read(u8 *p, unsigned n) {
    u32 *c = getThreadCommandBuffer(), *b = getThreadStaticBuffers(), keep[2] = {b[0], b[1]};
    c[0] = IPC_MakeHeader(0xD, 3, 0), c[1] = 13, c[2] = 0, c[3] = n;
    b[0] = IPC_Desc_StaticBuffer(n, 0), b[1] = (u32)p;
    Result r = svcSendSyncRequest(i2c);
    b[0] = keep[0], b[1] = keep[1];
    return R_FAILED(r) ? r : (Result)c[1];
}
static void chip_show(const char *when) {
    static const u8 regs[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 14, 15};
    char t[100];
    int n = 0;
    for (unsigned i = 0; i < sizeof regs; i++) n += snprintf(t + n, sizeof t - n, " %x:%02x", regs[i], reg_read(regs[i]));
    nds_log("chip, %s:%s", when, t);
}
static void chip_direct(void *arg) {
    (void)arg;
    static const int sizes[] = {1, 4, 64, 65, 82, 128, 181};
    static u8 data[184], got[256];
    u32 n;
    Result r = session_share(0, &i2c, "i2c::IR");
    nds_log("i2c::IR: %lx", (unsigned long)r);
    if (R_FAILED(r)) return;
    r = iruInit((u32 *)ring, RING);
    IRU_SetBitRate(3);
    chip_show("open");
    IRU_StartRecvTransfer(RING, 1);
    chip_show("receiving");
    IRU_WaitRecvTransfer(&n);
    chip_show("receiving ended");
    unsigned ier = reg_read(1), lcr = reg_read(3), mcr = reg_read(4), efcr = reg_read(15);
    u64 t = svcGetSystemTick();
    reg_write(1, 0);                          /* no interrupts: the system's module sees nothing of this */
    nds_log("one register: %d us", since(t));
    reg_write(3, 0x80);
    unsigned low = reg_read(0), high = reg_read(1);
    reg_write(3, 0xBF);
    unsigned efr = reg_read(2);
    reg_write(2, efr | 0x10);                 /* or MCR's upper bits do not take */
    reg_write(3, 3);                          /* 8 bits, no parity, 1 stop */
    nds_log("divisor %x %x, EFR %x", low, high, efr);
    reg_write(4, 0x40);                       /* IrDA */
    reg_write(11, 0);                         /* pin 0: 0 while the system receives */
    reg_write(15, 0);                         /* both ways on */
    svcSleepThread(1000000);
    reg_write(2, 7);                          /* FIFOs on and empty */
    chip_show("set up");
    for (unsigned k = 0; k < sizeof sizes / sizeof *sizes; k++) {
        int size = sizes[k], least = 1 << 30, most = 0, wrong = 0, heard = 0, same = 0, gaps = 0;
        unsigned line = 0;
        for (int i = 0; i < size; i++) data[i] = (u8)(i * 7 ^ 0x56);
        for (int round = 0; round < 20; round++) {
            int put = 0, have = 0;
            t = svcGetSystemTick();
            while (since(t) < 60000) {
                unsigned room = reg_read(8);
                if (put && put < size && room == 64) gaps++; /* ran dry in the middle */
                if (put < size && room && room <= 64) {
                    int part = size - put < (int)room ? size - put : (int)room;
                    if (R_FAILED(fifo_write(data + put, part))) wrong++;
                    put += part;
                }
                unsigned l = reg_read(5);
                line |= l;
                unsigned waiting = reg_read(9);
                if (waiting && waiting <= 64 && have + waiting <= sizeof got) { if (R_FAILED(fifo_read(got + have, waiting))) wrong++; have += waiting; }
                if (put == size && (l & 0x40)) break;
            }
            int us = since(t);
            if (us < least) least = us;
            if (us > most) most = us;
            svcSleepThread(3000000);
            unsigned waiting = reg_read(9);
            if (waiting && waiting <= 64 && have + waiting <= sizeof got) { fifo_read(got + have, waiting); have += waiting; }
            heard += have;
            for (int i = 0; i < have && i < size; i++) same += got[i] == data[i];
        }
        nds_log("direct, %d bytes, %d us on the air, 20 times: %d..%d us, %d errors, ran dry %d; heard %d, %d right, line status %02x", size,
                (int)(size * 10 * 1000 / 115.2), least, most, wrong, gaps, heard, same, line);
    }
    reg_write(2, 7);
    reg_write(15, efcr), reg_write(11, 1), reg_write(4, mcr);
    reg_write(3, 0xBF), reg_write(2, efr), reg_write(3, lcr), reg_write(1, ier);
    chip_show("put back");
    iruExit();
    svcCloseHandle(i2c);
}

static unsigned link_sum(const u8 *p, int n) { /* IR.md; the sum's own two bytes count as 0 */
    unsigned s = 0x80;
    for (int i = 0; i < n; i++) if (i != 2 && i != 3) s += i & 1 ? p[i] : p[i] << 8;
    s = (s & 0xFFFF) + (s >> 16);
    return (s + (s >> 16)) & 0xFFFF;
}

int main(void) {
    gfxInitDefault();
    consoleInit(GFX_TOP, 0);
    log_file = fopen("sdmc:/nds2cia/ir_probe.txt", "w");
    begin = osGetTime();
    Result r = irrstInit();
    nds_log("infrared probe; ir:rst %lx, %s", (unsigned long)r, irrst_runs() ? "runs" : "does not run");
    ring = memalign(0x1000, RING);
    Thread t = threadCreate(chip_direct, 0, 0x4000, 0x2F, -2, false); /* may wait for ever: this program must still end */
    if (!t || threadJoin(t, 30000000000ull)) nds_log("the chip's checks did not end");
    open_close();
    os_ir_send(ring, 1); /* opens the port; then the length of the games' data */
    svcSleepThread(300000000);
    u8 data[82];
    for (unsigned i = 0; i < sizeof data; i++) data[i] = (u8)i;
    for (int i = 0; i < 50; i++) { os_ir_send(data, sizeof data); svcSleepThread(30000000); }
    nds_log("50 packets of 82 bytes sent by os_ir.c: no line above, no error");
    nds_log("now listening. A: answer on/off, X: call, START: end");
    int answer = 1, call = 0, packets = 0, agreed = 0;
    u64 called = 0, shown = 0;
    while (aptMainLoop()) {
        hidScanInput();
        irrstScanInput();
        u32 down = hidKeysDown(), held = irrstKeysHeld();
        static u32 before;
        circlePosition c;
        irrstCstickRead(&c);
        if ((held ^ before) & (KEY_ZL | KEY_ZR)) nds_log("ZL %d ZR %d", !!(held & KEY_ZL), !!(held & KEY_ZR));
        before = held;
        static int far;
        int out = c.dx * c.dx + c.dy * c.dy > 50 * 50;
        if (out != far) nds_log("C-stick %d %d", c.dx, c.dy);
        far = out;
        if (down & KEY_START) break;
        if (down & KEY_A) nds_log("%s", (answer = !answer) ? "answers" : "only listens");
        if (down & KEY_X) nds_log("%s", (call = !call) ? "calls" : "does not call");
        if (call && osGetTime() - called > 100) {
            u8 b = 0xFC ^ 0xAA;
            called = osGetTime();
            os_ir_send(&b, 1);
        }
        u8 p[184];
        int n = os_ir_recv(p, sizeof p);
        if (n > 0) {
            for (int i = 0; i < n; i++) p[i] ^= 0xAA;
            int good = n == 1 ? p[0] == 0xFC : n >= 4 && link_sum(p, n) == (unsigned)(p[2] | p[3] << 8);
            packets++;
            nds_log("heard %d bytes, type %02x%s", n, p[0], good ? "" : ", damaged");
            if (good && answer && n == 1) {
                u8 a[4] = {0xFA, 3, 0, 0};
                unsigned s = link_sum(a, 4);
                a[2] = (u8)s, a[3] = (u8)(s >> 8);
                for (int i = 0; i < 4; i++) a[i] ^= 0xAA;
                os_ir_send(a, 4);
            }
            if (good && p[0] == 0xF8) nds_log("AGREED (%d): first contact", ++agreed);
        }
        if (osGetTime() - shown > 10000) { shown = osGetTime(); nds_log("%d packets heard, %d agreed", packets, agreed); }
        svcSleepThread(4000000);
    }
    os_ir_close();
    nds_log("end: %d packets, %d agreed; ir:rst %s", packets, agreed, irrst_runs() ? "runs" : "STOPPED");
    if (log_file) fclose(log_file);
    irrstExit();
    gfxExit();
    return 0;
}
