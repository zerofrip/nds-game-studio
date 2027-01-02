/* Image des deux ecrans en haute definition, dessinee dans des fils a part : le jeu garde sa cadence.
 *
 * A chaque VBlank le jeu copie registres, palettes, OAM et VRAM. Les moteurs 2D travaillent sur cette copie, en
 * 256x192 : c'est la definition de leurs dessins. La 2D est ensuite affinee (Scale2x) puis posee autour de la 3D,
 * calculee a la definition de la fenetre (gx3d.c). En format large, la 3D montre plus large et la 2D reste au centre. */
#include "nitro.h"

/* ------------------------------------------------------------------ banques VRAM */
#define KB(n) ((n) * 1024u)
static const u32 bank_size[9] = {KB(128), KB(128), KB(128), KB(128), KB(64), KB(16), KB(16), KB(32), KB(16)};
static const u32 lcdc_addr[9] = {0x06800000, 0x06820000, 0x06840000, 0x06860000, 0x06880000, 0x06890000, 0x06894000, 0x06898000, 0x068A0000};
BIG(u8, bank_store, 9, [KB(128)]);
static u32 bank_cpu[9];   /* adresse CPU (DS) actuelle de la banque, 0 si aucune */
static u8 bank_cnt[9];
static u8 *tex_slot[4];
static u8 *texpal_slot[6];
static u8 *bgext_a[4], *objext_a, *bgext_b[4], *objext_b;

static void map_special(int b, u32 mst, u32 ofs) {
    u8 *st = bank_store[b];
    switch (b) {
    case 0: case 1: case 2: case 3: if (mst == 3) tex_slot[ofs] = st; break;
    case 4:
        if (mst == 3) for (int i = 0; i < 4; i++) texpal_slot[i] = st + i * KB(16);
        if (mst == 4) for (int i = 0; i < 4; i++) bgext_a[i] = st + i * KB(8);
        if (mst == 5) objext_a = st;
        break;
    case 5: case 6:
        if (mst == 3) texpal_slot[(ofs & 1) + ((ofs >> 1) & 1) * 4] = st;
        if (mst == 4) { bgext_a[(ofs & 1) * 2] = st; bgext_a[(ofs & 1) * 2 + 1] = st + KB(8); }
        if (mst == 5) objext_a = st;
        break;
    case 7:
        if (mst == 2) for (int i = 0; i < 4; i++) bgext_b[i] = st + i * KB(8);
        break;
    case 8:
        if (mst == 3) objext_b = st;
        break;
    }
}

static u32 map_cpu(int b, u32 mst, u32 ofs) {
    if (mst == 0) return lcdc_addr[b];
    switch (b) {
    case 0: case 1:
        if (mst == 1) return 0x06000000 + ofs * KB(128);
        if (mst == 2) return 0x06400000 + (ofs & 1) * KB(128);
        break;
    case 2:
        if (mst == 1) return 0x06000000 + ofs * KB(128);
        if (mst == 4) return 0x06200000;
        break;
    case 3:
        if (mst == 1) return 0x06000000 + ofs * KB(128);
        if (mst == 4) return 0x06600000;
        break;
    case 4:
        if (mst == 1) return 0x06000000;
        if (mst == 2) return 0x06400000;
        break;
    case 5: case 6:
        if (mst == 1) return 0x06000000 + (ofs & 1) * KB(16) + ((ofs >> 1) & 1) * KB(64);
        if (mst == 2) return 0x06400000 + (ofs & 1) * KB(16) + ((ofs >> 1) & 1) * KB(64);
        break;
    case 7:
        if (mst == 1) return 0x06200000;
        break;
    case 8:
        if (mst == 1) return 0x06208000;
        if (mst == 2) return 0x06600000;
        break;
    }
    return 0;
}

static const u8 vram_reg[9] = {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x48, 0x49};

/* la banque suit sa position CPU : son contenu est recopie quand elle change de place */
u32 vram_generation; /* a bank changed its use (nds_gx_fast, gx3d.c gx_begin_frame) */
static u32 bank_gen[9]; /* per bank: its use changed, or a capture was written into its store */
/* nds_gx_fast: which bank store holds p, and that bank's generation (0: none); a texture slot with the same pointer
 * and key still holds what gx_begin_frame copied (a bank given to the textures has no CPU address) */
u32 vram_slot_key(const u8 *p) {
    for (int b = 0; b < 9; b++)
        if (p >= bank_store[b] && p < bank_store[b] + KB(128)) return /* every store is 128 KB (BIG above) */ (u32)(b + 1) | bank_gen[b] << 4;
    return 0;
}
/* nds_capture_vram (Pokemon Black 2: the door wipe): a display capture that is not shown goes into its
 * VRAM bank, written by the render thread (capv_write) wherever the bank is mapped at that moment; the bank must not
 * move meanwhile */
extern const u32 nds_capture_vram;
static volatile long capv_lock;
static void capv_take(void) { if (nds_capture_vram) while (__sync_lock_test_and_set(&capv_lock, 1)) os_yield(); }
static void capv_give(void) { if (nds_capture_vram) __sync_lock_release(&capv_lock); }
static void vram_moves(void);
void vram_cnt_changed(void) {
    capv_take();
    vram_moves();
    capv_give();
}
static void vram_moves(void) {
    for (int b = 0; b < 9; b++) {
        u8 v = REG8(IO + 0x200 + vram_reg[b]);
        if (v == bank_cnt[b]) continue;
        vram_generation++;
        bank_gen[b]++;
        if (bank_cpu[b]) {
            nds_copy(bank_store[b], DS(bank_cpu[b]), bank_size[b]);
            nds_zero(DS(bank_cpu[b]), bank_size[b]);
            bank_cpu[b] = 0;
        }
        bank_cnt[b] = v;
    }
    for (int i = 0; i < 4; i++) { tex_slot[i] = 0; bgext_a[i] = 0; bgext_b[i] = 0; }
    for (int i = 0; i < 6; i++) texpal_slot[i] = 0;
    objext_a = objext_b = 0;
    for (int b = 0; b < 9; b++) {
        u8 v = bank_cnt[b];
        if (!(v & 0x80)) continue;
        u32 mst = v & 7, ofs = (v >> 3) & 3;
        u32 addr = map_cpu(b, mst, ofs);
        if (addr && !bank_cpu[b]) {
            nds_copy(DS(addr), bank_store[b], bank_size[b]);
            bank_cpu[b] = addr;
        } else if (!addr) {
            map_special(b, mst, ofs);
        }
    }
}

u8 *vram_tex_slot(int slot) { return tex_slot[slot & 3]; }
u8 *vram_texpal_slot(int slot) { return texpal_slot[slot % 6]; }

/* ------------------------------------------------------------------ copie prise au VBlank */
typedef struct {
    u8 io[0x2000], pal[0x800], oam[0x800];
    u8 bg_a[KB(512)], bg_b[KB(128)], obj_a[KB(256)], obj_b[KB(128)];
    u8 bgext_a[4][KB(8)], objext_a[KB(8)], bgext_b[4][KB(8)], objext_b[KB(8)];
    u8 has_bgext_a[4], has_objext_a, has_bgext_b[4], has_objext_b;
    u8 lcdc[4][KB(128)];
    u32 frame;
    u32 capv_seq; /* nds_capture_vram: the captures written into VRAM when this copy was taken */
} Snapshot;
/* two with nds_gpu_compose (snap_hand_over): the game fills one while the render thread draws the other */
#ifdef __3DS__
extern const u32 nds_gpu_compose;
#define SNAP_HAND_OVER nds_gpu_compose
#else
#define SNAP_HAND_OVER 0
#endif
BIG(Snapshot, snap_buf, 2, );
static int snap_cur; /* the one the render thread draws */
#define snap (snap_buf[snap_cur])
static volatile int worker_busy;
static OsEvent worker_event;
/* nds_capture_vram: the capture asked for (game thread), the last one written (render thread) */
static volatile u32 capv_req, capv_reg, capv_seq;
static int capv_now, capv_bank, capv_w, capv_h;
static u32 capv_ofs;
static u16 capv_pix[256 * 192];

/* The 16 KB pages of a DS VRAM area that a bank occupies now. The others hold zeros in DS memory (vram_cnt_changed
 * zeroes a bank's place when it leaves), so the snapshot copies only these: about half of the 1 MB on the 3DS, where
 * the copy costs some 9 ms of the game thread at each drawn frame. */
static u32 area_pages(u32 base, u32 size) {
    u32 m = 0;
    for (int b = 0; b < 9; b++) {
        u32 a = bank_cpu[b];
        if (!a || a < base || a >= base + size) continue;
        for (u32 o = 0; o < bank_size[b] && a - base + o < size; o += KB(16)) m |= 1u << ((a - base + o) / KB(16));
    }
    return m;
}

/* copies the occupied pages; a page that was copied before and is free now becomes zeros again, as in DS memory */
static void copy_area(u8 *dst, u32 base, u32 size, u32 *had) {
    u32 now = area_pages(base, size);
    for (u32 p = 0; p < size / KB(16); p++) {
        if ((now >> p) & 1) nds_copy(dst + p * KB(16), DS(base + p * KB(16)), KB(16));
        else if ((*had >> p) & 1) nds_zero(dst + p * KB(16), KB(16));
    }
    *had = now;
}

static u32 had_bg_a[2], had_bg_b[2], had_obj_a[2], had_obj_b[2]; /* per snapshot */

static void snapshot_take(int index) {
    Snapshot *s = &snap_buf[index];
    u32 seq = capv_seq; /* nds_capture_vram: read before the VRAM copies, so that a capture written during them is patched in */
    nds_copy(s->io, DS(IO), 0x2000);
    nds_copy(s->pal, DS(0x05000000u), 0x800);
    nds_copy(s->oam, DS(0x07000000u), 0x800);
    copy_area(s->bg_a, 0x06000000u, KB(512), &had_bg_a[index]);
    copy_area(s->bg_b, 0x06200000u, KB(128), &had_bg_b[index]);
    copy_area(s->obj_a, 0x06400000u, KB(256), &had_obj_a[index]);
    copy_area(s->obj_b, 0x06600000u, KB(128), &had_obj_b[index]);
    for (int i = 0; i < 4; i++) {
        s->has_bgext_a[i] = bgext_a[i] != 0;
        if (bgext_a[i]) nds_copy(s->bgext_a[i], bgext_a[i], KB(8));
        s->has_bgext_b[i] = bgext_b[i] != 0;
        if (bgext_b[i]) nds_copy(s->bgext_b[i], bgext_b[i], KB(8));
    }
    s->has_objext_a = objext_a != 0;
    if (objext_a) nds_copy(s->objext_a, objext_a, KB(8));
    s->has_objext_b = objext_b != 0;
    if (objext_b) nds_copy(s->objext_b, objext_b, KB(8));
    /* affichage direct de la VRAM (mode LCDC) : seulement s'il sert */
    u32 mode = (REG32(IO) >> 16) & 3;
    if (mode == 2) {
        u32 b = (REG32(IO) >> 18) & 3;
        nds_copy(s->lcdc[b], bank_cpu[b] == lcdc_addr[b] ? DS(lcdc_addr[b]) : bank_store[b], KB(128));
    }
    s->frame = nds_frame;
    if (nds_capture_vram) {
        /* a capture on (DISPCAPCNT bit 31) into a bank that display mode 2 does not show (shown: engine_output) */
        u32 cc = REG32(IO + 0x64), dc = REG32(IO);
        if ((cc >> 31) && !(((dc >> 16) & 3) == 2 && ((cc >> 16) & 3) == ((dc >> 18) & 3))) {
            capv_reg = cc;
            __sync_synchronize();
            capv_req = 1;
        }
        s->capv_seq = seq;
    }
}

/* ------------------------------------------------------------------ une ligne 2D */
typedef struct {
    int main;
    u32 dispcnt;
    const u8 *io, *pal_bg, *pal_obj, *vram_bg, *vram_obj;
    u32 bg_mask, obj_mask;
    const u8 **bgext;
    const u8 *objext;
    struct Line *ln; /* line buffers of the band that draws */
    int paint;       /* nds_gpu_compose: lines without windows or colour effects are painted layer by layer (lines) */
    u32 *tex;        /* nds_gpu_compose: the finished lines also go to this GPU texture (layer_rows) */
    const u8 *objs;  /* obj_list: the objects that can show on the screen, in drawing order (render_objs) */
    int nobjs;
    const u16 *aff[2]; /* aff_prepare: BG2, BG3 as an affine 16-bit map drawn once for the frame (bg_extended) */
    int band;          /* nds_engine_split: the line buffers (band_lines) of an engine drawn with a GPU texture */
    int solo;          /* nds_cap_gpu: drawn and composed by the render thread alone (the helper draws engine B meanwhile) */
} Eng;

