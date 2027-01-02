/* System layer for the Nintendo 3DS (libctru, devkitARM): everything the runtime asks of the platform (os.h).
 *
 * Memory: DS address = host address (nds_mem = 0). The 3DS cannot reserve a 4 GB window, but a process can mirror heap
 * pages to fixed addresses below 0x08000000 with svcControlProcessMemory(MEMOP_MAP) (checked on a New 3DS: 0x02000000,
 * 0x04000000, code runs there). The source pages lose their access rights while mapped: only the mirror is used.
 * Requests for an address at or above 0x08000000 (the runtime's thread stacks, DS 0x20000000 and up) get ordinary heap
 * memory: they are not DS memory, the translated code only needs them above 0x01000000 (IS_IO in arm2c.py).
 *
 * The launcher's part: on the PC the runtime writes its frames to shared memory (--shm) and reads key packets on
 * standard input (--pipe). Here a thread of this file plays the launcher: at each VBlank it copies the last finished
 * frames to the two screens and sends the 3DS buttons and the touch screen as 16-byte packets (present.c input_thread).
 *
 * Arguments: sdmc:/nds2cia/args_<game code>.txt (each game its own), else sdmc:/nds2cia/args.txt; one argument per line,
 * the first is the ROM. Log: sdmc:/nds2cia/log.txt. */
#ifdef __3DS__ /* native_build.py compiles every common source on the PC: nothing there */
#include <3ds.h>
#include <stdarg.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

/* libctru's u32/s32 are (unsigned) long, nitro.h's are (unsigned) int (the same on ARM): nitro.h's names are renamed here */
#define u8 nds_u8
#define s8 nds_s8
#define u16 nds_u16
#define s16 nds_s16
#define u32 nds_u32
#define s32 nds_s32
#define u64 nds_u64
#define s64 nds_s64
#include "nitro.h"
#include "os.h"

#define LOG_PATH "sdmc:/nds2cia/log.txt"
#define ARGS_PATH "sdmc:/nds2cia/args.txt"
/* the game code, from the tables nds2cia generates with the game (weak: 0 in a build without it) */
extern const char nds2cia_game[] __attribute__((weak));

static FILE *log_file;
static unsigned long big_failed; /* bytes of BIG buffers that could not be allocated (big_alloc_all) */
static void big_alloc_all(void);
static unsigned long big_linear, big_heap; /* bytes of BIG buffers in the linear heap and in the heap, for the log */
static Handle rom_handle; /* ROM read on demand (os_rom_open), through rom_cache */
static char rom_path[256];
static u32 rom_size;
static LightLock rom_lock; /* the game thread and the card interrupt path */
static LightLock unclosed_lock; /* net_close */
static LightLock log_lock; /* os_stderr_write runs on every thread; os_exit closes the file */
static Handle proc;

/* libctru splits the free application memory half and half between the heap and the linear heap by default; the linear
 * heap only holds the framebuffers and the sound buffers here, the DS memory and the ROM go to the heap */
#define LINEAR_HEAP (8u << 20)
uint32_t __ctru_linear_heap_size = LINEAR_HEAP;
extern uint32_t __ctru_heap_size;

/* libctru's __system_allocateHeaps (weak) with the application heap capped at the heap area (0x08000000-0x0E000000, 96 MB),
 * as newer libctru does: the installed one asks for all the free memory minus the linear heap, which fails (svcBreak) once
 * the program image is small enough to leave more than 96 MB (SM64DS since the BIG buffers left the image, nitro.h).
 * What is left over goes to the linear heap. */
extern char *fake_heap_start, *fake_heap_end;
extern uint32_t __ctru_heap, __ctru_linear_heap;
void __system_allocateHeaps(void) {
    Handle reslimit = 0;
    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) svcBreak(USERBREAK_PANIC);
    int64_t max_commit = 0, cur_commit = 0;
    ResourceLimitType type = RESLIMIT_COMMIT;
    svcGetResourceLimitLimitValues(&max_commit, reslimit, &type, 1);
    svcGetResourceLimitCurrentValues(&cur_commit, reslimit, &type, 1);
    svcCloseHandle(reslimit);
    uint32_t remaining = (uint32_t)(max_commit - cur_commit) & ~0xFFFu;
    if (remaining < __ctru_linear_heap_size) svcBreak(USERBREAK_PANIC);
    uint32_t heap = remaining - __ctru_linear_heap_size;
    if (heap > OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN) heap = OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN;
    __ctru_heap_size = heap;
    __ctru_linear_heap_size = remaining - heap;
    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0, heap, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + heap;
}

/* ------------------------------------------------------------------ launcher thread (frames out, keys in) */
static void launcher_thread(void *arg);
static Thread launcher;
static Handle game_thread; /* the main thread, which runs the game */
static LightEvent in_event; /* input packets waiting for present.c's input thread */
/* nds_3ds_scale (per game; "--scale" and the number on the next line of the arguments file win): the DS picture on
 * the 3DS screens. 0: as it is, 256x192 in the middle; 1 and 2: 1.25 times as large, 320x240 (the full height, the
 * bottom screen exactly), 1 by the nearest pixel, 2 sharp (gx3d_pica.c), 3 as 2 with the 3D drawn at the screens' own size.
 * The touch screen follows. */
extern const u32 nds_3ds_scale;
int os_screen_scale;

