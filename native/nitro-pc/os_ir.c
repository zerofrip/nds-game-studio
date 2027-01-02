/* The infrared port of the 3DS (os.h os_ir_*). The other platforms have none.
 *
 * The port is a UART with 64-byte FIFOs (NXP SC16IS750, public data sheet) on the I2C bus. The system's service ir:u drives it, but its
 * sending stops for good in many packets of more than 64 bytes (seen on a New 3DS, IR.md), and the games' packets are longer. So
 * ir:u only powers and reserves the port; the bytes go to the chip itself through i2c::IR. That service has one session, held by the
 * system's infrared module: Luma3DS's system call 0xB0 gives a handle to it. The two do not disturb each other: the module leaves the
 * chip alone while ir:u has no transfer under way, and ZL, ZR and the C-stick (ir:rst) are another device on the same session.
 *
 * A thread of its own opens the port at the first packet and closes it after some seconds without a call: the game's side only leaves
 * a packet or takes one, and never waits. */
#ifdef __3DS__
#include <3ds.h>
#include <malloc.h>
#include <string.h>

#define PACKET 184
#define RATE 3            /* ir:u's number for 115200 bits per second */
#define IDLE 5000         /* ms without a call: the port is closed */
#define SILENCE 1500      /* us without a byte: the packet is over (a byte takes 87) */
#define FIFO 64

#define CHIP 13           /* device number on the bus */
enum { DATA = 0, IRQS = 1, FIFOS = 2, LINE = 3, MODEM = 4, STATUS = 5, TX_ROOM = 8, RX_COUNT = 9, PINS = 11, WAYS = 15 };
#define WAYS_SEND 2       /* the receiver is off */
#define WAYS_RECEIVE 4    /* the transmitter is off */

void nds_log(const char *fmt, ...);

static u8 *shared;        /* ir:u wants memory to share, and never gets to use it */
static LightLock lock = 1; /* the two packets. 1: free (LightLock_Init) */
static LightLock gate = 1; /* the thread's start and end */
static u8 in[PACKET], out[PACKET], part[PACKET];
static volatile unsigned in_len;
static unsigned out_len, part_len;
static u64 part_at;       /* tick of the last byte of the packet coming in */
static volatile int stop, running;
static volatile u64 used; /* ms */
static u64 tried;
static unsigned sent, gaps, heard; /* packets; gaps: sent with a silence inside */
static Handle wake, bus;
static Thread thread;

static Result __attribute__((naked, noinline)) session_share(u32 operation, Handle *h, const char *name) {
    __asm__ volatile("svc 0xB0\n bx lr");
}

static Result reg_write(unsigned reg, unsigned v) {
    u32 *c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(5, 3, 0), c[1] = CHIP, c[2] = reg << 3, c[3] = v;
    Result r = svcSendSyncRequest(bus);
    return R_FAILED(r) ? r : (Result)c[1];
}

static int reg_read(unsigned reg) { /* -1: no answer */
    u32 *c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(9, 2, 0), c[1] = CHIP, c[2] = reg << 3;
    Result r = svcSendSyncRequest(bus);
    return R_FAILED(r) || R_FAILED((Result)c[1]) ? -1 : (int)(c[2] & 0xFF);
}

static Result fifo_write(const u8 *p, unsigned n) {
    u32 *c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(0xB, 3, 2), c[1] = CHIP, c[2] = DATA << 3, c[3] = n;
    c[4] = IPC_Desc_StaticBuffer(n, 1), c[5] = (u32)p;
    Result r = svcSendSyncRequest(bus);
    return R_FAILED(r) ? r : (Result)c[1];
}

static Result fifo_read(u8 *p, unsigned n) {
    u32 *c = getThreadCommandBuffer(), *b = getThreadStaticBuffers(), keep[2] = {b[0], b[1]};
    c[0] = IPC_MakeHeader(0xD, 3, 0), c[1] = CHIP, c[2] = DATA << 3, c[3] = n;
    b[0] = IPC_Desc_StaticBuffer(n, 0), b[1] = (u32)p;
    Result r = svcSendSyncRequest(bus);
    b[0] = keep[0], b[1] = keep[1];
    return R_FAILED(r) ? r : (Result)c[1];
}

/* The speed (115200) and the infrared mode are the ones ir:u left. */
static void chip_on(void) {
    reg_write(IRQS, 0);   /* the system's module sees nothing of this */
    reg_write(PINS, 0);   /* the transceiver's power: 1 is off */
    reg_write(FIFOS, 7);  /* on, and empty */
    reg_write(WAYS, WAYS_RECEIVE);
    part_len = 0;
}
static void chip_off(void) { /* as ir:u leaves it between two transfers */
    reg_write(WAYS, WAYS_SEND | WAYS_RECEIVE);
    reg_write(FIFOS, 7);
    reg_write(PINS, 1);
    reg_write(IRQS, 0x10);
}

static u32 since(u64 tick) { return (u32)((svcGetSystemTick() - tick) * 1000000 / SYSCLOCK_ARM11); }