#define NOPIX 0xFFFF
#define PIX3D 0xFFFE
/* Pixel 2D avant affinage : couleur 15 bits (0-14), nature (16-17), force du melange sur la 3D (20-24) */
#define K_SOLID 0u
#define K_3D 1u    /* la 3D passe devant `couleur` */
#define K_OVER 2u  /* `couleur` melangee par-dessus la 3D */
#define PIXEL(color, kind, alpha) ((u32)(color) | ((kind) << 16) | ((u32)(alpha) << 20))

#ifdef __3DS__
/* ------------------------------------------------------------------ the 2D as a GPU texture (nds_gpu_compose) */
static u8 to8[32];
static u8 tile_at[64]; /* the place of pixel (x & 7, y & 7) in its 8x8 tile (Morton order) */
static u32 rg_px[1024], b_px[32]; /* a colour's red and green (and alpha 255), its blue: bytes of the texel below */

/* one pixel for gx3d_pica.c pica_present: bytes A, B, G, R - rgb, and in alpha the weight of the colour over the 3D
 * (the sums of compose_rows): 255 solid, 0 the 3D in front, eva*16 the colour blended over it */
static inline u32 layer_px(u32 p, int with3d) {
    u32 t = rg_px[p & 0x3FF] | b_px[(p >> 10) & 31];
    if (!with3d || !(p & 0x30000)) return t;
    u32 kind = (p >> 16) & 3;
    u32 eva = kind == K_3D ? 0 : (p >> 20) & 31;
    if (!eva) return kind == K_3D ? t & ~0xFFu : 0; /* else nothing of the colour: the 3D over black, as compose_rows */
    return (t & ~0xFFu) | (eva >= 16 ? 255 : eva * 16);
}

/* line y of 256 pixels into the tiled 256x256 texture (rows 0..191 from the top) */
static void layer_row(const u32 *s, u32 *tex, int y, int with3d) {
    u32 *d = tex + (y >> 3) * 32 * 64 + tile_at[(y & 7) * 8]; /* in a tile, x adds 0 1 4 5 16 17 20 21 to the row's place */
    for (int tx = 0; tx < 32; tx++, s += 8, d += 64) {
        d[0] = layer_px(s[0], with3d);
        d[1] = layer_px(s[1], with3d);
        d[4] = layer_px(s[2], with3d);
        d[5] = layer_px(s[3], with3d);
        d[16] = layer_px(s[4], with3d);
        d[17] = layer_px(s[5], with3d);
        d[20] = layer_px(s[6], with3d);
        d[21] = layer_px(s[7], with3d);
    }
}

/* nds_layer16: engine B (never with the 3D) in an RGBA 5551 texture: half the bytes to write, no table */
static int layer16;
static inline u16 layer_px16(u32 p) { return (u16)((p & 31) << 11 | (p & 0x3E0) << 1 | ((p >> 9) & 0x3E) | 1); }

static void layer_row16(const u32 *s, u16 *d, int y) {
    d += (y >> 3) * 32 * 64 + tile_at[(y & 7) * 8];
    for (int tx = 0; tx < 32; tx++, s += 8, d += 64) {
        d[0] = layer_px16(s[0]);
        d[1] = layer_px16(s[1]);
        d[4] = layer_px16(s[2]);
        d[5] = layer_px16(s[3]);
        d[16] = layer_px16(s[4]);
        d[17] = layer_px16(s[5]);
        d[20] = layer_px16(s[6]);
        d[21] = layer_px16(s[7]);
    }
}
#endif

/* the buffers of one line; each band of lines has its own (gfx_parallel) */
typedef struct Line {
    u16 bg[4][256];
    u16 obj[256];
    u8 prio[256], semi[256], win[256], mask[256];
    u8 bgany[4]; /* nds_paint_skip: 0 when the background's line is surely empty (bg_text), else 1 */
    u32 oprio; /* render_objs: bit p set if an object of priority p is on the line */
    u32 rows[8][256]; /* lines with a GPU texture: the lines of one row of tiles before layer_rows (no screen buffer) */
} Line;

#ifdef __3DS__
static u16 tile_src[64]; /* the reverse of tile_at: texel k of a tile comes from rows[k's y][k's x] */

/* lines y0..y of one row of tiles (L->rows) into the texture; a whole row of tiles is written tile by tile, in
 * memory order (one place after the other, whole cache lines), a part of one line by line */
static void layer_rows(const struct Line *L, u32 *tex, int y0, int y, int with3d, int t16) {
    int r0 = y0 > (y & ~7) ? y0 & 7 : 0, r1 = y & 7;
    if (r0 || r1 != 7) {
        for (int r = r0; r <= r1; r++) {
            if (t16) layer_row16(L->rows[r], (u16 *)tex, (y & ~7) + r);
            else layer_row(L->rows[r], tex, (y & ~7) + r, with3d);
        }
        return;
    }
    if (t16) {
        u16 *d = (u16 *)tex + (y >> 3) * 32 * 64;
        for (int tx = 0; tx < 32; tx++, d += 64) {
            const u32 *s = &L->rows[0][tx * 8];
            for (int k = 0; k < 64; k++) d[k] = layer_px16(s[tile_src[k]]);
        }
        return;
    }
    u32 *d = tex + (y >> 3) * 32 * 64;
    for (int tx = 0; tx < 32; tx++, d += 64) {
        const u32 *s = &L->rows[0][tx * 8];
        for (int k = 0; k < 64; k++) d[k] = layer_px(s[tile_src[k]], with3d);
    }
}
#endif

static inline u16 io16(const Eng *e, u32 r) { return *(const u16 *)(e->io + r); }
static inline u16 pal16(const u8 *p, u32 i) { return *(const u16 *)(p + i * 2) & 0x7FFF; }
static inline u16 bg16(const Eng *e, u32 off) { return *(const u16 *)(e->vram_bg + (off & e->bg_mask & ~1u)); }
static inline u8 bg8(const Eng *e, u32 off) { return e->vram_bg[off & e->bg_mask]; }
static inline u16 obj16(const Eng *e, u32 off) { return *(const u16 *)(e->vram_obj + (off & e->obj_mask & ~1u)); }
static inline u8 obj8(const Eng *e, u32 off) { return e->vram_obj[off & e->obj_mask]; }

extern const u32 nds_bg_fast; /* per game (games/patches.json): a tile row read in one load (bg_text) */
static void bg_text(const Eng *e, int n, int y, u32 cnt) {
    u16 *out = e->ln->bg[n];
    u32 hof = io16(e, 0x10 + n * 4) & 0x1FF, vof = io16(e, 0x12 + n * 4) & 0x1FF;
    u32 cb = ((cnt >> 2) & 15) * KB(16) + (e->main ? ((e->dispcnt >> 24) & 7) * KB(64) : 0);
    u32 sb = ((cnt >> 8) & 31) * KB(2) + (e->main ? ((e->dispcnt >> 27) & 7) * KB(64) : 0);
    u32 size = cnt >> 14;
    u32 w = (size & 1) ? 512 : 256, h = (size & 2) ? 512 : 256;
    int c256 = (cnt >> 7) & 1;
    u32 yy = (y + vof) & (h - 1);
    const u8 *ext = 0;
    if (c256 && (e->dispcnt >> 30) & 1) {
        int slot = n;
        if (n < 2 && (cnt >> 13) & 1) slot = n + 2;
        ext = e->bgext[slot];
    }
    u32 ty = yy >> 3, ymap = sb;
    if (ty >= 32) { ymap += (w == 512) ? KB(4) : KB(2); ty -= 32; }
    int any = !nds_bg_fast; /* nds_paint_skip: a pixel may show (the fast path knows an empty row) */
    /* a tile at a time: one map entry, one row of 8 pixels (contiguous in VRAM, as the mask keeps 8-byte rows whole) */
    for (int x = 0; x < 256;) {
        u32 xx = (x + hof) & (w - 1);
        u32 map = ymap, tx = xx >> 3;
        if (tx >= 32) { map += KB(2); tx -= 32; }
        u16 ent = bg16(e, map + (ty * 32 + tx) * 2);
        u32 tile = ent & 0x3FF;
        u32 py = yy & 7;
        if (ent & 0x800) py = 7 - py;
        u32 hflip = ent & 0x400 ? 7 : 0;
        int run = 8 - (int)(xx & 7);
        if (run > 256 - x) run = 256 - x;
        u32 px = xx & 7;
        if (nds_bg_fast) { /* the 8 pixels of the tile row in one or two words: an empty row is filled at once */
            if (c256) {
                const u32 *row = (const u32 *)(e->vram_bg + ((cb + tile * 64 + py * 8) & e->bg_mask));
                u32 lo = row[0], hi = row[1];
                if (!(lo | hi)) {
                    for (int k = 0; k < run; k++) out[x++] = NOPIX;
                    continue;
                }
                any = 1;
                const u16 *pal = ext ? (const u16 *)(ext + (ent >> 12) * 512) : (const u16 *)e->pal_bg;
                for (int k = 0; k < run; k++, x++, px++) {
                    u32 q = px ^ hflip;
                    u32 c = ((q & 4) ? hi : lo) >> ((q & 3) * 8) & 0xFF;
                    out[x] = c ? pal[c] & 0x7FFF : NOPIX;
                }
            } else {
                u32 bits = *(const u32 *)(e->vram_bg + ((cb + tile * 32 + py * 4) & e->bg_mask));
                if (!bits) {
                    for (int k = 0; k < run; k++) out[x++] = NOPIX;
                    continue;
                }
                any = 1;
                const u16 *pal = (const u16 *)e->pal_bg + (ent >> 12) * 16;
                for (int k = 0; k < run; k++, x++, px++) {
                    u32 c = bits >> ((px ^ hflip) * 4) & 15;
                    out[x] = c ? pal[c] & 0x7FFF : NOPIX;
                }
            }
            continue;
        }
        if (c256) {
            const u8 *row = e->vram_bg + ((cb + tile * 64 + py * 8) & e->bg_mask);
            const u16 *pal = ext ? (const u16 *)(ext + (ent >> 12) * 512) : (const u16 *)e->pal_bg;
            for (int k = 0; k < run; k++, x++, px++) {
                u32 c = row[px ^ hflip];
                out[x] = c ? pal[c] & 0x7FFF : NOPIX;
            }
        } else {
            const u8 *row = e->vram_bg + ((cb + tile * 32 + py * 4) & e->bg_mask);
            const u16 *pal = (const u16 *)e->pal_bg + (ent >> 12) * 16;
            for (int k = 0; k < run; k++, x++, px++) {
                u32 q = px ^ hflip;
                u8 b = row[q >> 1];
                u32 c = (q & 1) ? b >> 4 : b & 15;
                out[x] = c ? pal[c] & 0x7FFF : NOPIX;
            }
        }
    }
    e->ln->bgany[n] = (u8)any;
}

static void aff_line(const Eng *e, int n, int y, s32 *sx, s32 *sy, s32 *dx, s32 *dy) {
    u32 base = 0x20 + (n - 2) * 16;
    s32 pa = (s16)io16(e, base), pb = (s16)io16(e, base + 2), pc = (s16)io16(e, base + 4), pd = (s16)io16(e, base + 6);
    s32 x0 = (s32)(*(const u32 *)(e->io + base + 8) << 4) >> 4, y0 = (s32)(*(const u32 *)(e->io + base + 12) << 4) >> 4;
    *sx = x0 + pb * y;
    *sy = y0 + pd * y;
    *dx = pa;
    *dy = pc;
}

/* the e-> values go to locals in the loops below: with -fno-strict-aliasing every store to the line buffers would make
 * the compiler load them again for each pixel */
static void bg_affine(const Eng *e, int n, int y, u32 cnt) {
    u16 *out = e->ln->bg[n];
    const u8 *vram = e->vram_bg;
    const u32 vmask = e->bg_mask;
    const u16 *pal = (const u16 *)e->pal_bg;
    u32 cb = ((cnt >> 2) & 15) * KB(16) + (e->main ? ((e->dispcnt >> 24) & 7) * KB(64) : 0);
    u32 sb = ((cnt >> 8) & 31) * KB(2) + (e->main ? ((e->dispcnt >> 27) & 7) * KB(64) : 0);
    u32 size = 128u << (cnt >> 14);
    int wrap = (cnt >> 13) & 1;
    s32 sx, sy, dx, dy;
    aff_line(e, n, y, &sx, &sy, &dx, &dy);
    for (int x = 0; x < 256; x++, sx += dx, sy += dy) {
        s32 tx = sx >> 8, ty = sy >> 8;
        if (wrap) { tx &= size - 1; ty &= size - 1; }
        else if ((u32)tx >= size || (u32)ty >= size) { out[x] = NOPIX; continue; }
        u8 tile = vram[(sb + (ty >> 3) * (size >> 3) + (tx >> 3)) & vmask];
        u8 c = vram[(cb + tile * 64 + (ty & 7) * 8 + (tx & 7)) & vmask];
        out[x] = c ? pal[c] & 0x7FFF : NOPIX;
    }
}