void nds_start(void);
static int is_restarted(void);
int main(void) {
    osSetSpeedupEnable(true); /* New 3DS: 804 MHz and the L2 cache */
    APT_SetAppCpuTimeLimit(80); /* core 1 for helper threads */
    gfxInitDefault();
    gfxSetDoubleBuffering(GFX_TOP, false);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    mkdir("sdmc:/nds2cia", 0777);
    LightLock_Init(&log_lock);
    LightLock_Init(&unclosed_lock);
    log_file = fopen(LOG_PATH, is_restarted() ? "a" : "w"); /* a soft reset goes on in the same log */
    svcDuplicateHandle(&proc, CUR_PROCESS_HANDLE);
    if (log_file) fprintf(log_file, "nds2cia: heap %lu KB, linear heap %lu KB, application memory %lu KB\n",
                          __ctru_heap_size >> 10, __ctru_linear_heap_size >> 10, osGetMemRegionSize(MEMREGION_APPLICATION) >> 10);
    big_alloc_all();
    if (log_file) fprintf(log_file, "nds2cia: runtime buffers %lu KB in the linear heap, %lu KB in the heap\n", big_linear >> 10, big_heap >> 10);
    if (big_failed) {
        if (log_file) fprintf(log_file, "nds2cia: not enough memory for the runtime's buffers (%lu KB asked)\n", big_failed >> 10);
        if (log_file) fclose(log_file);
        gfxExit();
        return 3;
    }
    LightLock_Init(&rom_lock);
    LightEvent_Init(&in_event, RESET_ONESHOT);
    int32_t prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    svcDuplicateHandle(&game_thread, CUR_THREAD_HANDLE); /* os_exit lowers it when another thread ends the process */
    const char *av[32];
    int ac = os_get_args(av, 32); /* read once, kept: nds_start gets the same */
    os_screen_scale = (int)nds_3ds_scale;
    for (int i = 1; i + 1 < ac; i++)
        if (!strcmp(av[i], "--scale")) os_screen_scale = av[i + 1][0] && !av[i + 1][1] ? av[i + 1][0] - '0' : -1;
    if (os_screen_scale < 0 || os_screen_scale > 3) os_screen_scale = 0;
    launcher = threadCreate(launcher_thread, 0, 0x8000, prio - 1, 0, false); /* above the game, on its core: VBlank-paced; joined at exit */
    nds_start();
    return 3;
}

/* ------------------------------------------------------------------ memory */
/* BIG buffers (nitro.h): the constructors only register them; main allocates them, largest first, once every static
 * initialisation is done (libctru's linear pool is a C++ static that a constructor running before it would see reset).
 * They go to the linear heap while it keeps its LINEAR_HEAP for the GPU and the sound, else to the heap: once the heap is
 * at its 96 MB cap, the rest of the free memory is in the linear heap (__system_allocateHeaps), and the other users of the
 * heap (DS memory, ROM, 3D texture arena) need what the heap had before the buffers left the program image. */
#define BIG_MAX 32
static struct { void **p; u32 size; } big[BIG_MAX];
static int big_n;

void os_big_register(void **p, u32 size) {
    if (big_n < BIG_MAX) big[big_n].p = p, big[big_n++].size = size;
    else big_failed += size;
}

static void big_alloc_all(void) {
    for (int i = 0; i < big_n; i++) {
        int m = i;
        for (int j = i + 1; j < big_n; j++)
            if (big[j].size > big[m].size) m = j;
        void **p = big[m].p;
        u32 size = big[m].size;
        big[m] = big[i];
        void *q = 0;
        if (linearSpaceFree() >= size + LINEAR_HEAP) q = linearMemAlign(size, 0x1000);
        if (q) big_linear += size;
        else if ((q = memalign(0x1000, size))) big_heap += size;
        if (q) memset(q, 0, size);
        else big_failed += size;
        *p = q;
    }
}

#define MIRROR_LIMIT 0x08000000u

void *os_mem_alloc(void *want, u32 size) {
    if (!size) size = 1;
    u32 pages = (size + 0xFFF) & ~0xFFFu;
    if (want && (u32)want < MIRROR_LIMIT) {
        u32 at = (u32)want & ~0xFFFu, end = ((u32)want + size + 0xFFF) & ~0xFFFu;
        void *src = memalign(0x1000, end - at);
        if (!src) return 0;
        memset(src, 0, end - at);
        if (R_FAILED(svcControlProcessMemory(proc, at, (u32)src, end - at, MEMOP_MAP, MEMPERM_READ | MEMPERM_WRITE))) {
            free(src);
            return 0;
        }
        return want; /* src stays allocated for good: it backs the mirror */
    }
    void *p = memalign(0x1000, pages);
    static int told; /* once: a stack is tried at 512 addresses (core.c) */
    if (!p && !told++) nds_log("nds2cia: heap full, %u KB asked, %u KB used", (u32)(pages >> 10), (u32)mallinfo().uordblks >> 10);
    if (p) memset(p, 0, pages);
    return p;
}

void *os_mem_window(void) { return 0; } /* not used: nds_mem = 0 (core.c, __3DS__) */

void os_mem_protect(void *p, u32 size, int prot) {
    u32 a = (u32)p & ~0xFFFu, end = ((u32)p + size + 0xFFF) & ~0xFFFu;
    svcControlProcessMemory(proc, a, 0, end - a, MEMOP_PROT, prot == OS_RW ? MEMPERM_READ | MEMPERM_WRITE : 0);
}

/* ------------------------------------------------------------------ watchdog
 * Where the game thread (the main thread: threadGetCurrent() is 0 there) waits in this file, for the launcher thread's
 * report when the game's frames stop. */
static const char *volatile game_where = "game code";
static volatile u32 game_calls;
/* Exit: libctru's exit() frees the heaps (the linear heap too) and goes back to the Homebrew Launcher in this same
 * process, while the runtime's threads still run: the game thread (only lowered in priority) and the render thread
 * then wrote into freed memory (data aborts after the exit keys, seen on Super Mario 64 DS: the 3D polygon list, a
 * 128 KB copy into the linear heap). Once os_exit has begun, every thread but the exiting one stops at its next wait
 * in this file and sleeps; os_exit waits for them (a thread blocked in a wait writes nothing).
 * Not in the waits inside a frame (os_event_wait_frame): the render thread holds the GPU there, and stopped there it
 * never gave it back, so that the exit left the graphics open (9 of 12 exits of Pokemon Black 2 from its title). It
 * ends its frame and stops before the next one; the drawing threads that help it must go on for that. */
static volatile int park_all;
static volatile u32 parked, game_parked;
static Thread exit_thread;
static void park_check(void) {
    if (!park_all || threadGetCurrent() == exit_thread) return;
    if (!threadGetCurrent()) game_parked = 1;
    __atomic_add_fetch(&parked, 1, __ATOMIC_SEQ_CST);
    for (;;) svcSleepThread(1000000000);
}
#define GAME_AT(s) do { park_check(); if (!threadGetCurrent()) { game_where = (s); game_calls++; } } while (0)