static void receive(void) {
    int n = reg_read(RX_COUNT);
    if (n > 0 && n <= FIFO) {
        u8 now[FIFO];
        if (R_FAILED(fifo_read(now, (unsigned)n))) return;
        for (int i = 0; i < n && part_len < PACKET; i++) part[part_len++] = now[i];
        part_at = svcGetSystemTick();
    } else if (part_len && since(part_at) > SILENCE) {
        LightLock_Lock(&lock);
        memcpy(in, part, part_len);
        in_len = part_len;
        heard++;
        LightLock_Unlock(&lock);
        part_len = 0;
    }
}

static void transmit(const u8 *data, unsigned n) {
    u64 begin = svcGetSystemTick();
    unsigned put = 0, gap = 0;
    reg_write(WAYS, WAYS_SEND);
    while (since(begin) < 60000) {
        int room = put < n ? reg_read(TX_ROOM) : 0;
        if (put < n && room >= FIFO / 4) { /* never empty before the end: a silence would end the packet for the other side */
            if (put && room == FIFO) gap = 1;
            unsigned k = n - put < (unsigned)room ? n - put : (unsigned)room;
            if (R_FAILED(fifo_write(data + put, k))) break;
            put += k;
        } else if (put == n && (reg_read(STATUS) & 0x40)) break; /* the last bit is out */
        else svcSleepThread(200000);
    }
    if (put < n || since(begin) >= 60000) nds_log("ir: a packet of %u bytes was not sent", n);
    sent++, gaps += gap;
    reg_write(WAYS, WAYS_RECEIVE);
    part_len = 0;
}

static void ir_thread(void *arg) {
    (void)arg;
    Result r = iruInit((u32 *)shared, 0x1000);
    if (R_FAILED(r)) nds_log("ir: the port does not open, %x", (unsigned)r);
    else {
        r = IRU_SetBitRate(RATE);
        if (R_SUCCEEDED(r)) r = session_share(0, &bus, "i2c::IR");
        if (R_FAILED(r) || reg_read(LINE) != 3) nds_log("ir: no way to the port's chip, %x", (unsigned)r); /* 3: 8 bits, no parity */
        else {
            chip_on();
            for (u32 turn = 1; !stop && osGetTime() - used < IDLE; turn++) {
                u8 now[PACKET];
                LightLock_Lock(&lock);
                unsigned n = out_len;
                memcpy(now, out, n);
                out_len = 0;
                LightLock_Unlock(&lock);
                if (n) transmit(now, n);
                receive();
                if (turn % 64 == 0 && reg_read(PINS) & 1) chip_on(); /* the console slept: the system turned the port off */
                svcWaitSynchronization(wake, part_len ? 700000 : 2000000); /* the FIFO fills up in 5.5 ms */
            }
            chip_off();
            nds_log("ir: port closed; %u packets sent, %u with a gap, %u heard", sent, gaps, heard);
        }
        if (bus) svcCloseHandle(bus);
        bus = 0;
        iruExit();
    }
    running = 0;
}

static int thread_start(void) {
    if (!shared && !(shared = memalign(0x1000, 0x1000))) return 0;
    if (!wake && R_FAILED(svcCreateEvent(&wake, RESET_ONESHOT))) { wake = 0; return 0; }
    if (thread) { /* the one before has ended by itself */
        threadJoin(thread, U64_MAX);
        threadFree(thread);
    }
    /* one level above the game's threads, which do not give way by themselves: it only ever works for a moment */
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    in_len = out_len = 0;
    running = 1;
    for (int core = 2; core >= 0; core -= 2)
        if ((thread = threadCreate(ir_thread, 0, 0x4000, prio > 0x19 ? prio - 1 : prio, core, false))) return 1;
    running = 0;
    return 0;
}

static int port_up(void) {
    used = osGetTime();
    if (running) return 1;
    if (stop || (tried && used - tried < 1000)) return 0;
    tried = used;
    LightLock_Lock(&gate);
    int r = !stop && thread_start();
    LightLock_Unlock(&gate);
    return r;
}

int os_ir_send(const void *data, unsigned size) {
    if (!size || size > PACKET || !port_up()) return 0;
    LightLock_Lock(&lock);
    memcpy(out, data, size);
    out_len = size;
    LightLock_Unlock(&lock);
    svcSignalEvent(wake);
    return 1;
}

int os_ir_recv(void *buf, unsigned max) {
    if (!port_up()) return -1;
    LightLock_Lock(&lock);
    unsigned n = in_len < max ? in_len : max;
    memcpy(buf, in, n);
    in_len = 0;
    LightLock_Unlock(&lock);
    return n ? (int)n : -1;
}

int os_ir_waiting(void) { return in_len != 0; }

void os_ir_close(void) {
    stop = 1; /* for good: the program ends */
    LightLock_Lock(&gate);
    if (thread) {
        svcSignalEvent(wake);
        if (!threadJoin(thread, 1000000000ull)) { /* else it is stuck in the system */
            threadFree(thread);
            thread = 0;
        }
    }
    LightLock_Unlock(&gate);
}
#else
int os_ir_send(const void *data, unsigned size) { (void)data, (void)size; return 0; }
int os_ir_recv(void *buf, unsigned max) { (void)buf, (void)max; return -1; }
int os_ir_waiting(void) { return 0; }
void os_ir_close(void) {}
#endif