static void bg_extended(const Eng *e, int n, int y, u32 cnt) {
    u16 *out = e->ln->bg[n];
    const u8 *vram = e->vram_bg;
    const u32 vmask = e->bg_mask;
    const u16 *pal = (const u16 *)e->pal_bg;
    u32 base = ((cnt >> 8) & 31);
    int wrap = (cnt >> 13) & 1;
    s32 sx, sy, dx, dy;
    aff_line(e, n, y, &sx, &sy, &dx, &dy);
    if (!(cnt & 0x80)) {
        /* carte 16 bits */
        u32 cb = ((cnt >> 2) & 15) * KB(16) + (e->main ? ((e->dispcnt >> 24) & 7) * KB(64) : 0);
        u32 sb = base * KB(2) + (e->main ? ((e->dispcnt >> 27) & 7) * KB(64) : 0);
        u32 size = 128u << (cnt >> 14);
        const u16 *pre = e->aff[n - 2];
        if (pre) { /* aff_prepare drew the map: one read per pixel */
            for (int x = 0; x < 256; x++, sx += dx, sy += dy) {
                s32 tx = sx >> 8, ty = sy >> 8;
                if (wrap) { tx &= size - 1; ty &= size - 1; }
                else if ((u32)tx >= size || (u32)ty >= size) { out[x] = NOPIX; continue; }
                out[x] = pre[ty * size + tx];
            }
            return;
        }
        const u8 *ext = ((e->dispcnt >> 30) & 1) ? e->bgext[n] : 0;
        for (int x = 0; x < 256; x++, sx += dx, sy += dy) {
            s32 tx = sx >> 8, ty = sy >> 8;
            if (wrap) { tx &= size - 1; ty &= size - 1; }
            else if ((u32)tx >= size || (u32)ty >= size) { out[x] = NOPIX; continue; }
            u16 ent = *(const u16 *)(vram + ((sb + ((ty >> 3) * (size >> 3) + (tx >> 3)) * 2) & vmask & ~1u));
            u32 px = tx & 7, py = ty & 7;
            if (ent & 0x400) px = 7 - px;
            if (ent & 0x800) py = 7 - py;
            u8 c = vram[(cb + (ent & 0x3FF) * 64 + py * 8 + px) & vmask];
            if (!c) { out[x] = NOPIX; continue; }
            out[x] = (ext ? *(const u16 *)(ext + ((ent >> 12) * 256 + c) * 2) : pal[c]) & 0x7FFF;
        }
        return;
    }
    static const u16 ws[4] = {128, 256, 512, 512}, hs[4] = {128, 256, 256, 512};
    u32 w = ws[cnt >> 14], h = hs[cnt >> 14];
    u32 addr = base * KB(16);
    if ((cnt >> 2) & 1) { /* direct colours */
        for (int x = 0; x < 256; x++, sx += dx, sy += dy) {
            s32 tx = sx >> 8, ty = sy >> 8;
            if (wrap) { tx &= w - 1; ty &= h - 1; }
            else if ((u32)tx >= w || (u32)ty >= h) { out[x] = NOPIX; continue; }
            u16 c = *(const u16 *)(vram + ((addr + (ty * w + tx) * 2) & vmask & ~1u));
            out[x] = (c & 0x8000) ? c & 0x7FFF : NOPIX;
        }
        return;
    }
    for (int x = 0; x < 256; x++, sx += dx, sy += dy) {
        s32 tx = sx >> 8, ty = sy >> 8;
        if (wrap) { tx &= w - 1; ty &= h - 1; }
        else if ((u32)tx >= w || (u32)ty >= h) { out[x] = NOPIX; continue; }
        u8 c = vram[(addr + ty * w + tx) & vmask];
        out[x] = c ? pal[c] & 0x7FFF : NOPIX;
    }
}

static const u8 obj_w[4][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}, {8, 8, 8, 8}};
static const u8 obj_h[4][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}, {8, 8, 8, 8}};

/* once per frame and engine: the objects render_objs looks at, from 127 down to 0 - not the hidden ones, nor those
 * whose lines are all below the screen (192 to 255) */
static void obj_list(Eng *e, u8 *list) {
    const u8 *oam = snap.oam + (e->main ? 0 : 0x400);
    int n = 0;
    for (int i = 127; i >= 0; i--) {
        const u16 *attr = (const u16 *)(oam + i * 8);
        u16 a0 = attr[0], a1 = attr[1];
        int affine = (a0 >> 8) & 1;
        if (!affine && (a0 & 0x200)) continue;
        u32 shape = a0 >> 14, size = a1 >> 14;
        if (shape == 3) continue; /* render_objs skips the forbidden shape too */
        int h = obj_h[shape][size], bh = affine && (a0 & 0x200) ? h * 2 : h;
        int oy = a0 & 0xFF;
        if (oy >= 192 && oy + bh <= 256) continue;
        list[n++] = (u8)i;
    }
    e->objs = list;
    e->nobjs = n;
}

extern const u32 nds_obj_fast; /* per game (games/patches.json): a plain object's tile row read in one load (render_objs) */
static void render_objs(const Eng *e, int y) {
    Line *L = e->ln;
    const u8 (*sw)[4] = obj_w, (*sh)[4] = obj_h;
    const u8 *oam = snap.oam + (e->main ? 0 : 0x400);
    u16 *lobj = L->obj;
    u8 *lprio = L->prio, *lsemi = L->semi, *lwin = L->win;
    /* a word at a time (band_lines is aligned): NOPIX, priority 4, not semi-transparent, no window */
    u32 *w32 = (u32 *)lobj;
    for (int i = 0; i < 128; i++) w32[i] = 0xFFFFFFFFu;
    w32 = (u32 *)lprio;
    for (int i = 0; i < 64; i++) w32[i] = 0x04040404u;
    w32 = (u32 *)lsemi;
    for (int i = 0; i < 64; i++) w32[i] = 0;
    w32 = (u32 *)lwin;
    for (int i = 0; i < 64; i++) w32[i] = 0;
    u32 seen = 0; /* the priorities of the objects on this line (lines: their pass is skipped otherwise) */
    u32 dispcnt = e->dispcnt;
    if (!(dispcnt & 0x1000)) { L->oprio = 0; return; }
    const u8 *vobj = e->vram_obj;
    const u32 omask = e->obj_mask;
    const u16 *pal_obj = (const u16 *)e->pal_obj;
    const u8 *objext = (dispcnt >> 31) ? e->objext : 0;
    int map1d = (dispcnt >> 4) & 1;
    u32 boundary = map1d ? 32u << ((dispcnt >> 20) & 3) : 32;
    int bmp1d = (dispcnt >> 6) & 1, bmp256 = (dispcnt >> 5) & 1;
    u32 bnd = (dispcnt >> 22) & 1 ? 256 : 128;
    for (int j = 0; j < e->nobjs; j++) {
        int i = e->objs[j];
        const u16 *attr = (const u16 *)(oam + i * 8);
        u16 a0 = attr[0], a1 = attr[1], a2 = attr[2];
        int affine = (a0 >> 8) & 1;
        if (!affine && (a0 & 0x200)) continue;
        u32 mode = (a0 >> 10) & 3, shape = a0 >> 14, size = a1 >> 14;
        if (shape == 3) continue;
        int w = sw[shape][size], h = sh[shape][size];
        int dbl = affine && (a0 & 0x200);
        int bw = dbl ? w * 2 : w, bh = dbl ? h * 2 : h;
        int oy = a0 & 0xFF;
        int ox = a1 & 0x1FF;
        if (ox >= 256) ox -= 512;
        int ly = (y - oy) & 0xFF;
        if (ly >= bh) continue;
        s32 pa = 256, pb = 0, pc = 0, pd = 256;
        if (affine) {
            const u16 *p = (const u16 *)(oam + ((a1 >> 9) & 31) * 32);
            pa = (s16)p[3]; pb = (s16)p[7]; pc = (s16)p[11]; pd = (s16)p[15];
        }
        u32 prio = (a2 >> 10) & 3, tile = a2 & 0x3FF, pal = a2 >> 12;
        int c256 = (a0 >> 13) & 1;
        if (mode != 2) seen |= 1u << prio;
        int bx0 = ox < 0 ? -ox : 0, bx1 = ox + bw > 256 ? 256 - ox : bw; /* the part on the screen */
        if (nds_obj_fast && !affine && mode != 3) {
            /* the pixels of one tile row (w is a multiple of 8: bx and tx share the tile edges) in one or two words; an
             * empty row is passed over at once */
            int flip = (a1 >> 12) & 1;
            int ty = (a1 & 0x2000) ? h - 1 - ly : ly;
            for (int bx = bx0; bx < bx1;) {
                int run = 8 - (bx & 7);
                if (bx + run > bx1) run = bx1 - bx;
                int tc = (flip ? w - 1 - bx : bx) >> 3; /* the tile column */
                u32 lo, hi = 0;
                if (c256) {
                    u32 off = map1d ? tile * boundary + (ty >> 3) * (w >> 3) * 64 + tc * 64
                                    : (((tile & ~1u) + (ty >> 3) * 32 + tc * 2) & 0x3FF) * 32;
                    off += (ty & 7) * 8;
                    lo = *(const u32 *)(vobj + (off & omask));
                    hi = *(const u32 *)(vobj + ((off + 4) & omask));
                } else {
                    u32 off = map1d ? tile * boundary + (ty >> 3) * (w >> 3) * 32 + tc * 32
                                    : ((tile + (ty >> 3) * 32 + tc) & 0x3FF) * 32;
                    lo = *(const u32 *)(vobj + ((off + (ty & 7) * 4) & omask));
                }
                if (!(lo | hi)) { bx += run; continue; }
                for (int k = 0; k < run; k++, bx++) {
                    int q = (flip ? w - 1 - bx : bx) & 7; /* the pixel in the tile row */
                    u32 c;
                    u16 color;
                    if (c256) {
                        c = ((q & 4) ? hi : lo) >> ((q & 3) * 8) & 0xFF;
                        if (!c) continue;
                        if (objext) color = *(const u16 *)(objext + (pal * 256 + c) * 2) & 0x7FFF;
                        else color = pal_obj[c] & 0x7FFF;
                    } else {
                        c = lo >> (q * 4) & 15;
                        if (!c) continue;
                        color = pal_obj[pal * 16 + c] & 0x7FFF;
                    }
                    int sx = ox + bx;
                    if (mode == 2) { lwin[sx] = 1; continue; }
                    if (prio <= lprio[sx] || lobj[sx] == NOPIX) {
                        lobj[sx] = color;
                        lprio[sx] = prio;
                        lsemi[sx] = mode == 1;
                    }
                }
            }
            continue;
        }
        for (int bx = bx0; bx < bx1; bx++) {
            int sx = ox + bx;
            int tx, ty;
            if (affine) {
                int cx = bx - bw / 2, cy = ly - bh / 2;
                tx = ((pa * cx + pb * cy) >> 8) + w / 2;
                ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            } else {
                tx = (a1 & 0x1000) ? w - 1 - bx : bx;
                ty = (a1 & 0x2000) ? h - 1 - ly : ly;
            }
            u16 color;
            if (mode == 3) {
                u32 off;
                if (bmp1d) off = tile * bnd + (ty * w + tx) * 2;
                else if (bmp256) off = ((tile & 0x1F) * 8 + ((tile >> 5) & 0x1F) * 256 + ty * 256 + tx) * 2;
                else off = ((tile & 0xF) * 8 + ((tile >> 4) & 0x1F) * 128 + ty * 128 + tx) * 2;
                u16 c = *(const u16 *)(vobj + (off & omask & ~1u));
                if (!(c & 0x8000) || pal == 0) continue;
                color = c & 0x7FFF;
            } else if (c256) {
                u32 off;
                if (map1d) off = tile * boundary + (ty >> 3) * (w >> 3) * 64 + (tx >> 3) * 64;
                else off = (((tile & ~1u) + (ty >> 3) * 32 + (tx >> 3) * 2) & 0x3FF) * 32;
                u32 c = vobj[(off + (ty & 7) * 8 + (tx & 7)) & omask];
                if (!c) continue;
                if (objext) color = *(const u16 *)(objext + (pal * 256 + c) * 2) & 0x7FFF;
                else color = pal_obj[c] & 0x7FFF;
            } else {
                u32 off;
                if (map1d) off = tile * boundary + (ty >> 3) * (w >> 3) * 32 + (tx >> 3) * 32;
                else off = ((tile + (ty >> 3) * 32 + (tx >> 3)) & 0x3FF) * 32;
                u8 b = vobj[(off + (ty & 7) * 4 + (tx & 7) / 2) & omask];
                u32 c = (tx & 1) ? b >> 4 : b & 15;
                if (!c) continue;
                color = pal_obj[pal * 16 + c] & 0x7FFF;
            }
            if (mode == 2) { lwin[sx] = 1; continue; }
            if (prio <= lprio[sx] || lobj[sx] == NOPIX) {
                lobj[sx] = color;
                lprio[sx] = prio;
                lsemi[sx] = mode == 1;
            }
        }
    }
    L->oprio = seen;
}