/* ------------------------------------------------------------------ files */
static void *file_load(const char *path, u32 *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *data = n > 0 ? os_mem_alloc(0, (u32)n) : 0;
    if (!data) { fclose(f); return 0; }
    u32 got = 0;
    while (got < (u32)n) {
        size_t r = fread(data + got, 1, (u32)n - got > 0x100000 ? 0x100000 : (u32)n - got, f);
        if (!r) break;
        got += r;
    }
    fclose(f);
    *size = got;
    return data;
}

void *os_file_load(const char *path, u32 *size) {
    GAME_AT("os_file_load");
    void *r = file_load(path, size);
    GAME_AT("game code");
    return r;
}

u32 os_file_read(const char *path, void *buf, u32 max) {
    GAME_AT("os_file_read");
    FILE *f = fopen(path, "rb");
    u32 got = (u32)-1;
    if (f) {
        got = fread(buf, 1, max, f);
        fclose(f);
    }
    GAME_AT("game code");
    return got;
}

/* ROM too big for memory (core.c load_file): opened on the first read, kept open */
u32 os_rom_open(const char *path) {
    struct stat st;
    if (stat(path, &st) || st.st_size <= 0 || (unsigned long long)st.st_size > 0xFFFFFFFFull) return 0;
    snprintf(rom_path, sizeof rom_path, "%s", path);
    rom_size = (u32)st.st_size;
    return (u32)st.st_size;
}

/* The reads go through a cache of ROM_BLOCKS blocks of ROM_BLOCK bytes (least recently used one replaced), read with
 * FSFILE_Read at an offset: through stdio every seek dropped the buffer and refilled 64 KB, about 13 ms for each of the
 * 0x200-byte reads of Pokemon Black 2's title music; its stream thread then took nearly all the game's time and the
 * main loop, which runs the fade-in, hardly ran (black title screen). Reads of a block or more go straight to dst. */
#define ROM_BLOCK 0x8000u
#define ROM_BLOCKS 16
static u8 *rom_cache;
static u32 rom_tag[ROM_BLOCKS], rom_used[ROM_BLOCKS], rom_clock; /* tag: block number + 1, 0 = empty */

static void rom_file_read(void *dst, u32 pos, u32 size) {
    uint32_t got = 0;
    Result r = FSFILE_Read(rom_handle, &got, pos, dst, size);
    if (R_FAILED(r) || got != size) nds_fatal("lecture de la rom impossible : %x + %x (%x lus, %x)", pos, size, (u32)got, (u32)r);
}

/* nds_rom_prefetch (Pokemon Black 2): a block read from the SD card takes 7 to 15 ms (up to 30), and the whole game
 * waits for it - on the DS the card is read by DMA while interrupts and other threads go on. Its title music, a stream
 * read 0x200 bytes at a time, then missed a block of the stream buffer now and then (7.8 ms of silence). The block after
 * the one being read is read ahead by a thread of its own, above the game on its core (it mostly waits for the card);
 * a read of a block being read ahead waits for it instead of reading it again. */
extern const u32 nds_rom_prefetch;
static u8 *pf_buf;
static volatile u32 pf_want, pf_busy; /* block number + 1, 0 = none */
static LightEvent pf_go;
static int rom_slot_of(u32 tag) {
    for (int i = 0; i < ROM_BLOCKS; i++)
        if (rom_tag[i] == tag) return i;
    return -1;
}
static int rom_slot_old(void) {
    int old = 0;
    for (int i = 1; i < ROM_BLOCKS; i++)
        if (rom_used[i] < rom_used[old]) old = i;
    return old;
}
static void pf_thread(void *arg) {
    (void)arg;
    for (;;) {
        LightEvent_Wait(&pf_go);
        park_check();
        LightLock_Lock(&rom_lock);
        u32 tag = pf_want;
        pf_want = 0;
        if (!tag || rom_slot_of(tag) >= 0) { LightLock_Unlock(&rom_lock); continue; }
        pf_busy = tag;
        LightLock_Unlock(&rom_lock);
        u32 start = (tag - 1) * ROM_BLOCK, len = rom_size - start < ROM_BLOCK ? rom_size - start : ROM_BLOCK;
        rom_file_read(pf_buf, start, len);
        park_check();
        LightLock_Lock(&rom_lock);
        int slot = rom_slot_old();
        memcpy(rom_cache + slot * ROM_BLOCK, pf_buf, len);
        rom_tag[slot] = tag;
        rom_used[slot] = ++rom_clock;
        pf_busy = 0;
        LightLock_Unlock(&rom_lock);
    }
}

