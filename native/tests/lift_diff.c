/* Runs lifted functions for lift_diff.py: the same calls that lift_diff.py ran on the original ARM code under Unicorn.
 * Built with lift_diff.py's lifted_*.c and table.c. Usage: lift_diff <regions.bin> <cases.bin> <results.bin>.
 * regions.bin: count, then per region {u32 base, u32 size, u32 compared} and its bytes. cases.bin: records of
 * {u32 addr (Thumb bit), r0, r1, r2, r3, sp}. results.bin per case: {u32 status, r0, r1, nzcv, chunks} then per changed
 * 64-byte chunk of a compared region {u32 addr, 64 bytes}; nzcv holds the address behind a status other than 0. status 0 = returned, 1 = memory fault, 2 = jump to an
 * address without a lifted function or a runtime call (nds_fatal), 3 = timeout. Linux only. */
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uintptr_t uptr;

uptr nds_mem;
u32 nds_pc, nds_r[6], nds_cpsr = 0x1F, nds_sp, nds_lr, nds_cs[8];
void ld_flags(u32 *o); /* table.c: F_N, F_Z, F_C, F_V of the lifted code */
extern const struct { u32 arm; void *x86; } nds_fn_table[];
extern const unsigned nds_fn_count;

static sigjmp_buf jb;
static volatile int armed;
static volatile u32 why; /* the address behind a status: jump target, faulting DS address, untranslated pc */
static void bail(int status) {
    if (armed) { armed = 0; siglongjmp(jb, status); }
    _exit(9);
}
void nds_fatal(const char *fmt, ...) { (void)fmt; bail(2); }
void nds_log(const char *fmt, ...) { (void)fmt; }
void nds_cpsr_changed(void) {}
void nds_unhandled(const char *f, u32 pc) { (void)f; why = pc; bail(2); }
u32 nds_cp15_read(u32 crn, u32 crm, u32 op2) { bail(2); return 0; }
void nds_cp15_write(u32 crn, u32 crm, u32 op2, u32 v) { bail(2); }
void nds_swi(u32 n, u32 *r0, u32 *r1, u32 *r2, u32 *r3) { bail(2); }
/* I/O registers are plain memory here, as in lift_diff.py's Unicorn map; addresses below 0x01000000 and above
 * 0x80000000 are not mapped there either */
u32 nds_io_read(u32 a, u32 size) {
    if ((a >> 24) != 4) { why = a; bail(1); }
    return size == 4 ? *(u32 *)(nds_mem + a) : size == 2 ? *(uint16_t *)(nds_mem + a) : *(u8 *)(nds_mem + a);
}
void nds_io_write(u32 a, u32 v, u32 size) {
    if ((a >> 24) != 4) { why = a; bail(1); }
    if (size == 4) *(u32 *)(nds_mem + a) = v;
    else if (size == 2) *(uint16_t *)(nds_mem + a) = (uint16_t)v;
    else *(u8 *)(nds_mem + a) = (u8)v;
}
uptr nds_call_target(u32 a) {
    u32 key = a & ~1u;
    unsigned lo = 0, hi = nds_fn_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (nds_fn_table[mid].arm < key) lo = mid + 1;
        else hi = mid;
    }
    if (lo < nds_fn_count && nds_fn_table[lo].arm == key) return (uptr)nds_fn_table[lo].x86;
    why = a;
    bail(2);
    return 0;
}
void *nds_insn_slot[1];
void nds_insn_run(u32 k, u32 *regs) {}

static void on_signal(int sig, siginfo_t *si, void *uc) {
    why = sig == SIGSEGV || sig == SIGBUS ? (u32)((uptr)si->si_addr - nds_mem) : 0;
    bail(sig == SIGALRM ? 3 : 1);
}

typedef struct { u32 base, size, compared; u8 *orig; } Region;
static Region reg[16];
static u32 nreg;
static const char *paths[3];

static u8 *load(const char *p, long *n) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *b = malloc(*n ? *n : 1);
    if (fread(b, 1, *n, f) != (size_t)*n) exit(2);
    fclose(f);
    return b;
}