static void compute_windows(const Eng *e, int y) {
    Line *L = e->ln;
    u32 d = e->dispcnt;
    u32 winin = io16(e, 0x48), winout = io16(e, 0x4A);
    int any = (d >> 13) & 7;
    for (int x = 0; x < 256; x++) L->mask[x] = any ? (u8)(winout & 0x3F) : 0x3F;
    if (!any) return;
    if ((d >> 15) & 1)
        for (int x = 0; x < 256; x++) if (L->win[x]) L->mask[x] = (u8)((winout >> 8) & 0x3F);
    for (int w = 1; w >= 0; w--) {
        if (!((d >> (13 + w)) & 1)) continue;
        u32 hreg = io16(e, 0x40 + w * 2), vreg = io16(e, 0x44 + w * 2);
        int x1 = hreg >> 8, x2 = hreg & 0xFF, y1 = vreg >> 8, y2 = vreg & 0xFF;
        int in = y1 <= y2 ? (y >= y1 && y < y2) : (y >= y1 || y < y2);
        if (!in) continue;
        u32 m = (winin >> (w * 8)) & 0x3F;
        for (int x = 0; x < 256; x++) {
            int inside = x1 <= x2 ? (x >= x1 && x < x2) : (x >= x1 || x < x2);
            if (inside) L->mask[x] = (u8)m;
        }
    }
}

/* blend15 with the three channels side by side, 10 bits apart (31 * 16 * 2 < 1024): two products instead of six, and
 * the same result (a channel over 31 is set to 31) - used by nds_blend_paint's lines */
static inline u32 spread15(u32 c) { return (c & 0x1F) | (c & 0x3E0) << 5 | (c & 0x7C00) << 10; }
static inline u16 blend15w(u16 a, u16 b, u32 eva, u32 evb) {
    u32 s = ((spread15(a) * eva + spread15(b) * evb) >> 4) & 0x03F0FC3Fu;
    u32 o = s & 0x02008020u;
    s = (s | (o - (o >> 5))) & 0x01F07C1Fu;
    return (u16)((s & 0x1F) | ((s >> 5) & 0x3E0) | ((s >> 10) & 0x7C00));
}