void os_rom_read(void *dst, u32 pos, u32 size) {
    GAME_AT("os_rom_read");
    LightLock_Lock(&rom_lock);
    if (!rom_handle) {
        const char *rel = strncmp(rom_path, "sdmc:", 5) ? 0 : rom_path + 5;
        if (!rel || R_FAILED(FSUSER_OpenFileDirectly(&rom_handle, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, rel),
                                                     FS_OPEN_READ, 0)))
            nds_fatal("rom introuvable : %s", rom_path);
        rom_cache = memalign(0x1000, ROM_BLOCK * ROM_BLOCKS);
        if (!rom_cache) nds_fatal("memoire insuffisante pour le cache de la rom");
        if (nds_rom_prefetch && (pf_buf = memalign(0x1000, ROM_BLOCK))) {
            int32_t prio = 0x30;
            svcGetThreadPriority(&prio, game_thread);
            LightEvent_Init(&pf_go, RESET_ONESHOT);
            if (!threadCreate(pf_thread, 0, 0x4000, prio - 1, 0, true)) pf_buf = 0;
        }
    }
    if ((u64)pos + size > rom_size) nds_fatal("lecture hors de la rom : %x + %x", pos, size);
    u8 *out = dst;
    if (size >= ROM_BLOCK) {
        rom_file_read(out, pos, size);
        size = 0;
    }
    while (size) {
        u32 blk = pos / ROM_BLOCK, at = pos % ROM_BLOCK, n = ROM_BLOCK - at < size ? ROM_BLOCK - at : size;
        int slot = -1, old = 0;
        for (int i = 0; i < ROM_BLOCKS && slot < 0; i++) {
            if (rom_tag[i] == blk + 1) slot = i;
            else if (rom_used[i] < rom_used[old]) old = i;
        }
        if (slot < 0 && pf_buf && pf_busy == blk + 1) { /* nds_rom_prefetch: being read ahead */
            LightLock_Unlock(&rom_lock);
            while (pf_busy == blk + 1) svcSleepThread(200000);
            LightLock_Lock(&rom_lock);
            continue;
        }
        if (slot < 0) {
            slot = old;
            u32 start = blk * ROM_BLOCK, len = rom_size - start < ROM_BLOCK ? rom_size - start : ROM_BLOCK;
            rom_tag[slot] = 0;
            rom_file_read(rom_cache + slot * ROM_BLOCK, start, len);
            rom_tag[slot] = blk + 1;
        }
        rom_used[slot] = ++rom_clock;
        memcpy(out, rom_cache + slot * ROM_BLOCK + at, n);
        if (pf_buf) { /* nds_rom_prefetch: the next block, if not there yet */
            u32 next = blk + 2;
            if ((u64)(next - 1) * ROM_BLOCK < rom_size && pf_busy != next && rom_slot_of(next) < 0) {
                pf_want = next;
                LightEvent_Signal(&pf_go);
            }
        }
        out += n;
        pos += n;
        size -= n;
    }
    LightLock_Unlock(&rom_lock);
    GAME_AT("game code");
}

OsFile os_file_create(const char *path) {
    FILE *f = fopen(path, "wb");
    return f ? (OsFile)f : OS_BAD_FILE;
}
int os_file_write(OsFile f, const void *data, u32 size) { return fwrite(data, 1, size, (FILE *)f) == size ? 0 : -1; }
void os_file_close(OsFile f) { fclose((FILE *)f); }
int os_file_save(const char *path, const void *data, u32 size) {
    OsFile f = os_file_create(path);
    if (f == OS_BAD_FILE) return -1;
    int r = os_file_write(f, data, size);
    os_file_close(f);
    return r;
}

/* ------------------------------------------------------------------ process */
static int audio_open;
static int soc_state; /* soc:U (TCP, below): 0 not tried, 1 open, -1 failed */
static volatile int launcher_stop, exiting;
static void net_watch(void);
static void soc_close(void *arg) { (void)arg; socExit(); }
/* Soft reset: the program starts again. As a 3dsx, the Homebrew Launcher's loader (Rosalina's "hb:ldr" port: command 2 the
 * file to start next, command 3 its arguments) starts this same file with the game's parameter; the title that carries
 * the 3dsx is relaunched by APT. */
#define RESTART_ARG "--reset-param="
extern int __system_argc;
extern char **__system_argv;
static int restarting;
static u32 restart_value;

u32 os_restart_param(void) {
    for (int i = 1; __system_argv && i < __system_argc; i++)
        if (!strncmp(__system_argv[i], RESTART_ARG, sizeof RESTART_ARG - 1))
            return strtoul(__system_argv[i] + sizeof RESTART_ARG - 1, 0, 16);
    return 0;
}

static int is_restarted(void) {
    for (int i = 1; __system_argv && i < __system_argc; i++)
        if (!strncmp(__system_argv[i], RESTART_ARG, sizeof RESTART_ARG - 1)) return 1;
    return 0;
}

static Result hbldr_send(Handle port, u32 command, const void *data, u32 size, u32 buffer) {
    uint32_t *c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(command, 0, 2);
    c[1] = IPC_Desc_StaticBuffer(size, buffer);
    c[2] = (u32)data;
    Result r = svcSendSyncRequest(port);
    return R_FAILED(r) ? r : (Result)c[1];
}

static void restart_prepare(void) {
    if (envIsHomebrew()) {
        static char path[0x400];
        static union { u32 argc; char text[0x400]; } args; /* the count, then the strings one after the other */
        const char *self = __system_argc > 0 && __system_argv ? __system_argv[0] : 0;
        if (!self || strncmp(self, "sdmc:/", 6) || strlen(self) > 0x300) return; /* back to the launcher */
        strcpy(path, self + 5);
        args.argc = 2;
        char *p = args.text + 4;
        strcpy(p, self);
        p += strlen(self) + 1;
        snprintf(p, 32, RESTART_ARG "%08lx", (unsigned long)restart_value);
        Handle port;
        if (R_FAILED(svcConnectToPort(&port, "hb:ldr"))) return;
        Result r = hbldr_send(port, 2, path, strlen(path) + 1, 0);
        if (R_SUCCEEDED(r)) r = hbldr_send(port, 3, args.text, sizeof args, 1);
        svcCloseHandle(port);
        if (R_FAILED(r)) return;
    }
    aptSetChainloaderToSelf();
}

int os_restart(u32 param) {
    restart_value = param;
    restarting = 1;
    os_exit(0);
    return 1;
}

/* After the log's last line: where an exit that leaves the screen black stopped. The file is opened for each line, so that the
 * line is on the SD card whatever comes next. */
static void exit_step(const char *done) {
    FILE *f = fopen(LOG_PATH, "a");
    if (f) { fprintf(f, "exit: %s\n", done); fclose(f); }
}