static void *run(void *unused) {
    long nr, nc;
    u8 *rb = load(paths[0], &nr), *p = rb + 4;
    nreg = *(u32 *)rb;
    for (u32 i = 0; i < nreg; i++) {
        memcpy(&reg[i], p, 12); p += 12;
        reg[i].orig = p; p += reg[i].size;
        u32 lo = reg[i].base & ~0xFFFu, hi = (reg[i].base + reg[i].size + 0xFFF) & ~0xFFFu;
        if (mprotect((void *)(nds_mem + lo), hi - lo, PROT_READ | PROT_WRITE)) { perror("mprotect"); exit(2); }
    }
    u32 *cases = (u32 *)load(paths[1], &nc);
    FILE *out = fopen(paths[2], "wb");
    stack_t ss = { .ss_sp = malloc(1 << 16), .ss_size = 1 << 16 };
    sigaltstack(&ss, 0);
    struct sigaction sa = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER };
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGALRM, &sa, 0);
    sigaction(SIGFPE, &sa, 0); sigaction(SIGILL, &sa, 0);
    for (long k = 0; k < nc / 24; k++) {
        u32 *c = cases + k * 6;
        for (u32 i = 0; i < nreg; i++) memcpy((void *)(nds_mem + reg[i].base), reg[i].orig, reg[i].size);
        u32 res[5] = {0, 0, 0, 0, 0}, fl[4] = {0, 0, 0, 0};
        ld_flags(fl); /* reset: SAVEF of an earlier case must not count */
        struct itimerval t = { .it_value = { .tv_sec = 0, .tv_usec = 500000 } }, off = {{0, 0}, {0, 0}};
        why = 0;
        nds_cpsr = 0x1F; /* as lift_diff.py's Unicorn: system mode, interrupts on */
        int st = sigsetjmp(jb, 1);
        if (!st) {
            armed = 1;
            setitimer(ITIMER_REAL, &t, 0);
            u64 (*fn)() = (u64 (*)())nds_call_target(c[0]);
            nds_sp = c[5];
            u64 r = fn(c[1], c[2], c[3], c[4]);
            armed = 0;
            setitimer(ITIMER_REAL, &off, 0);
            res[1] = (u32)r; res[2] = (u32)(r >> 32);
            ld_flags(fl);
            res[3] = fl[0] << 3 | fl[1] << 2 | fl[2] << 1 | fl[3];
        } else {
            setitimer(ITIMER_REAL, &off, 0);
            res[0] = st;
            res[3] = why;
        }
        long at = ftell(out);
        fwrite(res, 4, 5, out);
        if (st) continue;
        for (u32 i = 0; i < nreg; i++) {
            if (!reg[i].compared) continue;
            u8 *now = (u8 *)(nds_mem + reg[i].base);
            for (u32 o = 0; o < reg[i].size; o += 64) {
                if (!memcmp(now + o, reg[i].orig + o, 64)) continue;
                u32 a = reg[i].base + o;
                fwrite(&a, 4, 1, out); fwrite(now + o, 1, 64, out); res[4]++;
            }
        }
        long end = ftell(out);
        fseek(out, at + 16, SEEK_SET); fwrite(&res[4], 4, 1, out); fseek(out, end, SEEK_SET);
    }
    fclose(out);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) { fprintf(stderr, "lift_diff <regions.bin> <cases.bin> <results.bin>\n"); return 2; }
    paths[0] = argv[1]; paths[1] = argv[2]; paths[2] = argv[3];
    void *w = mmap(0, (1ull << 32) + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (w == MAP_FAILED) return 2;
    nds_mem = (uptr)w;
    /* the lifted code may put frames on the host stack and take their DS address (HOST2DS): run on a stack in the window */
    if (mprotect((void *)(nds_mem + 0x20000000u), 8 << 20, PROT_READ | PROT_WRITE)) return 2;
    pthread_attr_t attr;
    pthread_t th;
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, (void *)(nds_mem + 0x20000000u), 8 << 20);
    if (pthread_create(&th, &attr, run, 0)) return 2;
    pthread_join(th, 0);
    return 0;
}