static inline u16 blend15(u16 a, u16 b, u32 eva, u32 evb) {
    u32 r = ((a & 31) * eva + (b & 31) * evb) >> 4;
    u32 g = (((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb) >> 4;
    u32 bl = (((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb) >> 4;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    return (u16)(r | (g << 5) | (bl << 10));
}

static inline u16 lighten(u16 c, u32 evy) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (u16)((r + ((31 - r) * evy >> 4)) | ((g + ((31 - g) * evy >> 4)) << 5) | ((b + ((31 - b) * evy >> 4)) << 10));
}

static inline u16 darken(u16 c, u32 evy) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (u16)((r - (r * evy >> 4)) | ((g - (g * evy >> 4)) << 5) | ((b - (b * evy >> 4)) << 10));
}

/* lighten and darken with the channels 10 bits apart (spread15): one product instead of three, the same result */
static inline u32 unspread15(u32 s) { return (s & 0x1F) | ((s >> 5) & 0x3E0) | ((s >> 10) & 0x7C00); }
static inline u16 lightenw(u16 c, u32 evy) {
    u32 s = spread15(c);
    return (u16)unspread15(s + ((((0x01F07C1Fu - s) * evy) >> 4) & 0x01F07C1Fu));
}
static inline u16 darkenw(u16 c, u32 evy) {
    u32 s = spread15(c);
    return (u16)unspread15(s - (((s * evy) >> 4) & 0x01F07C1Fu));
}

/* nds_capture_3d (Zoo Tycoon DS) : capture (DISPCAPCNT) de la source A seule, 256x192, dans la banque que le mode 2 affiche ;
 * renvoie 1 pour la 3D seule (bit 24), 2 pour l'image du moteur principal (2D + 3D), 0 sinon */
extern const u32 nds_capture_3d;
extern const u32 nds_3d_bright; /* per game (games/patches.json): brightness changes on the 3D (lines) */
extern const u32 nds_paint_skip; /* per game: a background line that bg_text found empty is not painted (lines) */
extern const u32 nds_blend_paint; /* per game (games/patches.json): the two top layers painted, without a window (lines) */
extern const u32 nds_semi_paint; /* per game: painted lines also with second targets but no first target (lines) */
/* nds_blend_fast (Pokemon Black 2: the flashes, fades and window wipe of the battle intro, ~10-15 ms of lines per
 * engine): nds_blend_paint's lines also with windows - a layer is painted only where the window shows it, as the search
 * of the other lines skips it - and finished by a loop of their own: the blending choices taken once per line, the mask
 * read only with windows, empty background rows skipped (nds_paint_skip) - with the same colours */
extern const u32 nds_blend_fast;
/* nds_paint_second (Super Mario 64 DS's title, Mario's face: alpha mode, a second target, no first target): with no
 * first target only a semi-transparent object could blend (the 3D goes over the layer below it either way), so a line
 * without such an object is painted (lines) */
extern const u32 nds_paint_second;
/* nds_capture_blend (Pokemon Black 2's title, motion blur): also source A blended with source B = the displayed bank itself,
 * (A x EVA + B x EVB) / 16, done on the PC-resolution image (engine_output); returns 3 when A is the 3D alone, 4 when A is
 * the engine's image (2D + 3D) */
extern const u32 nds_capture_blend;
static int capture_shown(const Eng *e) {
    u32 cap = *(const u32 *)(e->io + 0x64);
    if (!(cap >> 31) || ((cap >> 20) & 3) != 3 || ((cap >> 18) & 3) != 0 || ((cap >> 16) & 3) != ((e->dispcnt >> 18) & 3))
        return 0;
    u32 src = (cap >> 29) & 3;
    if (src == 0) return cap >> 24 & 1 ? 1 : 2;
    if (nds_capture_blend && src >= 2 && !(cap >> 25 & 1) && ((cap >> 26) & 3) == 0) return cap >> 24 & 1 ? 3 : 4;
    return 0;
}

typedef struct { Eng e; u32 *screen; volatile long next; } Band;
#define STRIP 8 /* lines per piece of work: the helper threads take pieces as they come (core 1 is slower on the 3DS) */
static Line band_lines[8] __attribute__((aligned(8))); /* one per band: MAX_THREADS below */

/* lines y0..y1-1 of an engine in the 2D modes */
/* the kind of background n in a mode: 0 text, 1 affine, 2 extended (lines) */
static int bg_kind(u32 mode, int n) {
    int kind = 0; /* texte */
    if (n == 2) kind = mode == 2 || mode == 4 ? 1 : mode == 5 ? 2 : 0;
    if (n == 3) kind = mode == 1 || mode == 2 ? 1 : mode >= 3 ? 2 : 0;
    if (mode == 6) kind = n == 2 ? 2 : 0;
    return kind;
}

/* nds_gpu_compose (painted lines): each shown extended background with a 16-bit map of up to 256x256 pixels is drawn
 * once for the frame into store (2 x 256 x 256), what bg_extended would read pixel by pixel - map entry, tile, palette */
static void aff_prepare(Eng *e, u16 *store) {
    e->aff[0] = e->aff[1] = 0;
    if (!e->paint) return;
    u32 mode = e->dispcnt & 7;
    const u8 *vram = e->vram_bg;
    const u32 vmask = e->bg_mask;
    const u16 *pal = (const u16 *)e->pal_bg;
    for (int n = 2; n < 4; n++) {
        if (!((e->dispcnt >> (8 + n)) & 1) || bg_kind(mode, n) != 2) continue;
        u32 cnt = io16(e, 8 + n * 2);
        if (cnt & 0x80) continue; /* a bitmap: one read per pixel already */
        u32 size = 128u << (cnt >> 14);
        if (size > 256) continue;
        u32 cb = ((cnt >> 2) & 15) * KB(16) + (e->main ? ((e->dispcnt >> 24) & 7) * KB(64) : 0);
        u32 sb = ((cnt >> 8) & 31) * KB(2) + (e->main ? ((e->dispcnt >> 27) & 7) * KB(64) : 0);
        const u8 *ext = ((e->dispcnt >> 30) & 1) ? e->bgext[n] : 0;
        u16 *dst = store + (n - 2) * 256 * 256;
        for (u32 my = 0; my < size >> 3; my++)
            for (u32 mx = 0; mx < size >> 3; mx++) {
                u16 ent = *(const u16 *)(vram + ((sb + (my * (size >> 3) + mx) * 2) & vmask & ~1u));
                const u16 *epal = ext ? (const u16 *)(ext + (ent >> 12) * 512) : pal;
                for (u32 py = 0; py < 8; py++)
                    for (u32 px = 0; px < 8; px++) {
                        u32 fx = ent & 0x400 ? 7 - px : px, fy = ent & 0x800 ? 7 - py : py;
                        u8 c = vram[(cb + (ent & 0x3FF) * 64 + fy * 8 + fx) & vmask];
                        dst[(my * 8 + py) * size + mx * 8 + px] = c ? epal[c] & 0x7FFF : NOPIX;
                    }
            }
        e->aff[n - 2] = dst;
    }
}

static void lines(const Eng *e, u32 *screen, int y0, int y1) {
    Line *L = e->ln;
    u32 mode = e->dispcnt & 7;
    u16 backdrop = pal16(e->pal_bg, 0);
    u32 bldcnt = io16(e, 0x50), bldalpha = io16(e, 0x52), bldy = io16(e, 0x54) & 31;
    u32 eva = bldalpha & 31, evb = (bldalpha >> 8) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (bldy > 16) bldy = 16;
    u32 bm = (bldcnt >> 6) & 3;
    int f3d = e->main && (e->dispcnt & 8) && (e->dispcnt & 0x100);
    /* no window, no second target, no brightness change: a pixel is its top layer (or the 3D over the layer below
     * it), as the search below finds it - the layers are painted from the back, the 3D marks what it covers */
    int paint = e->paint && !((e->dispcnt >> 13) & 7) && !((bldcnt >> 8) & 0x3F) && (bm < 2 || !(bldcnt & 0x3F) || !bldy);
    /* nds_paint_second: painted when the line shows no semi-transparent object (below) */
    const int paint_nd = !paint && nds_paint_second && e->paint && !((e->dispcnt >> 13) & 7) && !(bldcnt & 0x3F);
    /* nds_blend_paint (Pokemon Black 2's battle: alpha blending, no window): every layer shows everywhere, so the two
     * top layers of a pixel - those the search below finds - are painted from the back, a layer at a time */
    /* nds_semi_paint (Pokemon HeartGold's bottom screen during events: second targets, no first target, no window):
     * only a semi-transparent object can blend, over the layer just below it, so the layers are painted as above and
     * such an object pixel is blended with what is painted under it when that layer is a second target */
    int psemi = !paint && nds_semi_paint && e->paint && !((e->dispcnt >> 13) & 7) && !(bldcnt & 0x3F) && !f3d;
    u8 lay[psemi ? 256 : 1];
    const int win = (e->dispcnt >> 13) & 7;
    int paint2 = !paint && !psemi && nds_blend_paint && e->paint && (!win || nds_blend_fast);
    u32 pk1[paint2 ? 256 : 1], pk2[paint2 ? 256 : 1]; /* the two top layers of a pixel: colour | layer << 16 */
    for (int y = y0; y < y1; y++) {
        u32 cnts[4], prio[4];
        int on[4];
        for (int n = 0; n < 4; n++) {
            cnts[n] = io16(e, 8 + n * 2);
            prio[n] = cnts[n] & 3;
            on[n] = (e->dispcnt >> (8 + n)) & 1;
            if (!on[n]) continue;
            if (n == 0 && f3d) {
                if (!paint) /* painting marks the 3D directly */
                    for (int x = 0; x < 256; x++) L->bg[0][x] = PIX3D;
                continue;
            }
            int kind = bg_kind(mode, n);
            L->bgany[n] = 1;
            if (kind == 0) bg_text(e, n, y, cnts[n]);
            else if (kind == 1) bg_affine(e, n, y, cnts[n]);
            else bg_extended(e, n, y, cnts[n]);
        }
        render_objs(e, y);
        u32 *out = e->tex ? L->rows[y & 7] : screen + y * 256;
        int lpaint = paint;
        if (paint_nd) { /* render_objs fills semi a word at a time: band_lines is aligned */
            const u32 *sw = (const u32 *)L->semi;
            u32 any = 0;
            for (int i = 0; i < 64; i++) any |= sw[i];
            lpaint = !any;
        }
        if (psemi) {
            for (int x = 0; x < 256; x++) { out[x] = backdrop; lay[x] = 5; }
            for (int p = 3; p >= 0; p--) {
                for (int n = 3; n >= 0; n--) {
                    if (!on[n] || prio[n] != (u32)p) continue;
                    const u16 *bg = L->bg[n];
                    for (int x = 0; x < 256; x++)
                        if (bg[x] != NOPIX) { out[x] = bg[x]; lay[x] = (u8)n; }
                }
                if ((L->oprio >> p) & 1)
                    for (int x = 0; x < 256; x++)
                        if (L->obj[x] != NOPIX && L->prio[x] == p) {
                            u16 c = L->obj[x];
                            out[x] = L->semi[x] && ((bldcnt >> (8 + lay[x])) & 1) ? blend15(c, (u16)out[x], eva, evb) : c;
                            lay[x] = 4;
                        }
            }
#ifdef __3DS__
            if (e->tex && ((y & 7) == 7 || y == y1 - 1)) layer_rows(L, e->tex, y0, y, f3d, layer16 && !e->main);
#endif
            continue;
        }
        if (lpaint) {
            for (int x = 0; x < 256; x++) out[x] = backdrop;
            for (int p = 3; p >= 0; p--) {
                for (int n = 3; n >= 0; n--) { /* the lower number in front, at one priority */
                    if (!on[n] || prio[n] != (u32)p) continue;
                    if (n == 0 && f3d) { /* the 3D everywhere, over what is below it */
                        for (int x = 0; x < 256; x++) out[x] |= K_3D << 16;
                        continue;
                    }
                    if (nds_paint_skip && !L->bgany[n]) continue; /* nothing of it on this line */
                    const u16 *bg = L->bg[n];
                    for (int x = 0; x < 256; x++) {
                        u32 c = bg[x];
                        if (c == NOPIX) continue;
                        out[x] = c == PIX3D ? out[x] | K_3D << 16 : c;
                    }
                }
                if ((L->oprio >> p) & 1) /* an object in front of the backgrounds of its priority */
                    for (int x = 0; x < 256; x++)
                        if (L->obj[x] != NOPIX && L->prio[x] == p) out[x] = L->obj[x];
            }
#ifdef __3DS__
            if (e->tex && ((y & 7) == 7 || y == y1 - 1)) layer_rows(L, e->tex, y0, y, f3d, layer16 && !e->main);
#endif
            continue;
        }
        int fast = paint2 && nds_blend_fast;
        if (!fast || win) compute_windows(e, y);
        if (paint2) {
            u32 bd = backdrop | 5u << 16;
            const u8 *mk = L->mask;
            for (int x = 0; x < 256; x++) pk1[x] = pk2[x] = bd;
            for (int p = 3; p >= 0; p--) {
                for (int n = 3; n >= 0; n--) {
                    if (!on[n] || prio[n] != (u32)p) continue;
                    const u16 *bg = L->bg[n];
                    u32 tag = (u32)n << 16;
                    if (fast && nds_paint_skip && !L->bgany[n] && !(n == 0 && f3d)) continue; /* nothing of it on this line (the 3D sets no bgany) */
                    if (fast && win) { /* only where the window shows the layer */
                        for (int x = 0; x < 256; x++) {
                            u32 c = bg[x];
                            if (c == NOPIX || !((mk[x] >> n) & 1)) continue;
                            pk2[x] = pk1[x];
                            pk1[x] = c | tag;
                        }
                        continue;
                    }
                    for (int x = 0; x < 256; x++) {
                        u32 c = bg[x];
                        if (c == NOPIX) continue;
                        pk2[x] = pk1[x];
                        pk1[x] = c | tag;
                    }
                }
                if ((L->oprio >> p) & 1)
                    for (int x = 0; x < 256; x++)
                        if (L->obj[x] != NOPIX && L->prio[x] == p && (!fast || !win || (mk[x] & 16))) {
                            pk2[x] = pk1[x];
                            pk1[x] = L->obj[x] | 4u << 16;
                        }
            }
        }
        if (fast) { /* the loop below: effects where the window lets them through (everywhere without windows) */
            const u32 first = bldcnt & 0x3F, second = (bldcnt >> 8) & 0x3F;
            const int over3d = nds_3d_bright && (bldcnt & 1) && bm >= 2 && bldy;
            const int brt = bm >= 2 && bldy ? (int)bm : 0;
            const u8 *semi = L->semi, *mk = L->mask;
            for (int x = 0; x < 256; x++) {
                u32 k1 = pk1[x], k2 = pk2[x];
                u32 c1 = k1 & 0xFFFF, l1 = k1 >> 16, c2 = k2 & 0xFFFF;
                u32 eff = win ? (mk[x] >> 5) & 1 : 1;
                if (c1 == PIX3D) {
                    out[x] = over3d && eff ? PIXEL(bm == 2 ? 0x7FFF : 0, K_OVER, bldy) : PIXEL(c2 == PIX3D ? backdrop : c2, K_3D, 0);
                    continue;
                }
                u32 t1 = (first >> l1) & eff;
                if (((second >> (k2 >> 16)) & 1) && ((l1 == 4 && semi[x]) || (t1 && bm == 1))) {
                    out[x] = c2 == PIX3D ? PIXEL(c1, K_OVER, eva) : blend15w((u16)c1, (u16)c2, eva, evb);
                    continue;
                }
                if (t1 && brt) c1 = brt == 2 ? lightenw((u16)c1, bldy) : darkenw((u16)c1, bldy);
                out[x] = c1;
            }
#ifdef __3DS__
            if (e->tex && ((y & 7) == 7 || y == y1 - 1)) layer_rows(L, e->tex, y0, y, f3d, layer16 && !e->main);
#endif
            continue;
        }
        /* the shown backgrounds, by priority then number: the order in which a pixel looks for its two top layers */
        int order[4], nl = 0;
        for (u32 p = 0; p < 4; p++)
            for (int n = 0; n < 4; n++)
                if (on[n] && prio[n] == p) order[nl++] = n;
        for (int x = 0; x < 256; x++) {
            /* the two top layers, for blending; an object goes in front of the backgrounds of its priority */
            u16 c1 = backdrop, c2 = backdrop;
            int l1 = 5, l2 = 5;
            u32 mask = L->mask[x];
            int found = 0;
            if (paint2) {
                u32 k1 = pk1[x], k2 = pk2[x];
                c1 = (u16)k1; c2 = (u16)k2; l1 = (int)(k1 >> 16); l2 = (int)(k2 >> 16);
                goto picked;
            }
            u32 op = L->obj[x] != NOPIX && (mask & 16) ? L->prio[x] : 4; /* 4: no object, or already taken */
            for (int j = 0; j < nl; j++) {
                int n = order[j];
                if (op <= prio[n]) {
                    if (found == 0) { c1 = L->obj[x]; l1 = 4; } else { c2 = L->obj[x]; l2 = 4; }
                    op = 4;
                    if (++found == 2) break;
                }
                u16 c = L->bg[n][x];
                if (!(mask & (1u << n)) || c == NOPIX) continue;
                if (found == 0) { c1 = c; l1 = n; } else { c2 = c; l2 = n; }
                if (++found == 2) break;
            }
            if (found < 2 && op < 4) {
                if (found == 0) { c1 = L->obj[x]; l1 = 4; } else { c2 = L->obj[x]; l2 = 4; }
            }
        picked:
            if (c1 == PIX3D) {
                /* nds_3d_bright: a brightness change with the 3D as first target, where the window lets effects
                 * through (Super Mario 64 DS darkens the 3D behind its message text so): white or black over the
                 * 3D by bldy/16 - the colour over the 3D of compose_rows and the GPU composition */
                if (nds_3d_bright && (mask & 32) && (bldcnt & 1) && bm >= 2 && bldy) {
                    out[x] = PIXEL(bm == 2 ? 0x7FFF : 0, K_OVER, bldy);
                    continue;
                }
                /* la 3D devant : sa transparence laisse voir la couche suivante */
                out[x] = PIXEL(c2 == PIX3D ? backdrop : c2, K_3D, 0);
                continue;
            }
            int semi = l1 == 4 && L->semi[x];
            int blends = (semi || ((mask & 32) && ((bldcnt >> l1) & 1) && bm == 1)) && ((bldcnt >> (8 + l2)) & 1);
            if (c2 == PIX3D && blends) {
                out[x] = PIXEL(c1, K_OVER, eva);
                continue;
            }
            u16 col = c1;
            if (blends) col = paint2 ? blend15w(c1, c2, eva, evb) : blend15(c1, c2, eva, evb);
            else if ((mask & 32) && ((bldcnt >> l1) & 1)) {
                if (bm == 2) col = lighten(c1, bldy);
                else if (bm == 3) col = darken(c1, bldy);
            }
            out[x] = PIXEL(col, K_SOLID, 0);
        }
#ifdef __3DS__
        if (e->tex && ((y & 7) == 7 || y == y1 - 1)) layer_rows(L, e->tex, y0, y, f3d, layer16 && !e->main);
#endif
    }
}

static void lines_band(void *arg, int band, int bands) {
    Band *b = arg;
    Eng e = b->e;
    e.ln = &band_lines[band];
    for (;;) {
        int y = (int)__sync_fetch_and_add(&b->next, 1) * STRIP;
        if (y >= 192) return;
        lines(&e, b->screen, y, y + STRIP < 192 ? y + STRIP : 192);
    }
}

/* Les 256x192 pixels d'un moteur ; renvoie s'il montre la 3D */
void gx_wait(void); /* gx3d.c */

/* nds_engine_share (Pokemon HeartGold's battle: engine B takes the helper thread 23 ms, engine A and the 3D the render
 * thread 11 ms): the helper publishes engine B's lines here once its objects are listed, and the render thread, done
 * with its own work, takes the 8-line pieces left (share_help) with its own line buffers instead of waiting */
extern const u32 nds_engine_share;
static Band *volatile share_band;
/* nds_engine_share 2 (Pokemon Black 2's battle: engine A takes the render thread 15 ms, engine B the helper 13 ms): the
 * other way too - the render thread publishes engine A's lines, and the helper, done with engine B, takes the pieces left */
static Band *volatile share_band_a;

static int render_engine(const Eng *base, u32 *screen) {
    Eng e = *base;
    e.dispcnt = *(const u32 *)e.io;
    u32 dm = (e.dispcnt >> 16) & 3;
    int with3d = 0;
    int cap = e.main && dm == 2 && nds_capture_3d ? capture_shown(&e) : 0;
    if (cap == 2 || cap == 4) { /* la banque affichee recoit l'image du moteur (4 : melangee ensuite a la precedente) : on la montre directement, a la resolution du PC */
        e.dispcnt = (e.dispcnt & ~0x30000u) | 0x10000u;
        dm = 1;
    }
    if (dm == 0) {
        for (int i = 0; i < 256 * 192; i++) screen[i] = PIXEL(0x7FFF, K_SOLID, 0);
    } else if (cap == 1 || cap == 3) {
        /* la banque affichee recoit la capture de la 3D seule (3 : melangee ensuite a la precedente, engine_output), image par image : la 3D, directement, a la resolution du PC */
        for (int i = 0; i < 256 * 192; i++) screen[i] = PIXEL(0, K_3D, 0);
        with3d = 1;
    } else if (e.main && dm == 2) {
        const u16 *src = (const u16 *)snap.lcdc[(e.dispcnt >> 18) & 3];
        for (int i = 0; i < 256 * 192; i++) screen[i] = PIXEL(src[i] & 0x7FFF, K_SOLID, 0);
    } else {
        with3d = e.main && (e.dispcnt & 8) && (e.dispcnt & 0x100);
        static u8 objs[2][128];
        static u16 aff_store[2][2 * 256 * 256];
        obj_list(&e, objs[e.main ? 0 : 1]);
        aff_prepare(&e, aff_store[e.main ? 0 : 1]);
        Band b = {e, screen, 0};
        /* nds_gpu_compose: the render thread draws the lines alone - the helper thread on core 1 is held up now and then
         * (by up to 20 ms on the 3DS, waits the render thread would share) */
        if (e.tex && nds_engine_share && e.band == 1) { /* the helper thread's engine B (engine_job) */
            static Band sb;
            sb = b;
            __sync_synchronize();
            share_band = &sb;
            lines_band(&sb, e.band, 1);
        } else if (e.tex && nds_engine_share >= 2 && e.main) { /* engine A on the render thread */
            static Band sa;
            sa = b;
            __sync_synchronize();
            share_band_a = &sa;
            lines_band(&sa, e.band, 1);
        } else if (e.tex) lines_band(&b, e.band, 1);
        else if (e.solo) lines_band(&b, 0, 1);
        else gfx_parallel(lines_band, &b);
    }
    return with3d;
}

/* ------------------------------------------------------------------ fils de calcul */
#define MAX_THREADS 8
typedef void (*BandFn)(void *arg, int band, int bands);
static int pool_size;
static OsEvent pool_go[MAX_THREADS], pool_done[MAX_THREADS];
static volatile BandFn pool_fn;
static void *volatile pool_arg;

static void pool_thread(void *param) {
    int index = (int)(uptr)param;
    for (;;) {
        os_event_wait_frame(pool_go[index]);
        pool_fn(pool_arg, index + 1, pool_size + 1);
        os_event_set(pool_done[index]);
    }
}

/* nds_engine_split: fn(arg, 1..n-1, n) on the helper threads, while the current thread goes on; pool_join waits
 * (once: gfx_parallel waits first too, should it be called meanwhile) */
static int pool_async;

static void pool_start(BandFn fn, void *arg) {
    pool_fn = fn;
    pool_arg = arg;
    pool_async = 1;
    for (int i = 0; i < pool_size; i++) os_event_set(pool_go[i]);
}

/* nds_engine_share: the render thread draws engine B's pieces still free, then pool_join waits for the helper's last one */
static void share_help(void) {
    Band *sb = share_band;
    if (!sb || pool_size + 1 >= MAX_THREADS) return; /* not published yet: the helper draws it all */
    __sync_synchronize();
    lines_band(sb, pool_size + 1, 1);
}

static void pool_join(void) {
    if (!pool_async) return;
    for (int i = 0; i < pool_size; i++) os_event_wait_frame(pool_done[i]);
    pool_async = 0;
}

/* appelle fn(arg, 0..n-1, n) ; le fil courant fait la bande 0 */
void gfx_parallel(BandFn fn, void *arg) {
    pool_join();
    pool_fn = fn;
    pool_arg = arg;
    for (int i = 0; i < pool_size; i++) os_event_set(pool_go[i]);
    fn(arg, 0, pool_size + 1);
    for (int i = 0; i < pool_size; i++) os_event_wait_frame(pool_done[i]);
}

/* ------------------------------------------------------------------ assemblage */
#ifdef __3DS__
#define MAX_F 1
#else
#define MAX_F 4
#endif
BIG(u32, raw, 2, [256 * 192]);
BIG(u32, fine_a, 2, [256 * MAX_F * 192 * MAX_F]);
BIG(u32, fine_b, 2, [256 * 2 * 192 * 2]);
BIG(u32, raw_seen, 2, [256 * 192]);
static int fine_seen[2];
static u8 to8[32];

/* Scale2x : un pixel devient quatre, les marches d'escalier s'adoucissent sans flou */
typedef struct { const u32 *in; int w, h; u32 *out; } Scale;

static void scale2x_band(void *arg, int band, int bands) {
    const Scale *sc = arg;
    const u32 *in = sc->in;
    int w = sc->w, h = sc->h;
    u32 *out = sc->out;
    for (int y = h * band / bands; y < h * (band + 1) / bands; y++) {
        const u32 *up = in + (y ? y - 1 : y) * w, *cur = in + y * w, *dn = in + (y + 1 < h ? y + 1 : y) * w;
        u32 *o0 = out + y * 2 * w * 2, *o1 = o0 + w * 2;
        for (int x = 0; x < w; x++) {
            u32 b = up[x], d = cur[x ? x - 1 : x], e = cur[x], f = cur[x + 1 < w ? x + 1 : x], h2 = dn[x];
            if (b != h2 && d != f) {
                o0[x * 2] = d == b ? d : e;
                o0[x * 2 + 1] = b == f ? f : e;
                o1[x * 2] = d == h2 ? d : e;
                o1[x * 2 + 1] = h2 == f ? f : e;
            } else {
                o0[x * 2] = o0[x * 2 + 1] = o1[x * 2] = o1[x * 2 + 1] = e;
            }
        }
    }
}

static void scale2x(const u32 *in, int w, int h, u32 *out) {
    Scale sc = {in, w, h, out};
    gfx_parallel(scale2x_band, &sc);
}

#ifdef __3DS__
#define FRAME_STRIDE 256 /* present.c : MAX_W */
#define FRAME_ROWS 192   /* present.c : MAX_H */
#else
#define FRAME_STRIDE 2688 /* present.c : MAX_W */
#define FRAME_ROWS 1152
#endif
typedef struct {
    const u32 *fine; /* 2D affinee, F fois 256x192 */
    int f, k, w, h, margin, with3d;
    const u32 *color3d;
    u32 *out;
    u32 bright_mode, bright;
    volatile long next; /* next piece of STRIP rows */
} Compose;

static inline u32 rgb15(u32 c) { return to8[c & 31] | ((u32)to8[(c >> 5) & 31] << 8) | ((u32)to8[(c >> 10) & 31] << 16); }

static inline u32 mix_rgb(u32 a, u32 b, u32 t) { /* t sur 256 : a*t + b*(256-t) */
    u32 u = 256 - t;
    u32 rb = (((a & 0xFF00FF) * t + (b & 0xFF00FF) * u) >> 8) & 0xFF00FF;
    u32 g = (((a & 0xFF00) * t + (b & 0xFF00) * u) >> 8) & 0xFF00;
    return rb | g;
}

static void compose_rows(const Compose *c, int y0, int y1) {
    int span = 256 * c->f;
    for (int y = y0; y < y1; y++) {
        int row = y * c->f / c->k;
        const u32 *fine = c->fine + row * span;
        const u32 *d3 = c->color3d + y * c->w;
        u32 *out = c->out + y * FRAME_STRIDE;
        for (int x = 0; x < c->w; x++) {
            int cx = x - c->margin;
            u32 p;
            if (cx >= 0 && cx < 256 * c->k) p = fine[cx * c->f / c->k];
            else p = c->with3d ? PIXEL(0, K_3D, 0) : PIXEL(0, K_SOLID, 0);
            u32 kind = (p >> 16) & 3;
            u32 rgb = rgb15(p);
            if (kind != K_SOLID && c->with3d) {
                u32 s = d3[x];
                u32 a = s >> 24;
                u32 back = kind == K_3D ? rgb : 0;
                u32 scene = a >= 255 ? (s & 0xFFFFFF) : mix_rgb(s, back, a + (a >> 7));
                rgb = kind == K_3D ? scene : mix_rgb(rgb, scene, ((p >> 20) & 31) * 16);
            }
            if (c->bright_mode == 1) {
                u32 t = c->bright * 16;
                rgb = mix_rgb(0xFFFFFF, rgb, t);
            } else if (c->bright_mode == 2) {
                rgb = mix_rgb(0, rgb, c->bright * 16);
            }
            out[x] = rgb | 0xFF000000u;
        }
    }
}

static void compose_band(void *arg, int band, int bands) {
    Compose *c = arg;
    for (;;) {
        int y = (int)__sync_fetch_and_add(&c->next, 1) * STRIP;
        if (y >= c->h) return;
        compose_rows(c, y, y + STRIP < c->h ? y + STRIP : c->h);
    }
}

/* nds_capture_vram: the capture asked for, of source A (the engine's picture, or the 3D alone) at the DS's size, before
 * MASTER_BRIGHT as on the DS: each DS pixel from its 2D pixel and the 3D at the middle of it, 15 bits with the alpha bit,
 * into the bank at the write offset (the bank's 128 KB wrap). Sources B and A+B are not drawn. */
static void capv_write(const u32 *raw, const u32 *color3d, int k, int w, int margin) {
    capv_req = 0;
    __sync_synchronize();
    u32 cc = capv_reg; /* after clearing the request: a request made meanwhile stays */
    if ((cc >> 29) & 3) {
        static int warned;
        if (!warned) { warned = 1; nds_log("capture into VRAM: source %u is not drawn (nds_capture_vram)", (cc >> 29) & 3); }
        return;
    }
    static const u16 size_w[4] = {128, 256, 256, 256}, size_h[4] = {128, 64, 128, 192};
    int sw = size_w[(cc >> 20) & 3], sh = size_h[(cc >> 20) & 3], only3d = (cc >> 24) & 1;
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            u32 p = raw[y * 256 + x], kind = (p >> 16) & 3;
            u32 s = color3d ? color3d[(y * k + k / 2) * w + margin + x * k + k / 2] : 0, rgb, on = 1;
            if (only3d) {
                rgb = s & 0xFFFFFF;
                on = (s >> 24) != 0;
            } else {
                rgb = rgb15(p);
                if (kind != K_SOLID && color3d) { /* as compose_rows */
                    u32 a = s >> 24, back = kind == K_3D ? rgb : 0;
                    u32 scene = a >= 255 ? (s & 0xFFFFFF) : mix_rgb(s, back, a + (a >> 7));
                    rgb = kind == K_3D ? scene : mix_rgb(rgb, scene, ((p >> 20) & 31) * 16);
                }
            }
            capv_pix[y * sw + x] = (u16)((rgb >> 3 & 31) | (rgb >> 11 & 31) << 5 | (rgb >> 19 & 31) << 10 | on << 15);
        }
    int b = (cc >> 16) & 3;
    u32 ofs = ((cc >> 18) & 3) * 0x8000u;
    capv_take();
    u8 *bank = bank_cpu[b] ? (u8 *)DS(bank_cpu[b]) : bank_store[b];
    for (int y = 0; y < sh; y++) nds_copy(bank + ((ofs + (u32)(y * sw * 2)) & 0x1FFFF), capv_pix + y * sw, (u32)sw * 2);
    bank_gen[b]++;
    capv_give();
    capv_bank = b, capv_ofs = ofs, capv_w = sw, capv_h = sh;
    __sync_synchronize();
    capv_seq++;
}

/* nds_capture_vram: a copy taken before the last capture was written gets it in its copy of the bank (the game maps
 * the bank for its BG the frame after the capture, before the render thread wrote it) */
static void capv_patch(void) {
    if (snap.capv_seq == capv_seq) return;
    snap.capv_seq = capv_seq;
    int b = capv_bank;
    u8 v = snap.io[0x200 + vram_reg[b]];
    if (!(v & 0x80)) return;
    u32 addr = map_cpu(b, v & 7, (v >> 3) & 3);
    u8 *dst = addr >= 0x06000000u && addr < 0x06080000u ? snap.bg_a + (addr - 0x06000000u)
            : addr >= 0x06400000u && addr < 0x06440000u ? snap.obj_a + (addr - 0x06400000u)
            : (v & 7) == 0 ? snap.lcdc[b] : 0;
    if (!dst) return;
    for (int y = 0; y < capv_h; y++) nds_copy(dst + ((capv_ofs + (u32)(y * capv_w * 2)) & 0x1FFFF), capv_pix + y * capv_w, (u32)capv_w * 2);
}

/* --profile N : every N drawn frames, the average time of each drawing stage (microseconds) */
static s64 prof_t[6];
static u32 prof_n, prof_every;
static inline void prof_mark(int i, s64 *t) { s64 now = os_time_now(); prof_t[i] += now - *t; *t = now; }

/* nds_capture_3d : derniere image capturee (a la resolution du PC), remontree tant que la banque affichee n'en recoit pas d'autre */
static u32 *cap_out;
static int cap_bank = -1, cap_w, cap_h;

static void engine_output(const Eng *e, int index, int k, int w, int h, int margin, u32 *out, const u32 *color3d) {
    if (nds_capture_3d && e->main) {
        u32 dispcnt = *(const u32 *)e->io;
        Eng probe = *e;
        probe.dispcnt = dispcnt;
        int shown = ((dispcnt >> 16) & 3) == 2;
        if (shown && !capture_shown(&probe) && cap_bank == (int)((dispcnt >> 18) & 3) && cap_w == w && cap_h == h) {
            for (int y = 0; y < h; y++) nds_copy(out + y * FRAME_STRIDE, cap_out + y * w, w * 4);
            return;
        }
    }
    s64 pe = os_time_now();
    int with3d = render_engine(e, raw[index]);
    prof_t[4 + index] += os_time_now() - pe;
    gx_wait();
    /* affinage : deux fois tant que c'est utile ; refait seulement si l'ecran a change */
    int f = k >= 3 ? 4 : k >= 2 ? 2 : 1;
    const u32 *fine = f == 4 ? fine_a[index] : f == 2 ? fine_b[index] : raw[index];
    int same = fine_seen[index] == f;
    if (f == 1) fine_seen[index] = 1; /* nothing to refine: no comparison either */
    else {
        for (int i = 0; same && i < 256 * 192; i++) same = raw[index][i] == raw_seen[index][i];
        if (!same) {
            scale2x(raw[index], 256, 192, fine_b[index]);
            if (f == 4) scale2x(fine_b[index], 512, 384, fine_a[index]);
            nds_copy(raw_seen[index], raw[index], sizeof raw[index]);
            fine_seen[index] = f;
        }
    }
    u32 mb = *(const u16 *)(e->io + 0x6C);
    u32 bright = mb & 31;
    if (bright > 16) bright = 16;
    Compose c = {fine, f, k, w, h, margin, with3d, color3d, out, mb >> 14, bright, 0};
    if (e->solo) compose_band(&c, 0, 1);
    else gfx_parallel(compose_band, &c);
    if (capv_now && e->main) {
        capv_now = 0;
        capv_write(raw[index], with3d ? color3d : 0, k, w, margin);
    }
    if (nds_capture_3d && e->main) {
        u32 dispcnt = *(const u32 *)e->io;
        Eng probe = *e;
        probe.dispcnt = dispcnt;
        int cap = ((dispcnt >> 16) & 3) == 2 ? capture_shown(&probe) : 0;
        if (cap) {
            int had = cap_out && cap_bank == (int)((dispcnt >> 18) & 3) && cap_w == w && cap_h == h;
            if (!cap_out) cap_out = os_mem_alloc(0, FRAME_STRIDE * FRAME_ROWS * 4); /* present.c : MAX_W x MAX_H */
            if (cap >= 3) { /* (A x EVA + previous capture x EVB) / 16 per channel; no previous one: black */
                u32 cc = *(const u32 *)(e->io + 0x64), eva = cc & 31, evb = (cc >> 8) & 31;
                if (eva > 16) eva = 16;
                if (evb > 16) evb = 16;
                for (int y = 0; y < h; y++) {
                    u32 *o = out + y * FRAME_STRIDE;
                    const u32 *p = cap_out + y * w;
                    if (e->solo) /* nds_cap_gpu: the same sums, two channels at a time (10 bits each, clamped to 255) */
                        for (int x = 0; x < w; x++) {
                            u32 a = o[x], b = had ? p[x] : 0;
                            u32 lo = ((a & 0xFF00FFu) * eva + (b & 0xFF00FFu) * evb) >> 4 & 0x03FF03FFu;
                            u32 hi = (((a >> 8) & 0xFF00FFu) * eva + ((b >> 8) & 0xFF00FFu) * evb) >> 4 & 0x03FF03FFu;
                            u32 ol = (lo + 0x7F007F00u) & 0x80008000u, oh = (hi + 0x7F007F00u) & 0x80008000u; /* lanes over 255 */
                            lo = (lo | (ol >> 15) * 0xFFu) & 0xFF00FFu;
                            hi = (hi | (oh >> 15) * 0xFFu) & 0xFF00FFu;
                            o[x] = lo | hi << 8;
                        }
                    else
                    for (int x = 0; x < w; x++) {
                        u32 a = o[x], b = had ? p[x] : 0, r = 0;
                        for (int s = 0; s < 32; s += 8) {
                            u32 v = (((a >> s) & 255) * eva + ((b >> s) & 255) * evb) >> 4;
                            r |= (v > 255 ? 255 : v) << s;
                        }
                        o[x] = r;
                    }
                }
            }
            cap_w = w, cap_h = h;
            for (int y = 0; y < h; y++) nds_copy(cap_out + y * w, out + y * FRAME_STRIDE, w * 4);
            cap_bank = (int)((dispcnt >> 18) & 3);
        }
    }
}

/* ------------------------------------------------------------------ composition on the 3DS GPU (nds_gpu_compose) */
#ifdef __3DS__
#include "pica.h"
extern const u32 nds_gpu_compose;
void gx_release(void);    /* gx3d.c */
void gx_redraw(void);     /* gx3d.c */
int gx_gpu_picture(void); /* gx3d.c */
static int gpu_compose = -1;

/* the 256x192 pixels of an engine drawn without lines() (white, VRAM display) as its GPU texture */
typedef struct { const u32 *raw; u32 *tex; int with3d; volatile long next; int t16; const u32 *rgb; } Layer;

static void layer_band(void *arg, int band, int bands) {
    Layer *L = arg;
    for (;;) {
        int ty = (int)__sync_fetch_and_add(&L->next, 1); /* a row of tiles: 8 lines */
        if (ty >= 24) return;
        for (int r = 0; r < 8; r++) {
            if (L->rgb) { /* nds_cap_gpu: engine A's finished picture (8 bits per channel), 15 bits as the DS shows it */
                u32 row[256];
                const u32 *src = L->rgb + (ty * 8 + r) * FRAME_STRIDE;
                for (int x = 0; x < 256; x++) {
                    u32 c = src[x];
                    row[x] = PIXEL(((c >> 3) & 31) | ((c >> 11) & 31) << 5 | ((c >> 19) & 31) << 10, K_SOLID, 0);
                }
                layer_row(row, L->tex, ty * 8 + r, 0);
            } else if (L->t16) layer_row16(L->raw + (ty * 8 + r) * 256, (u16 *)L->tex, ty * 8 + r);
            else layer_row(L->raw + (ty * 8 + r) * 256, L->tex, ty * 8 + r, L->with3d);
        }
    }
}

/* nds_engine_split: engine B drawn by the first helper thread (band 1), while the render thread draws engine A */
typedef struct { Eng e; int with3d; s64 time; } EngJob;

static void engine_job(void *arg, int band, int bands) {
    (void)bands;
    if (band != 1) return;
    EngJob *j = arg;
    s64 t = os_time_now();
    j->with3d = render_engine(&j->e, raw[1]);
    Band *sa = nds_engine_share >= 2 ? share_band_a : 0; /* engine A's pieces still free (0: not published yet) */
    if (sa && pool_size + 2 < MAX_THREADS) {
        __sync_synchronize();
        lines_band(sa, pool_size + 2, 1);
    }
    j->time = os_time_now() - t;
}

extern const u32 nds_engine_split; /* per game (games/patches.json): both engines' lines at once (compose_gpu) */

/* only engines that draw lines: the others fill their texture with gfx_parallel, which needs the helper */
static int split_frame(const Eng *a, const Eng *b) {
    return nds_engine_split && pool_size >= 1 && ((*(const u32 *)a->io >> 16) & 3) == 1 && ((*(const u32 *)b->io >> 16) & 3) == 1;
}

static EngJob job;
static int first_with3d;

/* nds_engine_split, before the 3D (render_once): engine B to the helper thread, engine A drawn now - meanwhile the GPU
 * ends the last frame, for which pica_begin would otherwise wait */
static void compose_first(const Eng *a, const Eng *b, s64 *pt) {
    job.e = *b;
    job.e.paint = 1;
    job.e.tex = pica_layer(1);
    job.e.band = 1;
    share_band = share_band_a = 0;
    pool_start(engine_job, &job);
    Eng ep = *a;
    ep.paint = 1;
    ep.tex = pica_layer(0);
    s64 pe = os_time_now();
    first_with3d = render_engine(&ep, raw[0]);
    prof_t[4] += os_time_now() - pe;
    prof_mark(1, pt);
}

/* nds_cap_gpu, before the 3D: engine B alone to the helper thread (engine A is composed by the CPU, render_once) */
static void compose_b_first(const Eng *b) {
    job.e = *b;
    job.e.paint = 1;
    job.e.tex = pica_layer(1);
    job.e.band = 1;
    share_band = share_band_a = 0;
    pool_start(engine_job, &job);
}

/* the frame of render_once, both engines put on the screens by the GPU; first: compose_first drew engine A (or, with
 * a_raw, only engine B was started: a_raw is engine A's finished picture, 8 bits per channel, its brightness applied) */
static void compose_gpu(const Eng *a, const Eng *b, int top_engine, s64 *pt, int first, const u32 *a_raw) {
    PicaScreen scr[2];
    int split = first || split_frame(a, b);
    if (split && !first) {
        job.e = *b;
        job.e.paint = 1;
        job.e.tex = pica_layer(1);
        job.e.band = 1;
        share_band = share_band_a = 0;
        pool_start(engine_job, &job);
    }
    for (int i = 0; i < 2; i++) {
        Eng ep = *(i ? b : a);
        const Eng *e = &ep;
        ep.paint = 1;
        ep.tex = pica_layer(i);
        int with3d;
        if (!i && a_raw) with3d = 0;
        else if (!i && first) with3d = first_with3d;
        else if (i && split) {
            if (nds_engine_share) share_help();
            pool_join();
            with3d = job.with3d;
            prof_t[5] += job.time;
        } else {
            s64 pe = os_time_now();
            with3d = render_engine(e, raw[i]);
            prof_t[4 + i] += os_time_now() - pe;
        }
        u32 dm = (*(const u32 *)e->io >> 16) & 3;
        if (dm == 0 || (e->main && dm == 2) || (!i && a_raw)) { /* render_engine filled raw without lines() */
            Layer L = {raw[i], ep.tex, with3d, 0, layer16 && i == 1, !i ? a_raw : 0};
            /* nds_cap_gpu: engine A's picture is converted by the render thread alone, while the helper still draws
             * engine B (gfx_parallel would first wait for it) */
            if (!i && a_raw && first) layer_band(&L, 0, 1);
            else gfx_parallel(layer_band, &L);
        }
        u32 mb = *(const u16 *)(e->io + 0x6C);
        scr[i].with3d = with3d;
        scr[i].bright_mode = !i && a_raw ? 0 : (int)(mb >> 14);
        scr[i].bright = !i && a_raw ? 0 : (int)(mb & 31) > 16 ? 16 : (int)(mb & 31);
        scr[i].wide = 0;
        if (pica_wide() && with3d && !(!i && a_raw)) {
            /* nds_wide: the 3D across the wide top screen, unless the frame is captured or a BG lies behind the 3D
             * (BG0; at the same priority the higher BG number is behind). Mode 2 allows BGs behind the 3D (a map that
             * fills the screen hides them) and checks the edges below instead. nds_wide_cap: a game that captures
             * every frame without showing the capture (Super Mario 64 DS) is widened all the same */
            extern const u32 nds_wide_cap; /* per game (games/patches.json) */
            u32 dc = *(const u32 *)e->io, p0 = io16(e, 8) & 3;
            int ok = nds_wide_cap || !(*(const u32 *)(e->io + 0x64) >> 31), behind = 0;
            for (int n = 1; n < 4; n++)
                if (((dc >> (8 + n)) & 1) && (io16(e, 8 + 2 * n) & 3u) >= p0) behind = 1;
            if (behind && pica_wide() != 2) ok = 0;
            u32 *side = ok ? pica_side() : 0;
            if (side) {
                /* the layer's edges for the sides, by row: the edge pixel where the 8 pixels at that edge are one
                 * (a veil, a bar, a box); else the backdrop with the 3D in front (a gauge or a sprite that touches
                 * the edge is not drawn out into a streak) */
                u32 bd = pal16(e->pal_bg, 0), none = (rg_px[bd & 0x3FF] | b_px[bd >> 10]) & ~0xFFu;
                const u32 *t = ep.tex;
                for (int y = 0; y < 192; y++) {
                    const u32 *row = t + (y >> 3) * 32 * 64;
                    const u8 *at = tile_at + (y & 7) * 8;
                    u32 l = row[at[0]], rr = row[31 * 64 + at[7]];
                    int lu = 1, ru = 1;
                    for (int x = 1; x < 8; x++) {
                        lu &= row[at[x]] == l;
                        ru &= row[31 * 64 + at[7 - x]] == rr;
                    }
                    if (pica_wide() == 2) { /* mode 2: a dithered bar (two colours by turns, one alpha): their mean */
                        u32 l2 = row[at[1]], r2 = row[31 * 64 + at[6]];
                        int la = !lu && !((l ^ l2) & 0xFF), ra = !ru && !((rr ^ r2) & 0xFF);
                        for (int x = 2; x < 8; x++) {
                            la &= row[at[x]] == (x & 1 ? l2 : l);
                            ra &= row[31 * 64 + at[7 - x]] == (x & 1 ? r2 : rr);
                        }
                        if (la) l = (l & l2) + (((l ^ l2) & 0xFEFEFEFEu) >> 1), lu = 1;
                        if (ra) rr = (rr & r2) + (((rr ^ r2) & 0xFEFEFEFEu) >> 1), ru = 1;
                    }
                    if (behind) /* mode 2: a picture behind the 3D at an edge (alpha 0, not the backdrop): a 2D background
                                 * the 3D stands on, which the sides cannot extend; the frame stays 4:3 */
                        for (int x = 0; x < 8 && ok; x++) {
                            u32 pl = row[at[x]], pr = row[31 * 64 + at[x]];
                            if ((!(pl & 0xFF) && pl && pl != none) || (!(pr & 0xFF) && pr && pr != none)) ok = 0;
                        }
                    if (!ok) break;
                    u32 *d = side + (y >> 3) * 64;
                    d[at[0]] = lu ? l : none;
                    d[at[1]] = ru ? rr : none;
                }
            }
            scr[i].wide = ok;
        }
        prof_mark(1 + i, pt);
    }
    gx_release();
    pica_present(scr, top_engine);
    prof_mark(3, pt);
}

/* once, after the first gx_render (which decides whether the GPU draws the 3D) */
static int gpu_compose_on(void) {
    if (gpu_compose < 0) {
        extern const u32 nds_compose_switch;
        gpu_compose = nds_gpu_compose && (!nds_capture_3d || nds_compose_switch) && gx_gpu_picture() && pica_compose_init();
        for (int i = 0; i < 1024; i++) rg_px[i] = (u32)to8[i & 31] << 24 | (u32)to8[i >> 5] << 16 | 255;
        for (int i = 0; i < 32; i++) b_px[i] = (u32)to8[i] << 8;
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++)
                tile_at[y * 8 + x] = (u8)((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3));
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) tile_src[tile_at[y * 8 + x]] = (u16)(y * 256 + x);
        extern const u32 nds_layer16; /* per game (games/patches.json) */
        layer16 = gpu_compose && nds_layer16 && pica_layer16();
        if (nds_gpu_compose) nds_log("2D: %s", gpu_compose ? "composed by the GPU" : "the GPU composition cannot be used, CPU composition");
    }
    return gpu_compose;
}
#endif