void os_exit(u32 code) {
    /* one caller only: a second one (another thread failing meanwhile) waits for the process to end */
    if (__atomic_exchange_n(&exiting, 1, __ATOMIC_SEQ_CST)) {
        if (launcher && threadGetCurrent() == launcher) threadExit(0); /* the winner joins this thread: it must end */
        for (;;) svcSleepThread(1000000000);
    }
    /* from another thread (the launcher's key combination, the watchdog's user): the game thread may be spinning on
     * core 0, where it would starve the threads that exit() waits for; it gets the lowest priority first */
    if (threadGetCurrent() && game_thread) svcSetThreadPriority(game_thread, 0x3F);
    /* the other threads stop at their next wait: the game thread first (it starts the frames the others draw), then
     * until no thread has stopped for 100 ms (1 s at most) */
    exit_thread = threadGetCurrent();
    park_all = 1;
    for (int i = 0; i < 50 && exit_thread && !game_parked; i++) svcSleepThread(10000000);
    for (u32 i = 0, last = parked, quiet = 0; i < 100 && quiet < 10; i++) {
        svcSleepThread(10000000);
        if (parked != last) last = parked, quiet = 0;
        else quiet++;
    }
    /* the launcher thread reads HID and writes the framebuffers: it stops for good before they are closed */
    launcher_stop = 1;
    if (launcher && threadGetCurrent() != launcher) threadJoin(launcher, U64_MAX);
    extern void nds_save_flush(void);
    nds_save_flush(); /* the game's last save writes (arm7.c writes the file a second after them) */
    LightLock_Lock(&log_lock);
    FILE *f = log_file;
    log_file = 0;
    LightLock_Unlock(&log_lock);
    if (f) { fprintf(f, restarting ? "restart, parameter %x\n" : "exit %u\n", (unsigned)(restarting ? restart_value : code)); fclose(f); }
    char state[48];
    snprintf(state, sizeof state, "Wi-Fi state %u, soc:U %d", OS_SharedConfig->network_state, soc_state);
    exit_step(state);
    /* Back to the Homebrew Launcher through libctru's exit(), which also closes APT and the other services: ending the
     * process with svcExitProcess alone left the launcher's netloader unable to accept a connection afterwards (checked
     * on a New 3DS). The DSP and the GPU are released first. The game, render and sound threads are still running
     * while exit() closes the services; sound only touches the runtime's memory and the DSP buffers, released by
     * ndspExit before; the render thread's GPU work is ended by pica_exit. */
    if (audio_open) ndspExit();
    exit_step("sound closed");
    os_ir_close();
    if (soc_state > 0) { /* in a thread of its own, for 2 s at most: without the Wi-Fi it may never return */
        Thread t = threadCreate(soc_close, 0, 0x2000, 0x30, -2, false);
        if (t) threadJoin(t, 2000000000ull);
        else socExit();
    }
    exit_step("infrared and network closed");
    int pica_exit(void);
    int drawn = pica_exit();
    if (drawn) gfxExit(); /* gx3d_pica.c: the render thread uses the GPU; still busy, GSP is left to the end of the process */
    if (restarting) restart_prepare();
    exit_step(!drawn ? "the GPU is still busy, graphics left open" : restarting ? "graphics closed, restart" : "graphics closed, back to the launcher");
    exit((int)code);
}

void os_stderr_write(const void *buf, u32 size) {
    LightLock_Lock(&log_lock);
    if (log_file) {
        fwrite(buf, 1, size, log_file);
        fflush(log_file);
    }
    LightLock_Unlock(&log_lock);
}

/* standard input: the packets of the launcher thread */
static u8 in_buf[256];
static volatile u32 in_head, in_tail;

u32 os_stdin_read(void *buf, u32 max) {
    while (in_head == in_tail) LightEvent_Wait(&in_event);
    u32 n = 0;
    while (n < max && in_tail != in_head) {
        ((u8 *)buf)[n++] = in_buf[in_tail % sizeof in_buf];
        in_tail++;
    }
    return n;
}

static void in_push(const void *data, u32 size) {
    /* whole packets only: present.c reads fixed 16-byte packets, a partial one would shift every later packet */
    if (sizeof in_buf - (in_head - in_tail) < size) return; /* full: the reader is behind, drop the packet */
    for (u32 i = 0; i < size; i++) {
        in_buf[in_head % sizeof in_buf] = ((const u8 *)data)[i];
        in_head++;
    }
    LightEvent_Signal(&in_event);
}

int os_get_args(const char **argv, int max) {
    static char text[2048];
    static const char *args[32];
    static int argc;
    if (!argc) {
        args[argc++] = "nds2cia";
        u32 n = (u32)-1;
        if (nds2cia_game) { /* this game's own arguments first: several games on one SD card */
            char path[64];
            snprintf(path, sizeof path, "sdmc:/nds2cia/args_%.8s.txt", nds2cia_game);
            n = os_file_read(path, text, sizeof text - 1);
        }
        if (n == (u32)-1) n = os_file_read(ARGS_PATH, text, sizeof text - 1);
        if (n == (u32)-1) n = 0;
        text[n] = 0;
        for (char *p = text; *p && argc < 28;) {
            char *line = p;
            while (*p && *p != '\n' && *p != '\r') p++;
            if (*p) *p++ = 0;
            if (*line) args[argc++] = line;
        }
        args[argc++] = "--shm";
        args[argc++] = "3ds";
        args[argc++] = "--pipe";
    }
    int n = argc < max ? argc : max;
    for (int i = 0; i < n; i++) argv[i] = args[i];
    return n;
}

void *os_lib_open(const char *path) { return 0; }
void *os_lib_sym(void *lib, const char *name) { return 0; }

/* ------------------------------------------------------------------ threads */
/* the game runs on the main thread (core 0); helper threads go to core 2 (New 3DS), else core 1, else core 0 */
/* Measurement build: the runtime starts its helper threads in this order (sound, input, gfx pool, render); each gets a
 * preferred core, the render thread alone on core 2. Core 1 (the system core) gets up to 80% for the application. */
static int thread_count;
int os_thread_start(OsThreadFn fn, void *arg, u32 stack_size) {
    static const int order[] = {1, 0, 1, 2};
    int want = thread_count < 4 ? order[thread_count] : 2;
    thread_count++;
    int cores[] = {want, 2, 0};
    if (!stack_size) stack_size = 0x10000;
    int32_t prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* the input thread (second) shares core 0 with the game: the kernel does not time-slice threads of one priority,
     * so at the game's priority it would wait for the game to block, which a busy game never does. One level above,
     * it takes each packet as it comes and goes back to waiting (os_stdin_read). */
    if (thread_count == 2) prio--;
    for (int i = 0; i < 3; i++)
        if (threadCreate((ThreadFunc)fn, arg, stack_size, prio, cores[i], true)) {
            char line[64];
            int n = snprintf(line, sizeof line, "nds2cia: thread %p on core %d\n", (void *)fn, cores[i]);
            os_stderr_write(line, n);
            return 1;
        }
    return 0;
}