/* ------------------------------------------------------------------ boucle du fil de rendu */
static u32 *back_top, *back_bottom;

static void render_once(void);

/* nds_gpu_compose: the game takes a snapshot at each VBlank, into the one the render thread does not draw; the render
 * thread, done with a frame, goes on at once with a newer one if there is one. The game's VBlanks come 12 to 20 ms
 * apart: a frame drawn in 14 ms would otherwise miss the next VBlank half of the time, and wait for the one after. */
static volatile int snap_lock, snap_ready; /* snap_ready: the other snapshot is newer than snap, and complete */

static void snap_lock_take(void) {
    while (__sync_lock_test_and_set(&snap_lock, 1)) {}
}

/* the game thread, at a VBlank */
static void snap_hand_over(void) {
    snap_lock_take();
    int w = snap_cur ^ 1; /* snap_cur changes only under the lock, and not while snap_ready is 0 */
    snap_ready = 0;
    __sync_lock_release(&snap_lock);
    snapshot_take(w);
    snap_lock_take();
    int start = !worker_busy;
    if (start) {
        snap_cur = w;
        worker_busy = 1;
    } else snap_ready = 1;
    __sync_lock_release(&snap_lock);
    if (start) os_event_set(worker_event);
}

/* the render thread, after a frame: 1 if it goes on with a newer snapshot, else it waits for the game's next VBlank */
static int snap_next(void) {
    snap_lock_take();
    int more = snap_ready;
    if (more) {
        snap_cur ^= 1;
        snap_ready = 0;
    } else worker_busy = 0;
    __sync_lock_release(&snap_lock);
    return more;
}