void os_thread_set_high_priority(void) {
    int32_t prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio > 0x19) svcSetThreadPriority(CUR_THREAD_HANDLE, prio - 1);
}

int os_cpu_count(void) { return 2; }
void os_sleep(u32 ms) {
    GAME_AT("os_sleep");
    svcSleepThread((s64)ms * 1000000);
    GAME_AT("game code");
}
void os_yield(void) {
    GAME_AT("os_yield");
    svcSleepThread(0);
    GAME_AT("game code");
}

OsEvent os_event_create(void) {
    LightEvent *e = malloc(sizeof *e);
    if (e) LightEvent_Init(e, RESET_ONESHOT);
    return e;
}
void os_event_set(OsEvent e) { LightEvent_Signal((LightEvent *)e); }
void os_event_wait(OsEvent e) {
    GAME_AT("os_event_wait");
    LightEvent_Wait((LightEvent *)e);
    GAME_AT("game code");
}
void os_event_wait_frame(OsEvent e) { LightEvent_Wait((LightEvent *)e); }

void os_stack_bounds(uptr *lo, uptr *hi) { *lo = *hi = 0; }
void os_set_stack_bounds(uptr lo, uptr hi) {}
void *os_thread_self(void) { return 0; }
int os_thread_sample(void *thread, uptr *ip, uptr *sp) { *ip = *sp = 0; return 0; }

/* ------------------------------------------------------------------ time */
s64 os_time_freq(void) { return SYSCLOCK_ARM11; }
s64 os_time_now(void) { return (s64)svcGetSystemTick(); }
void os_time_hires(void) {}
void os_local_time(OsTime *t) {
    time_t now = time(0);
    struct tm *tm = gmtime(&now); /* the 3DS clock is local time already */
    t->year = (u32)tm->tm_year + 1900;
    t->month = (u32)tm->tm_mon + 1;
    t->dow = (u32)tm->tm_wday;
    t->day = (u32)tm->tm_mday;
    t->hour = (u32)tm->tm_hour;
    t->minute = (u32)tm->tm_min;
    t->second = (u32)tm->tm_sec;
}

/* ------------------------------------------------------------------ frames (present.c's shared memory) */
/* present.c: header (4096 bytes), then two sets of two screens, MAX_W x MAX_H pixels of 4 bytes (256 x 192 on the 3DS) */
#define SHM_HEADER 4096
#define FRAME_W 256
#define FRAME_H 192
typedef struct { volatile u32 seq, width, height, front, protocol, flags, notice_seq, notice_ms; } ShmHeader;
static u8 *shm;

void *os_shm_open(const char *name) {
    if (!shm) shm = os_mem_alloc(0, SHM_HEADER + 4 * FRAME_W * FRAME_H * 4);
    return shm;
}

/* os_screen_scale: the DS pixel of a screen pixel 1.25 times as large, (4i + 2) / 5 (the nearest one, as the GPU) */
static int scaled(int i) { return (4 * i + 2) / 5; }

/* a 256 x 192 frame (bytes R, G, B, A) to a framebuffer (BGR8, rotated: columns of `height` pixels) */
static void blit(const u32 *src, u8 *fb, int fb_w, int fb_h) {
    if (os_screen_scale) { /* 320x240: one column and row in four is shown twice */
        static u32 row_at[240];
        if (!row_at[239])
            for (int y = 0; y < 240; y++) row_at[y] = (u32)scaled(y) * FRAME_W;
        u8 *col = fb + ((fb_w - 320) / 2 * fb_h + fb_h - 1) * 3;
        for (int x = 0; x < 320; x++, col += fb_h * 3) {
            const u32 *s = src + scaled(x);
            u8 *d = col;
            for (int y = 0; y < 240; y++, d -= 3) {
                u32 c = s[row_at[y]];
                d[0] = (u8)(c >> 16);
                d[1] = (u8)(c >> 8);
                d[2] = (u8)c;
            }
        }
        return;
    }
    int ox = (fb_w - FRAME_W) / 2, oy = (fb_h - FRAME_H) / 2;
    for (int x = 0; x < FRAME_W; x++) {
        u8 *col = fb + ((x + ox) * fb_h + (fb_h - 1 - oy)) * 3;
        const u32 *s = src + x;
        for (int y = 0; y < FRAME_H; y++, s += FRAME_W, col -= 3) {
            u32 c = *s;
            col[0] = (u8)(c >> 16);
            col[1] = (u8)(c >> 8);
            col[2] = (u8)c;
        }
    }
}