static void render_thread(void *arg) {
    for (;;) {
        os_event_wait(worker_event);
        render_once();
        while (SNAP_HAND_OVER && snap_next()) render_once();
    }
}


static void render_once(void) {
    if (!prof_every) {
        const char *v = 0;
        if (nds_arg("--profile", &v) && v) while (*v >= '0' && *v <= '9') prof_every = prof_every * 10 + *v++ - '0';
        if (!prof_every) prof_every = 0xFFFFFFFFu;
    }
    s64 pt = os_time_now();
    {
        int k, ds_width;
        present_config(&k, &ds_width);
        int w = ds_width * k, h = 192 * k;
        int margin = (w - 256 * k) / 2;
        present_back(&back_top, &back_bottom);
        if (nds_capture_vram) capv_patch();
        const int capv_frame = nds_capture_vram && capv_req; /* read once: this frame writes the capture asked for */
#ifdef __3DS__
        /* nds_compose_switch (Pokemon Black 2, with nds_capture_3d): a frame with a display capture on, or with engine A
         * showing a VRAM bank, is composed by the CPU (engine_output keeps the captures); the others by the GPU */
        extern const u32 nds_compose_switch;
        int cpu_frame = nds_compose_switch && ((*(const u32 *)(snap.io + 0x64) >> 31) || ((*(const u32 *)snap.io >> 16) & 3) == 2);
        if (capv_frame) cpu_frame = 1; /* capv_write needs engine A's picture and the 3D read back */
        static int last_gpu; /* the previous frame was composed by the GPU: its 3D picture was not read back */
        if (cpu_frame && last_gpu) gx_redraw();
#endif
        static const u8 *ext_a[4], *ext_b[4];
        for (int i = 0; i < 4; i++) {
            ext_a[i] = snap.has_bgext_a[i] ? snap.bgext_a[i] : 0;
            ext_b[i] = snap.has_bgext_b[i] ? snap.bgext_b[i] : 0;
        }
        Eng a = {1, 0, snap.io, snap.pal, snap.pal + 0x200, snap.bg_a, snap.obj_a, KB(512) - 1, KB(256) - 1, ext_a, snap.has_objext_a ? snap.objext_a : 0};
        Eng b = {0, 0, snap.io + 0x1000, snap.pal + 0x400, snap.pal + 0x600, snap.bg_b, snap.obj_b, KB(128) - 1, KB(128) - 1, ext_b, snap.has_objext_b ? snap.objext_b : 0};
#ifdef __3DS__
        /* nds_engine_split: both engines' lines before the 3D (gpu_compose and !cpu_frame: composed by the GPU below) */
        int first = gpu_compose == 1 && !cpu_frame && split_frame(&a, &b);
        if (first) compose_first(&a, &b, &pt);
        /* nds_cap_gpu (Pokemon Black 2's title: Kyurem's trail, engine A plus the previous capture blended into the bank
         * shown in display mode 2, every frame; ~19 ms per CPU-composed frame): such a frame composes only engine A on
         * the CPU (the capture needs its picture); engine B is drawn meanwhile by the helper thread as on the
         * GPU-composed frames, and the GPU puts both on the screens */
        extern const u32 nds_cap_gpu;
        int cap_gpu = nds_cap_gpu && cpu_frame && gpu_compose == 1 && nds_engine_split && pool_size >= 1 && k == 1 && w == 256 &&
                      ((*(const u32 *)b.io >> 16) & 3) == 1;
        static u32 *a_img; /* nds_cap_gpu: engine A's finished picture */
        if (cap_gpu && !a_img && !(a_img = os_mem_alloc(0, FRAME_STRIDE * FRAME_ROWS * 4))) cap_gpu = 0;
        if (cap_gpu) compose_b_first(&b);
        /* nds_cap_sharp (Pokemon Black 2's title, without nds_cap_gpu): such a frame is composed by the CPU as before,
         * both engines in order, but engine A's finished picture is put on the screen by the GPU with the other frames'
         * filter, instead of the nearest-pixel blit of the CPU frames (os_3ds.c) */
        extern const u32 nds_cap_sharp;
        int cap_sharp = !cap_gpu && nds_cap_sharp && cpu_frame && gpu_compose == 1 && k == 1 && w == 256;
        if (cap_sharp && !a_img && !(a_img = os_mem_alloc(0, FRAME_STRIDE * FRAME_ROWS * 4))) cap_sharp = 0;
#endif
        const u32 *color3d = gx_render(w, h, k, margin);
        capv_now = capv_frame;
        prof_mark(0, &pt);
        u32 pow = *(const u16 *)(snap.io + 0x304);
        u32 *sa = (pow >> 15) ? back_top : back_bottom, *sb = (pow >> 15) ? back_bottom : back_top;
#ifdef __3DS__
        last_gpu = gpu_compose_on() && !cpu_frame;
        if (last_gpu) compose_gpu(&a, &b, (pow >> 15) ? 0 : 1, &pt, first, 0);
        else if (cap_gpu) {
            /* engine A alone on this thread while the helper draws engine B (joined by compose_gpu) */
            Eng as = a;
            as.solo = 1;
            engine_output(&as, 0, k, w, h, margin, a_img, color3d);
            prof_mark(1, &pt);
            compose_gpu(&a, &b, (pow >> 15) ? 0 : 1, &pt, 1, a_img);
        } else if (cap_sharp) {
            engine_output(&a, 0, k, w, h, margin, a_img, color3d);
            prof_mark(1, &pt);
            compose_gpu(&a, &b, (pow >> 15) ? 0 : 1, &pt, 0, a_img);
        } else
#endif
        {
            engine_output(&a, 0, k, w, h, margin, sa, color3d);
            prof_mark(1, &pt);
            engine_output(&b, 1, k, w, h, margin, sb, color3d);
            prof_mark(2, &pt);
            present_flip(w, h, snap.frame);
            prof_mark(3, &pt);
        }
        if (++prof_n >= prof_every) {
            s64 us = os_time_freq() / 1000000;
            nds_log("profile: 3D %d us, engine A %d us, engine B %d us, flip %d us, 2D lines A %d us B %d us (%u frames)", (int)(prof_t[0] / us / prof_n),
                    (int)(prof_t[1] / us / prof_n), (int)(prof_t[2] / us / prof_n), (int)(prof_t[3] / us / prof_n),
                    (int)(prof_t[4] / us / prof_n), (int)(prof_t[5] / us / prof_n), prof_n);
#ifdef __3DS__
            extern void pica_smooth_report(void);
            pica_smooth_report();
#endif
            /* the game's own pace: its frames (VBlanks) per second since the last line */
            static s64 last_t;
            static u32 last_frame, last_swaps;
            extern u32 nds_swaps; /* gx3d.c: the game's 3D frames (SWAP_BUFFERS) */
            s64 now = os_time_now();
            if (last_t)
                nds_log("profile: game %d frames per second, %d 3D frames", (int)((s64)(snap.frame - last_frame) * os_time_freq() / (now - last_t)),
                        (int)((s64)(nds_swaps - last_swaps) * os_time_freq() / (now - last_t)));
            last_t = now;
            last_frame = snap.frame;
            last_swaps = nds_swaps;
            for (int i = 0; i < 6; i++) prof_t[i] = 0;
            prof_n = 0;
        }
        if (!SNAP_HAND_OVER) worker_busy = 0; /* else snap_next */
    }
}