static void launcher_thread(void *arg) {
    u32 last_seq = 0, shown = 0;
    u64 since = svcGetSystemTick();
    u16 last[8] = {0xFFFF};
    extern u32 nds_frame;
    extern volatile int pica_stage;
    u32 seen_frame = 0, still = 0, calls_then = 0, pica_seen = 0;
    extern volatile unsigned int pica_shown;
    while (!launcher_stop) {
        gspWaitForVBlank();
        if (launcher_stop) break;
        net_watch();
        /* the game's frames stopped for 3 s: where its thread is, once per stop (again after 10 s) */
        if (nds_frame != seen_frame) {
            seen_frame = nds_frame;
            still = 0;
        } else if (nds_frame && (++still == 180 || still == 780)) { /* frame 0: still loading */
            char line[160];
            int n = snprintf(line, sizeof line, "nds2cia: game frame %lu stopped for %lu s: game thread in %s, %lu calls since, gpu stage %d\n",
                             (unsigned long)nds_frame, (unsigned long)(still / 60), (const char *)game_where,
                             (unsigned long)(game_calls - calls_then), pica_stage);
            os_stderr_write(line, n);
            calls_then = game_calls;
        }
        hidScanInput();
        u32 held = hidKeysHeld();
        if ((held & (KEY_START | KEY_SELECT | KEY_L | KEY_R)) == (KEY_START | KEY_SELECT | KEY_L | KEY_R)) os_exit(0);
        /* the DS key bits 0-11 (A, B, Select, Start, Right, Left, Up, Down, R, L, X, Y) are the 3DS ones; the circle
         * pad works as the d-pad */
        u16 keys = (u16)(held & 0xFFF);
        if (held & KEY_CPAD_RIGHT) keys |= KEY_DRIGHT;
        if (held & KEY_CPAD_LEFT) keys |= KEY_DLEFT;
        if (held & KEY_CPAD_UP) keys |= KEY_DUP;
        if (held & KEY_CPAD_DOWN) keys |= KEY_DDOWN;
        u16 packet[8] = {keys, 0, 0, 0, FRAME_W, 1, 0, 0};
        if (held & KEY_TOUCH) {
            touchPosition t;
            hidTouchRead(&t);
            int x = (int)t.px - (320 - FRAME_W) / 2, y = (int)t.py - (240 - FRAME_H) / 2;
            if (os_screen_scale) x = scaled(t.px), y = scaled(t.py);
            if (x >= 0 && x < FRAME_W && y >= 0 && y < FRAME_H) {
                packet[1] = 1;
                packet[2] = (u16)x;
                packet[3] = (u16)y;
            }
        }
        if (memcmp(packet, last, sizeof packet)) {
            memcpy(last, packet, sizeof packet);
            in_push(packet, sizeof packet);
        }
        /* nds_gpu_compose: the render thread gives its frames to the screens itself (gx3d_pica.c pica_present) */
        if (pica_shown != pica_seen) {
            shown += pica_shown - pica_seen;
            pica_seen = pica_shown;
        } else {
            if (!shm) continue;
            ShmHeader *h = (ShmHeader *)shm;
            if (h->seq == last_seq) continue;
            last_seq = h->seq;
            const u32 *frames = (const u32 *)(shm + SHM_HEADER);
            u32 set = h->front & 1;
            blit(frames + (set * 2 + 0) * FRAME_W * FRAME_H, gfxGetFramebuffer(GFX_TOP, GFX_LEFT, 0, 0), 400, 240);
            blit(frames + (set * 2 + 1) * FRAME_W * FRAME_H, gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, 0, 0), 320, 240);
            gfxFlushBuffers();
            gfxSwapBuffers(); /* single-buffered: presents the framebuffers (needed at least once after gfxInit) */
            shown++;
        }
        u64 now = svcGetSystemTick();
        if (now - since >= 5ull * SYSCLOCK_ARM11) {
            char line[80];
            int n = snprintf(line, sizeof line, "nds2cia: %lu frames shown in %.1f s\n", (unsigned long)shown,
                             (double)(now - since) / SYSCLOCK_ARM11);
            os_stderr_write(line, n);
            shown = 0;
            since = now;
        }
    }
}

/* ------------------------------------------------------------------ TCP (soc:U)
 * Over the 3DS's own Wi-Fi connection (whatever security the access point uses, WPA2 included), as os_posix.c: non-
 * blocking sockets, the host name resolved at once. soc:U starts at the first use (a game that never talks to the
 * network never opens it) and gets a buffer from the heap; os_exit closes it. */
#define SOC_BUF_SIZE 0x80000
/* When the Wi-Fi goes away, a call into the system's network services returns many seconds later or never (seen on a New
 * 3DS: the thread inside one, and then the exit, hung). The state is therefore read from the page the system shares with
 * every program, and soc:U is called only while it says "connected", and not in the first 3 s of that. net_watch
 * (launcher thread, each screen refresh) is the only writer.
 * Known limit: after the wireless was switched off and on under a game, the connection did not come back. Asking AC for
 * one (ACU_ConnectAsync, accepted every time) did not help, and socExit did not return either. */
#define NET_CONNECTED 2 /* network_state; also seen: 0 wireless on without a connection, 1 on the way down, 7 wireless off */
static volatile int net_away;
static volatile u32 net_losses;
static int net_ok(void) { return !net_away && OS_SharedConfig->network_state == NET_CONNECTED; }
static void net_line(const char *f, ...) {
    char line[120];
    va_list a;
    va_start(a, f);
    int n = vsnprintf(line, sizeof line, f, a);
    va_end(a);
    os_stderr_write(line, (u32)(n < (int)sizeof line ? n : (int)sizeof line - 1));
}
static void net_watch(void) {
    static int back;
    if (soc_state <= 0) return;
    u8 now = OS_SharedConfig->network_state;
    if (now != NET_CONNECTED) {
        back = 0;
        if (!net_away) {
            net_away = 1;
            net_losses++;
            net_line("nds2cia: the Wi-Fi is gone (state %u)\n", now);
        }
    } else if (net_away && ++back > 180) {
        net_away = 0;
        net_line("nds2cia: the Wi-Fi is back\n");
    }
}
u32 os_net_losses(void) { return net_losses; }
/* closing is a call too: what is closed while the Wi-Fi is away waits for the next socket opened after it is back */
static int unclosed[32];
static volatile u32 unclosed_n;
static void net_close(int s) {
    if (net_ok()) { close(s); return; }
    LightLock_Lock(&unclosed_lock);
    if (unclosed_n < 32) unclosed[unclosed_n++] = s;
    LightLock_Unlock(&unclosed_lock);
}
static void *soc_buf;
static int soc_up(void) {
    if (!soc_state) {
        soc_buf = memalign(0x1000, SOC_BUF_SIZE);
        Result r = soc_buf ? socInit((uint32_t *)soc_buf, SOC_BUF_SIZE) : -1;
        soc_state = R_SUCCEEDED(r) ? 1 : -1;
        if (soc_state < 0) {
            char line[64];
            int n = snprintf(line, sizeof line, "nds2cia: socInit failed %08lx\n", (unsigned long)r);
            os_stderr_write(line, n);
            free(soc_buf);
            soc_buf = 0;
        }
    }
    if (soc_state <= 0 || !net_ok()) return 0;
    if (unclosed_n) {
        LightLock_Lock(&unclosed_lock);
        while (unclosed_n) close(unclosed[--unclosed_n]);
        LightLock_Unlock(&unclosed_lock);
    }
    return 1;
}