/* appele au VBlank par le fil du jeu */
void gfx_render(void) {
    static int started;
    if (!started) {
        started = 1;
        for (int i = 0; i < 32; i++) to8[i] = (u8)(i * 255 / 31);
        int cores = os_cpu_count();
        pool_size = cores > 4 ? (cores - 3 > MAX_THREADS - 1 ? MAX_THREADS - 1 : cores - 3) : 1;
        for (int i = 0; i < pool_size; i++) {
            pool_go[i] = os_event_create();
            pool_done[i] = os_event_create();
            os_thread_start(pool_thread, (void *)(uptr)i, 0x40000);
        }
        worker_event = os_event_create();
        if (!nds_fixed_clock) os_thread_start(render_thread, 0, 0x40000);
    }
    gx_begin_frame();
    /* nds_capture_3d : la capture finit a l'image, comme sur la console (bit 31 de DISPCAPCNT) ; la photo la garde ci-dessous */
    int cap_done = nds_capture_3d && (REG32(IO + 0x64) >> 31);
    if (nds_fixed_clock) { snapshot_take(snap_cur); if (cap_done) REG32(IO + 0x64) &= 0x7FFFFFFFu; render_once(); return; } /* chaque image, dans l'ordre */
    if (SNAP_HAND_OVER) {
        snap_hand_over();
        if (cap_done) REG32(IO + 0x64) &= 0x7FFFFFFFu;
        return;
    }
    /* nds_capture_blend: a capture asked on a frame that is not drawn goes to the next drawn one (Pokemon Black 2 asks
     * every other frame and about every other frame is drawn: the drawn ones could all miss it) */
    static u32 cap_pending;
    /* le dessin precedent n'est pas fini : cette image n'est pas dessinee, le jeu continue */
    if (worker_busy) {
        if (cap_done) {
            if (nds_capture_blend) cap_pending = REG32(IO + 0x64);
            REG32(IO + 0x64) &= 0x7FFFFFFFu;
        }
        return;
    }
    worker_busy = 1;
    snapshot_take(snap_cur);
    if (cap_pending && !cap_done) *(u32 *)(snap_buf[snap_cur].io + 0x64) = cap_pending;
    cap_pending = 0;
    if (cap_done) REG32(IO + 0x64) &= 0x7FFFFFFFu;
    os_event_set(worker_event);
}