static void tcp_setup(int s) {
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    int on = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
}

u32 os_tcp_listen(u32 port) {
    if (!soc_up()) return OS_NO_SOCKET;
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_IP), on = 1;
    if (s < 0) return OS_NO_SOCKET;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons((u16)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(s, (struct sockaddr *)&at, sizeof at) || listen(s, 4)) {
        close(s);
        return OS_NO_SOCKET;
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    return (u32)s;
}

u32 os_tcp_accept(u32 listener) {
    if (!net_ok()) return OS_NO_SOCKET;
    int s = accept((int)listener, 0, 0);
    if (s < 0) return OS_NO_SOCKET;
    tcp_setup(s);
    return (u32)s;
}

u32 os_tcp_connect(const char *host, u32 port) {
    if (!soc_up()) return OS_NO_SOCKET;
    struct addrinfo want = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *found = 0;
    if (getaddrinfo(host, 0, &want, &found) || !found) return OS_NO_SOCKET;
    struct sockaddr_in at = *(struct sockaddr_in *)found->ai_addr;
    freeaddrinfo(found);
    at.sin_port = htons((u16)port);
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s < 0) return OS_NO_SOCKET;
    tcp_setup(s);
    connect(s, (struct sockaddr *)&at, sizeof at);
    return (u32)s;
}

int os_tcp_send(u32 s, const void *data, u32 size) {
    if (!net_ok()) return -1;
    ssize_t sent = send((int)s, data, size, 0);
    if (sent >= 0) return (int)sent;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN || errno == EINPROGRESS || errno == EINTR ? 0 : -1;
}

int os_tcp_recv(u32 s, void *buf, u32 max) {
    if (!net_ok()) return 0; /* as a closed connection */
    ssize_t got = recv((int)s, buf, max, 0);
    if (got >= 0) return (int)got;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN || errno == EINPROGRESS || errno == EINTR ? -1 : 0;
}

void os_tcp_close(u32 s) { net_close((int)s); }

u32 os_udp_open(void) {
    if (!soc_up()) return OS_NO_SOCKET;
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP); /* protocol 0 as for TCP above, and no bind: with IPPROTO_UDP and a bind to port 0 no query left the console (which of the two was not looked into) */
    if (s < 0) return OS_NO_SOCKET;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    return (u32)s;
}

u32 os_udp_open_port(u32 port) {
    u32 s = os_udp_open();
    if (s == OS_NO_SOCKET) return s;
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons((u16)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind((int)s, (struct sockaddr *)&at, sizeof at)) { close((int)s); return OS_NO_SOCKET; }
    return s;
}

int os_udp_send(u32 s, u32 addr, u32 port, const void *data, u32 size) {
    if (!net_ok()) return 1; /* lost, as any datagram may be */
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons((u16)port), .sin_addr.s_addr = htonl(addr)};
    if (sendto((int)s, data, size, 0, (struct sockaddr *)&at, sizeof at) >= 0) return 1;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : 1;
}

int os_udp_recv(u32 s, void *buf, u32 max, u32 *addr, u32 *port) {
    if (!net_ok()) return -1;
    struct sockaddr_in from;
    socklen_t n = sizeof from;
    ssize_t got = recvfrom((int)s, buf, max, 0, (struct sockaddr *)&from, &n);
    if (got < 0) return -1;
    *addr = ntohl(from.sin_addr.s_addr);
    *port = ntohs(from.sin_port);
    return (int)got;
}

void os_udp_close(u32 s) { net_close((int)s); }

u32 os_resolve(const char *host) {
    if (!soc_up()) return 0;
    struct addrinfo want = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *found = 0;
    if (getaddrinfo(host, 0, &want, &found) || !found) return 0;
    u32 a = ntohl(((struct sockaddr_in *)found->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(found);
    return a;
}

/* ------------------------------------------------------------------ processor exceptions (none: translated mode only) */
void os_fault_install(OsFaultFn fn) {}
uptr os_fault_reg(const OsFault *f, int reg) { return 0; }
void os_fault_set_step(OsFault *f, int on) {}
void os_fault_call(OsFault *f, void (*fn)(void)) {}

/* ------------------------------------------------------------------ sound (DSP) */
#define BUFFERS 6
struct OsAudio {
    ndspWaveBuf wave[BUFFERS];
    s16 *data;
    u32 frames, cur;
};
static struct OsAudio audio;

OsAudio *os_audio_open(u32 rate, u32 frames) {
    OsAudio *a = &audio;
    if (a->data || !frames) return 0;
    Result r = ndspInit();
    if (R_FAILED(r)) {
        char line[64];
        int n = snprintf(line, sizeof line, "nds2cia: ndspInit failed %08lx\n", (unsigned long)r);
        os_stderr_write(line, n);
        return 0;
    }
    audio_open = 1;
    a->data = linearAlloc(BUFFERS * frames * 4);
    if (!a->data) { ndspExit(); return 0; }
    memset(a->data, 0, BUFFERS * frames * 4);
    a->frames = frames;
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, (float)rate);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = {1.0f, 1.0f};
    ndspChnSetMix(0, mix);
    for (int i = 0; i < BUFFERS; i++) {
        a->wave[i].data_vaddr = a->data + i * frames * 2;
        a->wave[i].nsamples = frames;
        a->wave[i].status = NDSP_WBUF_FREE;
    }
    return a;
}

u32 os_audio_depth(OsAudio *a) { return BUFFERS; }

s16 *os_audio_acquire(OsAudio *a) {
    ndspWaveBuf *w = &a->wave[a->cur];
    while (w->status == NDSP_WBUF_QUEUED || w->status == NDSP_WBUF_PLAYING) { park_check(); svcSleepThread(1000000); }
    return (s16 *)w->data_vaddr;
}

void os_audio_submit(OsAudio *a) {
    ndspWaveBuf *w = &a->wave[a->cur];
    DSP_FlushDataCache(w->data_vaddr, a->frames * 4);
    ndspChnWaveBufAdd(0, w);
    a->cur = (a->cur + 1) % BUFFERS;
}
#else
typedef int os_3ds_unused; /* the PC builds */
#endif
