/* Moteur 3D du DS : commandes de geometrie -> liste de polygones -> image a la definition de la fenetre.
 * Le jeu remplit une liste ; a l'echange elle part au fil de rendu avec une copie des textures. */
#include "nitro.h"

typedef struct { s32 m[16]; } Mtx;
typedef struct { float x, y, z, w, r, g, b, s, t; u32 id; } Vtx;
typedef struct { Vtx v[10]; int n; u32 attr, tex, pal; int translucent; float ysort; Vtx src[4]; int src_n; u32 id; } Poly;

/* --interpolate, le mod 60 images/s : sans lui, rien de ce qu'il demande n'est calcule */
static inline int interp_on(void) {
    static int on = -1;
    if (on < 0) on = nds_arg("--interpolate", 0);
    return on;
}

#ifdef __3DS__ /* 3DS: the DS draws at most 2048 polygons per frame; 8192 x 5 lists are 30 MB of .bss */
#define MAX_POLYS 2048
#else
#define MAX_POLYS 8192
#endif
BIG(Poly, polys, 5, [MAX_POLYS]); /* 3 listes qui tournent, la precedente pour l'interpolation, et l'image intermediaire */
static int poly_count[5];
static int build = 0;
static int swap_pending, swap_flags, render_flags;

static Mtx proj, pos, vec, tex, clip;
static Mtx proj_stack[2], pos_stack[32], vec_stack[32], tex_stack[2];
static int proj_sp, pos_sp, tex_sp, mtx_mode;
static s32 cur_v[3];
static u32 cur_color = 0x7FFF;
static s32 cur_s, cur_t, raw_s, raw_t;
static u32 next_attr, cur_attr, cur_tex, cur_pal;
static u32 dif_amb, spe_emi;
static s32 light_vec[4][3];
static u32 light_col[4];
static u8 shininess[128];
static int use_shine;
static int prim, prim_count;
static Vtx prim_v[4];
static int vp_x1, vp_y1, vp_x2 = 255, vp_y2 = 191;
/* nds_gx_fast (Super Mario 64 DS): the 3D commands run on the game thread, inside its frame (the DS's geometry engine
 * works beside the CPU); the game waits two VBlanks after each SWAP_BUFFERS, so a frame of more than one VBlank of
 * work falls from 30 to 20 frames per second. Faster paths: the clip matrix in floats for the vertices (vertex), no
 * clipping work for a polygon inside all six planes (clip_poly), the FIFO words of a DMA read in one loop
 * (gx_fifo_block) */
extern const u32 nds_gx_fast;
static float clipf[16]; /* nds_gx_fast: clip / 4096^2 (rows 0-2), / 4096 (row 3) */
static int clipf_dirty = 1;
/* nds_gx_fast: inside a DMA block to the FIFO (gx_fifo_block) the clip matrix (position x projection, 64 products)
 * is computed once after a run of matrix commands, before the next command that is not one, or at the block's end;
 * the game cannot read the registers in the middle of the block (io.c calls gx_fifo_block only with nds_gx_fast) */
static int clip_defer, clip_pending;
/* nds_wide_aspect (Super Mario 64 DS): the game leaves out the objects outside its own 4:3 view before it draws
 * them, so the sides of the wide picture showed the level without them. Its cameras take this aspect instead
 * (nds_hook_wide_aspect: 5:3, the 320 pixels), and a projection that has it is drawn as it is, not narrowed */
static int proj_wide; /* the projection's aspect (width / height, from its first two rows) is 5:3 */

static void m_id(Mtx *m) {
    nds_zero(m, sizeof(*m));
    m->m[0] = m->m[5] = m->m[10] = m->m[15] = 0x1000;
}

/* out = a * b, au sens du DS (lignes) */
static void m_mul(Mtx *out, const Mtx *a, const Mtx *b) {
    Mtx r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            s64 s = 0;
            for (int k = 0; k < 4; k++) s += (s64)a->m[i * 4 + k] * b->m[k * 4 + j];
            r.m[i * 4 + j] = (s32)(s >> 12);
        }
    *out = r;
}

static void update_clip(void) {
    if (clip_defer) clip_pending = 1;
    else m_mul(&clip, &pos, &proj);
    extern const u32 nds_wide_aspect;
    if (nds_wide_aspect && mtx_mode == 0) { /* x scale = y scale / aspect: 5:3 within 2 % */
        s64 m0 = proj.m[0], m5 = proj.m[5];
        s64 d = m5 * 3 - m0 * 5;
        proj_wide = m0 > 0 && (d < 0 ? -d : d) * 50 <= m0 * 5;
    }
    clipf_dirty = 1;
}

static Mtx *cur_mtx(void) {
    return mtx_mode == 0 ? &proj : mtx_mode == 3 ? &tex : &pos;
}

static void mul_cur(const Mtx *b) {
    if (mtx_mode == 2) {
        Mtx t;
        m_mul(&t, b, &vec);
        vec = t;
    }
    Mtx *c = cur_mtx();
    Mtx t;
    m_mul(&t, b, c);
    *c = t;
    if (mtx_mode != 3) update_clip();
}

/* MTX_TRANS: row 3 of the product of the translation matrix with c */
static void trans_rows(Mtx *c, s32 x, s32 y, s32 z) {
    for (int j = 0; j < 4; j++)
        c->m[12 + j] = (s32)(((s64)x * c->m[j] + (s64)y * c->m[4 + j] + (s64)z * c->m[8 + j] + (s64)4096 * c->m[12 + j]) >> 12);
}

static void load_cur(const Mtx *b) {
    if (mtx_mode == 2) vec = *b;
    *cur_mtx() = *b;
    if (mtx_mode != 3) update_clip();
}

/* ------------------------------------------------------------------ polygones */
static inline u32 c5(u32 c, int shift) { return (c >> shift) & 31; }

static void emit_poly(const Vtx *in, int n);
static float wide_x = 1.0f; /* nds_wide (3DS, gx3d_pica.c pica_wide): 256/320, the 3D drawn 320 pixels wide */

static void vertex(void) {
    s32 x = cur_v[0], y = cur_v[1], z = cur_v[2];
    Vtx o;
    if (nds_gx_fast) { /* single-precision sums instead of 64-bit ones and their conversions (library calls) */
        if (clipf_dirty) {
            for (int i = 0; i < 12; i++) clipf[i] = (float)clip.m[i] * (1.0f / (4096.0f * 4096.0f));
            for (int i = 12; i < 16; i++) clipf[i] = (float)clip.m[i] * (1.0f / 4096.0f);
            clipf_dirty = 0;
        }
        float fx = (float)x, fy = (float)y, fz = (float)z;
        o.x = fx * clipf[0] + fy * clipf[4] + fz * clipf[8] + clipf[12];
        o.y = fx * clipf[1] + fy * clipf[5] + fz * clipf[9] + clipf[13];
        o.z = fx * clipf[2] + fy * clipf[6] + fz * clipf[10] + clipf[14];
        o.w = fx * clipf[3] + fy * clipf[7] + fz * clipf[11] + clipf[15];
    } else {
        o.x = ((s64)x * clip.m[0] + (s64)y * clip.m[4] + (s64)z * clip.m[8] + (s64)4096 * clip.m[12]) / (4096.0f * 4096.0f);
        o.y = ((s64)x * clip.m[1] + (s64)y * clip.m[5] + (s64)z * clip.m[9] + (s64)4096 * clip.m[13]) / (4096.0f * 4096.0f);
        o.z = ((s64)x * clip.m[2] + (s64)y * clip.m[6] + (s64)z * clip.m[10] + (s64)4096 * clip.m[14]) / (4096.0f * 4096.0f);
        o.w = ((s64)x * clip.m[3] + (s64)y * clip.m[7] + (s64)z * clip.m[11] + (s64)4096 * clip.m[15]) / (4096.0f * 4096.0f);
    }
    o.x *= proj_wide ? wide_x * 1.25f : wide_x; /* the game's reads (POS_TEST, the clip matrix) are not narrowed */
    o.r = (float)c5(cur_color, 0);
    o.g = (float)c5(cur_color, 5);
    o.b = (float)c5(cur_color, 10);
    u32 mode = cur_tex >> 30;
    if (mode == 3) {
        /* coordonnees de texture calculees depuis le sommet */
        o.s = (float)((((s64)x * tex.m[0] + (s64)y * tex.m[4] + (s64)z * tex.m[8]) >> 12) + raw_s * 16) / 256.0f;
        o.t = (float)((((s64)x * tex.m[1] + (s64)y * tex.m[5] + (s64)z * tex.m[9]) >> 12) + raw_t * 16) / 256.0f;
    } else {
        o.s = cur_s / 16.0f;
        o.t = cur_t / 16.0f;
    }
    /* ce que le jeu a donne, avant les matrices : un meme sommet garde cette valeur d'une image a l'autre */
    if (interp_on()) o.id = ((u32)x * 0x9E3779B1u) ^ ((u32)y * 0x85EBCA77u) ^ ((u32)z * 0xC2B2AE3Du) ^ ((u32)raw_s * 0x27D4EB2Fu) ^ ((u32)raw_t * 0x165667B1u);
    if (prim < 0) return;
    prim_v[prim_count++] = o;
    switch (prim) {
    case 0: /* triangles */
        if (prim_count == 3) { emit_poly(prim_v, 3); prim_count = 0; }
        break;
    case 1: /* quads */
        if (prim_count == 4) { emit_poly(prim_v, 4); prim_count = 0; }
        break;
    case 2: /* bande de triangles */
        if (prim_count == 3) {
            emit_poly(prim_v, 3);
            prim_v[0] = prim_v[1];
            prim_v[1] = prim_v[2];
            prim_count = 2;
            /* l'ordre alterne : on echange pour garder le meme sens */
            static int odd;
            (void)odd;
        }
        break;
    case 3: /* bande de quads */
        if (prim_count == 4) {
            Vtx q[4] = {prim_v[0], prim_v[1], prim_v[3], prim_v[2]};
            emit_poly(q, 4);
            prim_v[0] = prim_v[2];
            prim_v[1] = prim_v[3];
            prim_count = 2;
        }
        break;
    }
}

static int strip_flip;

static inline float plane(const Vtx *v, int p) {
    switch (p) {
    /* plus large que l'ecran : le format large montre ce que le DS coupait (MAX_WIDE / 256) */
    case 0: return v->w * 1.75f + v->x;
    case 1: return v->w * 1.75f - v->x;
    case 2: return v->w + v->y;
    case 3: return v->w - v->y;
    case 4: return v->w + v->z;
    default: return v->w - v->z;
    }
}

static void lerp(Vtx *o, const Vtx *a, const Vtx *b, float t) {
    o->x = a->x + (b->x - a->x) * t;
    o->y = a->y + (b->y - a->y) * t;
    o->z = a->z + (b->z - a->z) * t;
    o->w = a->w + (b->w - a->w) * t;
    o->r = a->r + (b->r - a->r) * t;
    o->g = a->g + (b->g - a->g) * t;
    o->b = a->b + (b->b - a->b) * t;
    o->s = a->s + (b->s - a->s) * t;
    o->t = a->t + (b->t - a->t) * t;
}

/* decoupage aux 6 plans ; a[] doit tenir 12 sommets. Rend le nombre de sommets, au plus 10, ou 0 si rien ne reste. */
static int clip_poly(Vtx *a, int n) {
    if (nds_gx_fast) { /* inside all six planes: the passes below would copy the same vertices six times */
        int in = 1;
        for (int i = 0; i < n && in; i++)
            for (int p = 0; p < 6; p++)
                if (plane(&a[i], p) < 0) {
                    in = 0;
                    break;
                }
        if (in) return n > 10 ? 10 : n;
    }
    Vtx b[12];
    int na = n;
    for (int p = 0; p < 6; p++) {
        int nb = 0;
        for (int i = 0; i < na; i++) {
            const Vtx *c = &a[i], *d = &a[i + 1 < na ? i + 1 : 0]; /* not % na: a library division per edge */
            float pc = plane(c, p), pd = plane(d, p);
            if (pc >= 0) b[nb++] = *c;
            if ((pc >= 0) != (pd >= 0) && nb < 11) lerp(&b[nb++], c, d, pc / (pc - pd));
            if (nb >= 11) break;
        }
        if (nb < 3) return 0;
        na = nb;
        for (int i = 0; i < na; i++) a[i] = b[i];
    }
    return na > 10 ? 10 : na;
}

extern const u32 nds_cull_det; /* per game (games/patches.json): the DS's front/back test, emit_poly */

static int cull_drop(const Vtx *a0, const Vtx *a1, const Vtx *a2);
static void poly_fill(Poly *q);

static void emit_poly(const Vtx *in, int n) {
    if (nds_gx_fast && !nds_cb.polygon && !interp_on()) {
        const Vtx *v[4] = {&in[0], &in[1], &in[2], &in[n > 3 ? 3 : 2]};
        if (prim == 2) { /* as below: every other triangle of a strip turns the other way */
            if (strip_flip) { const Vtx *t = v[1]; v[1] = v[2]; v[2] = t; }
            strip_flip = !strip_flip;
        }
        if (cull_drop(v[0], v[1], v[2])) return;
        int inside = 1;
        for (int i = 0; i < n && inside; i++)
            for (int p = 0; p < 6; p++)
                if (plane(v[i], p) < 0) {
                    inside = 0;
                    break;
                }
        Poly *q;
        if (inside) {
            if (poly_count[build] >= MAX_POLYS) return;
            q = &polys[build][poly_count[build]++];
            q->n = n;
            for (int i = 0; i < n; i++) q->v[i] = *v[i];
        } else {
            Vtx a[12];
            for (int i = 0; i < n; i++) a[i] = *v[i];
            int na = clip_poly(a, n);
            if (!na || poly_count[build] >= MAX_POLYS) return;
            q = &polys[build][poly_count[build]++];
            q->n = na;
            for (int i = 0; i < na; i++) q->v[i] = a[i];
        }
        poly_fill(q);
        return;
    }
    Vtx a[12];
    int na = n;
    for (int i = 0; i < n; i++) a[i] = in[i];
    if (nds_cb.polygon) {
        /* nds_vertex : les 9 premiers champs de Vtx, dans le meme ordre */
        float mv[4][9];
        for (int i = 0; i < n; i++) nds_copy(mv[i], &a[i], sizeof mv[i]);
        if (nds_mods_polygon(mv, n, cur_attr, cur_tex, cur_pal)) return;
        for (int i = 0; i < n; i++) nds_copy(&a[i], mv[i], sizeof mv[i]);
    }
    if (prim == 2) {
        /* dans une bande, un triangle sur deux a le sens inverse */
        if (strip_flip) { Vtx t = a[1]; a[1] = a[2]; a[2] = t; }
        strip_flip = !strip_flip;
    }
    /* face cachee */
    if (cull_drop(&a[0], &a[1], &a[2])) return;
    Vtx source[4];
    if (interp_on()) for (int i = 0; i < n; i++) source[i] = a[i];
    na = clip_poly(a, n);
    if (!na) return;
    if (poly_count[build] >= MAX_POLYS) return;
    Poly *q = &polys[build][poly_count[build]++];
    q->n = na;
    for (int i = 0; i < na; i++) q->v[i] = a[i];
    if (interp_on()) {
        q->src_n = n;
        q->id = cur_attr ^ (cur_tex * 31u) ^ (cur_pal * 131u);
        for (int i = 0; i < n; i++) {
            q->src[i] = source[i];
            q->id += source[i].id * source[i].id; /* sans ordre : une bande retourne un triangle sur deux */
        }
    }
    poly_fill(q);
}

/* the front/back test: 1 if the polygon of these first three vertices is not drawn */
static int cull_drop(const Vtx *a0, const Vtx *a1, const Vtx *a2) {
    if (nds_cull_det) {
        /* the DS's test: the sign of the determinant of the first three vertices' (x, y, w), as it is - also for a
         * polygon that reaches behind the camera (w < 0 at some vertex), where the correction below turns it the
         * wrong way and drops it; 0 is neither side and is kept */
        float d = a0->w * (a1->x * a2->y - a2->x * a1->y) - a1->w * (a0->x * a2->y - a2->x * a0->y) +
                  a2->w * (a0->x * a1->y - a1->x * a0->y);
        if (d > 0 && !(cur_attr & 0x80)) return 1;
        if (d < 0 && !(cur_attr & 0x40)) return 1;
    } else {
        float ax = a1->x * a0->w - a0->x * a1->w, ay = a1->y * a0->w - a0->y * a1->w;
        float bx = a2->x * a0->w - a0->x * a2->w, by = a2->y * a0->w - a0->y * a2->w;
        float area = ax * by - ay * bx;
        /* signe : w peut etre negatif avant decoupage, on le compense */
        float sign = a0->w * a1->w * a2->w;
        if (sign < 0) area = -area;
        int front = area > 0;
        if (front && !(cur_attr & 0x80)) return 1;
        if (!front && !(cur_attr & 0x40)) return 1;
    }
    return 0;
}

static void poly_fill(Poly *q) {
    q->attr = cur_attr;
    q->tex = cur_tex;
    q->pal = cur_pal;
    u32 alpha = (cur_attr >> 16) & 31;
    u32 fmt = (cur_tex >> 26) & 7;
    q->translucent = (alpha != 31 && alpha != 0) || fmt == 1 || fmt == 6;
}

static s32 sext10(u32 v) { return (s32)(v << 22) >> 22; }

static void normal(u32 p) {
    s32 n[3] = {sext10(p) << 3, sext10(p >> 10) << 3, sext10(p >> 20) << 3};
    if ((cur_tex >> 30) == 2) {
        /* coordonnees de texture depuis la normale */
        cur_s = (s32)(((s64)n[0] * tex.m[0] + (s64)n[1] * tex.m[4] + (s64)n[2] * tex.m[8]) >> 21) + raw_s;
        cur_t = (s32)(((s64)n[0] * tex.m[1] + (s64)n[1] * tex.m[5] + (s64)n[2] * tex.m[9]) >> 21) + raw_t;
    }
    s32 v[3];
    for (int i = 0; i < 3; i++) v[i] = (s32)(((s64)n[0] * vec.m[0 + i] + (s64)n[1] * vec.m[4 + i] + (s64)n[2] * vec.m[8 + i]) >> 12);
    int r = c5(spe_emi, 16), g = c5(spe_emi, 21), b = c5(spe_emi, 26);
    r <<= 0;
    for (int l = 0; l < 4; l++) {
        if (!(cur_attr & (1u << l))) continue;
        s32 d = -(s32)(((s64)light_vec[l][0] * v[0] + (s64)light_vec[l][1] * v[1] + (s64)light_vec[l][2] * v[2]) >> 12);
        s32 dif = d < 0 ? 0 : d > 0x1000 ? 0x1000 : d;
        /* reflet : direction moitie entre lumiere et vue (0,0,-1) */
        s32 hx = light_vec[l][0], hy = light_vec[l][1], hz = light_vec[l][2] - 0x1000;
        s32 sd = -(s32)(((s64)(hx / 2) * v[0] + (s64)(hy / 2) * v[1] + (s64)(hz / 2) * v[2]) >> 12);
        s32 spec = sd < 0 ? 0 : sd > 0x1000 ? 0x1000 : sd;
        spec = (s32)(((s64)spec * spec) >> 12);
        if (use_shine) spec = shininess[spec * 127 / 0x1000] << 4;
        u32 lc = light_col[l];
        r += (c5(spe_emi, 0) * c5(lc, 0) * spec >> 17) + (c5(dif_amb, 0) * c5(lc, 0) * dif >> 17) + (c5(dif_amb, 16) * c5(lc, 0) >> 5);
        g += (c5(spe_emi, 5) * c5(lc, 5) * spec >> 17) + (c5(dif_amb, 5) * c5(lc, 5) * dif >> 17) + (c5(dif_amb, 21) * c5(lc, 5) >> 5);
        b += (c5(spe_emi, 10) * c5(lc, 10) * spec >> 17) + (c5(dif_amb, 10) * c5(lc, 10) * dif >> 17) + (c5(dif_amb, 26) * c5(lc, 10) >> 5);
    }
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (b > 31) b = 31;
    cur_color = r | (g << 5) | (b << 10);
}

/* ------------------------------------------------------------------ commandes */
static const u8 param_count[256] = {
    [0x10] = 1, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x16] = 16, [0x17] = 12, [0x18] = 16, [0x19] = 12, [0x1A] = 9,
    [0x1B] = 3, [0x1C] = 3, [0x20] = 1, [0x21] = 1, [0x22] = 1, [0x23] = 2, [0x24] = 1, [0x25] = 1, [0x26] = 1,
    [0x27] = 1, [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 1, [0x30] = 1, [0x31] = 1, [0x32] = 1, [0x33] = 1,
    [0x34] = 32, [0x40] = 1, [0x50] = 1, [0x60] = 1, [0x70] = 3, [0x71] = 2, [0x72] = 1,
};

static void write_clip_readback(void) {
    for (int i = 0; i < 16; i++) REG32(IO + 0x640 + i * 4) = (u32)clip.m[i];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) REG32(IO + 0x680 + (i * 3 + j) * 4) = (u32)vec.m[i * 4 + j];
}

static void exec_cmd(u32 cmd, const u32 *p);

/* nds_swap_wait (Super Mario 64 DS): after SWAP_BUFFERS the DS geometry engine takes no command until the VBlank
 * that hands the list over; the commands the game sends meanwhile belong to the next frame. They are kept here and run
 * after the hand-over (gx_begin_frame). Without it they went into the list being finished: at the menu the lists held
 * 588 to 1440 polygons instead of about 1090, and the background and parts of Mario's cap flickered. */
extern const u32 nds_swap_wait;
static u32 *defer_buf, defer_n, defer_cap; /* on the heap: the menu needs up to 33000 words; more would take the memory the game maps later */

static void exec(u32 cmd, const u32 *p) {
    if (nds_swap_wait && swap_pending) {
        static int tried;
        if (!tried) {
            tried = 1;
            /* nds_gx_fast: no more than the menu's 33000 words; 256 KB, when the heap gave them, left too little for a
             * stack the game maps later ("pile impossible" at the start, now and then) */
            for (defer_cap = nds_gx_fast ? 33024 : 65536; defer_cap >= 16384 && !(defer_buf = os_mem_alloc(0, defer_cap * 4)); defer_cap /= 2) {}
            if (!defer_buf) nds_log("3D: no memory to hold the commands after SWAP_BUFFERS");
            else nds_log("3D: %u KB hold the commands after SWAP_BUFFERS", (unsigned)(defer_cap / 256));
        }
        u32 n = param_count[cmd];
        if (defer_buf && defer_n + 1 + n <= defer_cap) { /* full: the command runs now, as without the value */
            defer_buf[defer_n++] = cmd;
            for (u32 i = 0; i < n; i++) defer_buf[defer_n++] = p[i];
            return;
        }
    }
    if (nds_cb.gx) {
        u32 copy[32];
        u32 n = param_count[cmd];
        for (u32 i = 0; i < n && i < 32; i++) copy[i] = p[i];
        if (nds_mods_gx(cmd, copy, n)) return;
        exec_cmd(cmd, copy);
        return;
    }
    exec_cmd(cmd, p);
}

static void clip_flush(void) {
    clip_pending = 0;
    m_mul(&clip, &pos, &proj);
    clipf_dirty = 1;
    write_clip_readback();
}

static void exec_cmd(u32 cmd, const u32 *p) {
    if (clip_pending && (cmd < 0x10 || cmd > 0x1C)) clip_flush();
    switch (cmd) {
    case 0x10: mtx_mode = p[0] & 3; break;
    case 0x11:
        if (mtx_mode == 0) proj_stack[proj_sp++ & 1] = proj;
        else if (mtx_mode == 3) tex_stack[tex_sp++ & 1] = tex;
        else { pos_stack[pos_sp & 31] = pos; vec_stack[pos_sp & 31] = vec; pos_sp++; }
        break;
    case 0x12: {
        s32 n = (s32)(p[0] << 26) >> 26;
        if (mtx_mode == 0) proj = proj_stack[--proj_sp & 1];
        else if (mtx_mode == 3) tex = tex_stack[--tex_sp & 1];
        else { pos_sp -= n; pos = pos_stack[pos_sp & 31]; vec = vec_stack[pos_sp & 31]; }
        if (mtx_mode != 3) update_clip();
        break;
    }
    case 0x13:
        if (mtx_mode == 0) proj_stack[0] = proj;
        else if (mtx_mode == 3) tex_stack[0] = tex;
        else { pos_stack[p[0] & 31] = pos; vec_stack[p[0] & 31] = vec; }
        break;
    case 0x14:
        if (mtx_mode == 0) proj = proj_stack[0];
        else if (mtx_mode == 3) tex = tex_stack[0];
        else { pos = pos_stack[p[0] & 31]; vec = vec_stack[p[0] & 31]; }
        if (mtx_mode != 3) update_clip();
        break;
    case 0x15: { Mtx m; m_id(&m); load_cur(&m); break; }
    case 0x16: { Mtx m; for (int i = 0; i < 16; i++) m.m[i] = (s32)p[i]; load_cur(&m); break; }
    case 0x17: {
        Mtx m; m_id(&m);
        for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) m.m[i * 4 + j] = (s32)p[i * 3 + j];
        load_cur(&m);
        break;
    }
    case 0x18: { Mtx m; for (int i = 0; i < 16; i++) m.m[i] = (s32)p[i]; mul_cur(&m); break; }
    case 0x19: {
        Mtx m; m_id(&m);
        for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) m.m[i * 4 + j] = (s32)p[i * 3 + j];
        mul_cur(&m);
        break;
    }
    case 0x1A: {
        Mtx m; m_id(&m);
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) m.m[i * 4 + j] = (s32)p[i * 3 + j];
        mul_cur(&m);
        break;
    }
    case 0x1B:
        if (nds_gx_fast) { /* rows 0-2 times the factors, as m_mul's single non-zero term */
            Mtx *c = cur_mtx();
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++) c->m[i * 4 + j] = (s32)(((s64)(s32)p[i] * c->m[i * 4 + j]) >> 12);
            if (mtx_mode != 3) update_clip();
            break;
        }
        {
        /* l'echelle ne touche pas la matrice des vecteurs */
        Mtx m, t; m_id(&m);
        m.m[0] = (s32)p[0]; m.m[5] = (s32)p[1]; m.m[10] = (s32)p[2];
        Mtx *c = cur_mtx();
        m_mul(&t, &m, c);
        *c = t;
        if (mtx_mode != 3) update_clip();
        break;
    }
    case 0x1C: {
        if (nds_gx_fast) { /* only row 3 changes */
            if (mtx_mode == 2) trans_rows(&vec, (s32)p[0], (s32)p[1], (s32)p[2]);
            trans_rows(cur_mtx(), (s32)p[0], (s32)p[1], (s32)p[2]);
            if (mtx_mode != 3) update_clip();
            break;
        }
        Mtx m; m_id(&m);
        m.m[12] = (s32)p[0]; m.m[13] = (s32)p[1]; m.m[14] = (s32)p[2];
        mul_cur(&m);
        break;
    }
    case 0x20: cur_color = p[0] & 0x7FFF; break;
    case 0x21: normal(p[0]); break;
    case 0x22: {
        raw_s = (s16)p[0];
        raw_t = (s16)(p[0] >> 16);
        if ((cur_tex >> 30) == 1) {
            /* nds_texmtx_trans (Pokemon Black 2: the clouds on the water): the matrix's last two rows are added as they
             * are, (S T 1/16 1/16) with S, T in 1/16 texel (as NooDS, melonDS); without it, 16 times (a scroll 16x faster) */
            extern const u32 nds_texmtx_trans;
            s64 k = nds_texmtx_trans ? 1 : 16;
            cur_s = (s32)(((s64)raw_s * tex.m[0] + (s64)raw_t * tex.m[4] + k * tex.m[8] + k * tex.m[12]) >> 12);
            cur_t = (s32)(((s64)raw_s * tex.m[1] + (s64)raw_t * tex.m[5] + k * tex.m[9] + k * tex.m[13]) >> 12);
        } else {
            cur_s = raw_s;
            cur_t = raw_t;
        }
        break;
    }
    case 0x23: cur_v[0] = (s16)p[0]; cur_v[1] = (s16)(p[0] >> 16); cur_v[2] = (s16)p[1]; vertex(); break;
    case 0x24: cur_v[0] = sext10(p[0]) << 6; cur_v[1] = sext10(p[0] >> 10) << 6; cur_v[2] = sext10(p[0] >> 20) << 6; vertex(); break;
    case 0x25: cur_v[0] = (s16)p[0]; cur_v[1] = (s16)(p[0] >> 16); vertex(); break;
    case 0x26: cur_v[0] = (s16)p[0]; cur_v[2] = (s16)(p[0] >> 16); vertex(); break;
    case 0x27: cur_v[1] = (s16)p[0]; cur_v[2] = (s16)(p[0] >> 16); vertex(); break;
    case 0x28: cur_v[0] += sext10(p[0]); cur_v[1] += sext10(p[0] >> 10); cur_v[2] += sext10(p[0] >> 20); vertex(); break;
    case 0x29: next_attr = p[0]; break;
    case 0x2A: cur_tex = p[0]; break;
    case 0x2B: cur_pal = p[0] & 0x1FFF; break;
    case 0x30:
        dif_amb = p[0];
        if (p[0] & 0x8000) cur_color = p[0] & 0x7FFF;
        break;
    case 0x31:
        spe_emi = p[0];
        use_shine = (p[0] >> 15) & 1;
        break;
    case 0x32: {
        int l = p[0] >> 30;
        s32 v[3] = {sext10(p[0]) << 3, sext10(p[0] >> 10) << 3, sext10(p[0] >> 20) << 3};
        for (int i = 0; i < 3; i++) light_vec[l][i] = (s32)(((s64)v[0] * vec.m[0 + i] + (s64)v[1] * vec.m[4 + i] + (s64)v[2] * vec.m[8 + i]) >> 12);
        break;
    }
    case 0x33: light_col[p[0] >> 30] = p[0] & 0x7FFF; break;
    case 0x34: for (int i = 0; i < 32; i++) nds_copy(&shininess[i * 4], &p[i], 4); break;
    case 0x40:
        cur_attr = next_attr;
        prim = p[0] & 3;
        prim_count = 0;
        strip_flip = 0;
        break;
    case 0x41: prim = -1; break;
    case 0x50: swap_pending = 1; swap_flags = p[0]; break;
    case 0x60:
        vp_x1 = p[0] & 255; vp_y1 = (p[0] >> 8) & 255;
        vp_x2 = (p[0] >> 16) & 255; vp_y2 = p[0] >> 24;
        break;
    case 0x71: {
        /* POS_TEST */
        s32 x = (s16)p[0], y = (s16)(p[0] >> 16), z = (s16)p[1];
        cur_v[0] = x; cur_v[1] = y; cur_v[2] = z;
        for (int i = 0; i < 4; i++)
            REG32(IO + 0x620 + i * 4) = (u32)(s32)(((s64)x * clip.m[i] + (s64)y * clip.m[4 + i] + (s64)z * clip.m[8 + i] + (s64)4096 * clip.m[12 + i]) >> 12);
        break;
    }
    case 0x72: {
        s32 n[3] = {sext10(p[0]) << 3, sext10(p[0] >> 10) << 3, sext10(p[0] >> 20) << 3};
        for (int i = 0; i < 3; i++)
            REG16(IO + 0x630 + i * 2) = (u16)(((s64)n[0] * vec.m[0 + i] + (s64)n[1] * vec.m[4 + i] + (s64)n[2] * vec.m[8 + i]) >> 12);
        break;
    }
    }
    if (cmd >= 0x10 && cmd <= 0x1C && !clip_defer) write_clip_readback();
}

/* commande isolee ecrite sur son port */
static u32 port_buf[32];
static int port_n;

void gx_write(u32 reg, u32 value) {
    u32 cmd = (reg - (IO + 0x400)) / 4;
    if (cmd >= 0x80) return;
    u32 need = param_count[cmd];
    if (!need) { exec(cmd, 0); return; }
    port_buf[port_n++] = value;
    if ((u32)port_n >= need) { exec(cmd, port_buf); port_n = 0; }
}

/* FIFO empaquetee : un mot de 1 a 4 commandes, puis leurs parametres */
static u32 pack_cmds;
static int pack_left;
static u32 pack_params[32];
static int pack_have;

static void pack_next(void) {
    while (pack_left > 0) {
        u32 c = pack_cmds & 0xFF;
        u32 need = param_count[c];
        if ((u32)pack_have < need) return;
        exec(c, pack_params);
        pack_have = 0;
        pack_cmds >>= 8;
        pack_left--;
    }
}

void gx_fifo_word(u32 value) {
    if (pack_left == 0) {
        pack_cmds = value;
        pack_left = 4;
        /* les zeros de fin ne sont pas des commandes */
        while (pack_left > 1 && ((pack_cmds >> ((pack_left - 1) * 8)) & 0xFF) == 0) pack_left--;
        pack_have = 0;
        pack_next();
        return;
    }
    pack_params[pack_have++] = value;
    pack_next();
}

/* nds_gx_fast: the words of a DMA to the FIFO, as gx_fifo_word one by one; the parameters of a command are taken
 * from the block at once */
void gx_fifo_block(const u32 *w, u32 n) {
    u32 k = 0;
    clip_defer = 1;
    while (k < n) {
        if (pack_left == 0) {
            gx_fifo_word(w[k++]);
            continue;
        }
        u32 need = param_count[pack_cmds & 0xFF];
        u32 take = need - (u32)pack_have;
        if (take > n - k) take = n - k;
        for (u32 i = 0; i < take; i++) pack_params[pack_have++] = w[k++];
        pack_next();
    }
    clip_defer = 0;
    if (clip_pending) clip_flush();
}

u32 gx_status(void) {
    return 0x06000002u | (pos_sp & 31) << 8 | (proj_sp & 1) << 13;
}

/* ------------------------------------------------------------------ images des textures, figees avec la liste */
#define KB(n) ((n) * 1024u)

/* Une liste prete : polygones, textures et registres du moment de l'echange */
typedef struct {
    u8 tex[4][KB(128)], has_tex[4];
    u8 pal[6][KB(16)], has_pal[6];
    u32 disp3d, clear, cdepth, aref, flags;
    u16 toon[32], edge[8];
    int vx1, vy1, vx2, vy2;
} ListState;
BIG(ListState, list_state, 4, );
static int list_ready = 1, list_shown = 2, list_old = 3;
#define LIST_MID 4
static volatile int list_fresh;
static volatile long list_lock;

/* ------------------------------------------------------------------ textures */
static const ListState *cur_state;

static inline float ffloor(float v) { s32 i = (s32)v; return (float)(i - (v < (float)i)); }

static inline const u8 *tex_ptr(u32 byte) {
    u32 slot = (byte >> 17) & 3;
    return cur_state->has_tex[slot] ? cur_state->tex[slot] + (byte & 0x1FFFF) : 0;
}
static inline const u8 *pal_ptr(u32 byte) {
    u32 slot = (byte >> 14) % 6;
    return cur_state->has_pal[slot] ? cur_state->pal[slot] + (byte & 0x3FFF) : 0;
}

/* renvoie 0 si transparent ; sinon alpha sur 5 bits en haut, couleur 555 */
static inline u32 texel(u32 texparam, u32 palbase, s32 s, s32 t) {
    u32 fmt = (texparam >> 26) & 7;
    u32 w = 8u << ((texparam >> 20) & 7), h = 8u << ((texparam >> 23) & 7);
    if (texparam & (1u << 16)) {
        if ((texparam & (1u << 18)) && (s & w)) s = ~s;
        s &= w - 1;
    } else s = s < 0 ? 0 : s >= (s32)w ? (s32)w - 1 : s;
    if (texparam & (1u << 17)) {
        if ((texparam & (1u << 19)) && (t & h)) t = ~t;
        t &= h - 1;
    } else t = t < 0 ? 0 : t >= (s32)h ? (s32)h - 1 : t;
    u32 base = (texparam & 0xFFFF) << 3;
    u32 c0trans = (texparam >> 29) & 1;
    u32 pb = palbase << 4;
    switch (fmt) {
    case 1: {
        const u8 *p = tex_ptr(base + t * w + s);
        if (!p) return 0;
        u32 idx = *p & 31, a = *p >> 5;
        const u8 *q = pal_ptr(pb + idx * 2);
        if (!q || !a) return 0;
        return (*(const u16 *)q & 0x7FFF) | ((a * 4 + a / 2) << 16);
    }
    case 2: {
        const u8 *p = tex_ptr(base + (t * w + s) / 4);
        if (!p) return 0;
        u32 idx = (*p >> (((t * w + s) & 3) * 2)) & 3;
        if (c0trans && !idx) return 0;
        const u8 *q = pal_ptr((palbase << 3) + idx * 2);
        return q ? (*(const u16 *)q & 0x7FFF) | (31u << 16) : 0;
    }
    case 3: {
        const u8 *p = tex_ptr(base + (t * w + s) / 2);
        if (!p) return 0;
        u32 idx = (*p >> (((t * w + s) & 1) * 4)) & 15;
        if (c0trans && !idx) return 0;
        const u8 *q = pal_ptr(pb + idx * 2);
        return q ? (*(const u16 *)q & 0x7FFF) | (31u << 16) : 0;
    }
    case 4: {
        const u8 *p = tex_ptr(base + t * w + s);
        if (!p) return 0;
        if (c0trans && !*p) return 0;
        const u8 *q = pal_ptr(pb + *p * 2);
        return q ? (*(const u16 *)q & 0x7FFF) | (31u << 16) : 0;
    }
    case 5: {
        u32 bx = s >> 2, by = t >> 2;
        u32 off = base + (by * (w >> 2) + bx) * 4;
        const u8 *p = tex_ptr(off);
        if (!p) return 0;
        u32 code = (p[t & 3] >> ((s & 3) * 2)) & 3;
        u32 slotoff = off & 0x1FFFF;
        u32 idxbase = 0x20000 + ((off >> 17) == 2 ? 0x10000 : 0) + slotoff / 2;
        const u8 *ip = tex_ptr(idxbase & ~1u);
        if (!ip) return 0;
        u16 info = *(const u16 *)ip;
        u32 pa = pb + (info & 0x3FFF) * 4;
        u32 mode = info >> 14;
#define PAL(i) (pal_ptr(pa + (i) * 2) ? *(const u16 *)pal_ptr(pa + (i) * 2) & 0x7FFF : 0)
        switch (code) {
        case 0: return PAL(0) | (31u << 16);
        case 1: return PAL(1) | (31u << 16);
        case 2:
            if (mode == 0 || mode == 2) return PAL(2) | (31u << 16);
            {
                u32 a = PAL(0), b = PAL(1), r;
                if (mode == 1) r = ((a & 31) + (b & 31)) / 2 | ((((a >> 5) & 31) + ((b >> 5) & 31)) / 2) << 5 | ((((a >> 10) & 31) + ((b >> 10) & 31)) / 2) << 10;
                else r = ((a & 31) * 5 + (b & 31) * 3) / 8 | ((((a >> 5) & 31) * 5 + ((b >> 5) & 31) * 3) / 8) << 5 | ((((a >> 10) & 31) * 5 + ((b >> 10) & 31) * 3) / 8) << 10;
                return r | (31u << 16);
            }
        default:
            if (mode == 0 || mode == 1) return 0;
            if (mode == 2) return PAL(3) | (31u << 16);
            {
                u32 a = PAL(0), b = PAL(1);
                u32 r = ((a & 31) * 3 + (b & 31) * 5) / 8 | ((((a >> 5) & 31) * 3 + ((b >> 5) & 31) * 5) / 8) << 5 | ((((a >> 10) & 31) * 3 + ((b >> 10) & 31) * 5) / 8) << 10;
                return r | (31u << 16);
            }
        }
    }
    case 6: {
        const u8 *p = tex_ptr(base + t * w + s);
        if (!p) return 0;
        u32 idx = *p & 7, a = *p >> 3;
        const u8 *q = pal_ptr(pb + idx * 2);
        if (!q || !a) return 0;
        return (*(const u16 *)q & 0x7FFF) | (a << 16);
    }
    case 7: {
        const u8 *p = tex_ptr(base + (t * w + s) * 2);
        if (!p) return 0;
        u16 c = *(const u16 *)p;
        if (!(c & 0x8000)) return 0;
        return (c & 0x7FFF) | (31u << 16);
    }
    }
    return 0;
}

/* ------------------------------------------------------------------ textures decodees, gardees tant que la VRAM ne change pas */
#define TEX_TABLE 4096
#ifdef __3DS__
#define TEX_ARENA (8u * 1024 * 1024 / 4)
#else
#define TEX_ARENA (40u * 1024 * 1024 / 4)
#endif
typedef struct { u32 key, pal; const u32 *pixels; } TexEntry;
static TexEntry tex_table[TEX_TABLE];
static u32 *tex_arena;
static u32 tex_used;
BIG(u8, seen_tex, 4, [KB(128)]);
static u8 seen_pal[6][KB(16)], seen_has_tex[4], seen_has_pal[6];

static int same_words(const void *a, const void *b, u32 bytes) {
    const u32 *x = a, *y = b;
    for (u32 i = 0; i < bytes / 4; i++) if (x[i] != y[i]) return 0;
    return 1;
}

/* nds_tex_partial (Pokemon Black 2): the game rewrites a little texture memory almost every frame on the field; forgetting
 * every decoded texture then costs ~50 ms a frame on the 3DS. Instead the memory is compared in blocks and only the
 * textures that read a changed block (texels, 4x4 indices, palette) are decoded again. */
#define TEXB_SHIFT 11 /* 2 KB blocks of the 512 KB texture memory */
#define PALB_SHIFT 8  /* 256 byte blocks of the 96 KB palette memory */
static u8 tex_blk_dirty[KB(512) >> TEXB_SHIFT], pal_blk_dirty[KB(96) >> PALB_SHIFT];

static int tex_range_dirty(u32 byte, u32 len) {
    for (u32 b = byte >> TEXB_SHIFT, e = (byte + len - 1) >> TEXB_SHIFT; b <= e; b++)
        if (tex_blk_dirty[b & ((KB(512) >> TEXB_SHIFT) - 1)]) return 1;
    return 0;
}
static int pal_range_dirty(u32 byte, u32 len) {
    for (u32 a = byte & ~((1u << PALB_SHIFT) - 1); a < byte + len; a += 1u << PALB_SHIFT)
        if (pal_blk_dirty[((a >> 14) % 6) * (KB(16) >> PALB_SHIFT) + ((a & 0x3FFF) >> PALB_SHIFT)]) return 1;
    return 0;
}

/* whether a decoded texture read memory that changed (the reads of texel(), with their wrapping) */
static int tex_entry_dirty(u32 key, u32 pal) {
    static const u8 bpp[8] = {0, 8, 2, 4, 8, 2, 8, 16};
    u32 fmt = (key >> 26) & 7, w = 8u << ((key >> 20) & 7), h = 8u << ((key >> 23) & 7);
    u32 base = (key & 0xFFFF) << 3, bytes = w * h * bpp[fmt] / 8;
    if (bytes && tex_range_dirty(base, bytes)) return 1;
    switch (fmt) {
    case 1: return pal_range_dirty(pal << 4, 64);
    case 2: return pal_range_dirty(pal << 3, 8);
    case 3: return pal_range_dirty(pal << 4, 32);
    case 4: return pal_range_dirty(pal << 4, 512);
    case 6: return pal_range_dirty(pal << 4, 16);
    case 5: {
        u32 slotoff = base & 0x1FFFF, idx = 0x20000 + ((base >> 17) == 2 ? 0x10000 : 0) + slotoff / 2;
        if (tex_range_dirty(idx & ~1u, bytes / 2 + 2)) return 1;
        for (u32 i = 0; i < sizeof pal_blk_dirty; i++) /* the palette offset is per 4x4 block: any change */
            if (pal_blk_dirty[i]) return 1;
        return 0;
    }
    }
    return 0;
}

/* nds_tex_partial: marks the changed blocks and copies them; 0 when nothing changed */
static int tex_mark_dirty(const ListState *st) {
    int any = 0;
    for (int i = 0; i < 4; i++) {
        int whole = seen_has_tex[i] != st->has_tex[i];
        for (u32 b = 0; b < (KB(128) >> TEXB_SHIFT); b++) {
            u32 off = b << TEXB_SHIFT;
            int d = whole || (st->has_tex[i] && !same_words(seen_tex[i] + off, st->tex[i] + off, 1u << TEXB_SHIFT));
            tex_blk_dirty[i * (KB(128) >> TEXB_SHIFT) + b] = (u8)d;
            if (d && st->has_tex[i]) nds_copy(seen_tex[i] + off, st->tex[i] + off, 1u << TEXB_SHIFT);
            any |= d;
        }
        seen_has_tex[i] = st->has_tex[i];
    }
    for (int i = 0; i < 6; i++) {
        int whole = seen_has_pal[i] != st->has_pal[i];
        for (u32 b = 0; b < (KB(16) >> PALB_SHIFT); b++) {
            u32 off = b << PALB_SHIFT;
            int d = whole || (st->has_pal[i] && !same_words(seen_pal[i] + off, st->pal[i] + off, 1u << PALB_SHIFT));
            pal_blk_dirty[i * (KB(16) >> PALB_SHIFT) + b] = (u8)d;
            if (d && st->has_pal[i]) nds_copy(seen_pal[i] + off, st->pal[i] + off, 1u << PALB_SHIFT);
            any |= d;
        }
        seen_has_pal[i] = st->has_pal[i];
    }
    return any;
}

static void tex_cache_check(void) {
    const ListState *st = cur_state;
    extern const u32 nds_tex_partial;
    static int partial_ok; /* the seen copies are complete (a full check ran once) */
    if (nds_tex_partial && partial_ok && tex_used <= TEX_ARENA / 2) {
        if (!tex_mark_dirty(st)) return;
        /* the table is rebuilt with the textures that read no changed memory; the others' pixels stay unused in the
         * arena until the next full reset */
        static TexEntry keep[TEX_TABLE];
        int n = 0;
        for (int i = 0; i < TEX_TABLE; i++) {
            TexEntry *e = &tex_table[i];
            if (!e->pixels) continue;
            if (tex_entry_dirty(e->key, e->pal)) {
#ifdef __3DS__
                extern void pica_tex_drop(const unsigned int *src);
                pica_tex_drop(e->pixels);
#endif
            } else keep[n++] = *e;
        }
        nds_zero(tex_table, sizeof tex_table);
        for (int j = 0; j < n; j++) {
            u32 at = ((keep[j].key * 2654435761u) ^ (keep[j].pal * 40503u)) >> 20;
            while (tex_table[at].pixels) at = (at + 1) & (TEX_TABLE - 1);
            tex_table[at] = keep[j];
        }
        return;
    }
    partial_ok = 1;
    int same = 1;
    for (int i = 0; i < 4 && same; i++)
        same = seen_has_tex[i] == st->has_tex[i] && (!st->has_tex[i] || same_words(seen_tex[i], st->tex[i], KB(128)));
    for (int i = 0; i < 6 && same; i++)
        same = seen_has_pal[i] == st->has_pal[i] && (!st->has_pal[i] || same_words(seen_pal[i], st->pal[i], KB(16)));
    if (same) return;
    for (int i = 0; i < 4; i++) {
        seen_has_tex[i] = st->has_tex[i];
        if (st->has_tex[i]) nds_copy(seen_tex[i], st->tex[i], KB(128));
    }
    for (int i = 0; i < 6; i++) {
        seen_has_pal[i] = st->has_pal[i];
        if (st->has_pal[i]) nds_copy(seen_pal[i], st->pal[i], KB(16));
    }
    nds_zero(tex_table, sizeof tex_table);
    tex_used = 0;
#ifdef __3DS__
    extern void pica_tex_flush(void);
    pica_tex_flush();
#endif
}

/* Une texture en RGBA 8 bits ; 0 si elle ne tient plus dans le cache. Appele avant le dessin, par un seul fil. */
static const u32 *tex_decoded(u32 texparam, u32 pal) {
    u32 key = texparam & 0x3FF0FFFFu; /* sans repetition ni miroir, qui se font a la lecture */
    u32 at = ((key * 2654435761u) ^ (pal * 40503u)) >> 20;
    for (int probe = 0; probe < TEX_TABLE; probe++, at = (at + 1) & (TEX_TABLE - 1)) {
        TexEntry *e = &tex_table[at];
        if (e->pixels) {
            if (e->key == key && e->pal == pal) return e->pixels;
            continue;
        }
        u32 w = 8u << ((key >> 20) & 7), h = 8u << ((key >> 23) & 7);
        if (tex_used + w * h > TEX_ARENA) return 0;
        u32 *out = tex_arena + tex_used;
        for (u32 t = 0; t < h; t++) {
            for (u32 s = 0; s < w; s++) {
                u32 c = texel(key, pal, s, t);
                u32 a = c >> 16;
                out[t * w + s] = a ? ((c & 31) * 255 / 31) | (((c >> 5) & 31) * 255 / 31) << 8 | (((c >> 10) & 31) * 255 / 31) << 16 | (a * 255 / 31) << 24 : 0;
            }
        }
        tex_used += w * h;
        e->key = key;
        e->pal = pal;
        e->pixels = out;
        return out;
    }
    return 0;
}

static inline s32 wrap_coord(s32 c, s32 size, int repeat, int flip) {
    if (repeat) {
        if (flip && (c & size)) c = ~c;
        return c & (size - 1);
    }
    return c < 0 ? 0 : c >= size ? size - 1 : c;
}

/* ------------------------------------------------------------------ rasterisation a la definition demandee */
#ifdef __3DS__
#define MAX_W 256
#define MAX_H 192
#else
#define MAX_W 2688
#define MAX_H 1152
#endif
#define STRIPS 48
static u32 *color_buf;
static float *z_buf;
static u8 *id_buf;
/* per game (games/patches.json): a translucent polygon leaves the polygon ID under it, as on the DS, so the edge
 * marking only follows the opaque polygons (Pokemon HeartGold: the wind of New Bark Town was drawn in the edge colour) */
extern const u32 nds_edge_opaque;
/* per game: a translucent pixel is not drawn over a translucent pixel of the same polygon ID, as on the DS (Super Mario
 * 64 DS: Princess Peach is translucent, alpha 28, without depth writes; the back of her crown was drawn over her face).
 * tid_buf: 0, or 1 + the ID of the translucent pixel drawn there */
extern const u32 nds_trans_id;
static u8 *tid_buf;

typedef struct { float sx, sy, iw, zw, rw, gw, bw, sw, tw; } SV;
typedef struct { SV sv[10]; const u32 *texels; s32 tex_w, tex_h; u8 rep_s, rep_t, flip_s, flip_t, alpha_tex; } Prep;
BIG(Prep, prep, MAX_POLYS, );
static short prep_y0[MAX_POLYS], prep_y1[MAX_POLYS];
static u32 toon8[32], edge8[8];
typedef struct { int w, h, k, margin; const Poly *polys; int n; } Raster;
static volatile long next_strip;

static void prepare_polys(const Raster *ra) {
    const ListState *st = cur_state;
    float vw = (float)(st->vx2 - st->vx1 + 1), vh = (float)(st->vy2 - st->vy1 + 1);
    float left = (float)ra->margin + st->vx1 * ra->k;
    for (int n = 0; n < ra->n; n++) {
        const Poly *p = &ra->polys[n];
        Prep *q = &prep[n];
        float ymin = 1e9f, ymax = -1e9f;
        for (int i = 0; i < p->n; i++) {
            const Vtx *v = &p->v[i];
            SV *o = &q->sv[i];
            float iw = v->w > 1e-6f || v->w < -1e-6f ? 1.0f / v->w : 1e6f;
            o->sx = left + (v->x * iw + 1.0f) * 0.5f * vw * ra->k;
            o->sy = ((192 - st->vy1) - (v->y * iw + 1.0f) * 0.5f * vh) * ra->k;
            o->iw = iw;
            o->zw = v->z * iw;
            o->rw = v->r * iw;
            o->gw = v->g * iw;
            o->bw = v->b * iw;
            o->sw = v->s * iw;
            o->tw = v->t * iw;
            if (o->sy < ymin) ymin = o->sy;
            if (o->sy > ymax) ymax = o->sy;
        }
        prep_y0[n] = ymin < 0 ? 0 : ymin > 32000 ? 32000 : (short)ymin;
        prep_y1[n] = ymax < 0 ? -1 : ymax > 32000 ? 32000 : (short)ymax;
        u32 texp = p->tex, fmt = (texp >> 26) & 7;
        q->texels = (st->disp3d & 1) && fmt ? tex_decoded(texp, p->pal) : 0;
        q->tex_w = 8 << ((texp >> 20) & 7);
        q->tex_h = 8 << ((texp >> 23) & 7);
        q->rep_s = (texp >> 16) & 1;
        q->rep_t = (texp >> 17) & 1;
        q->flip_s = (texp >> 18) & 1;
        q->flip_t = (texp >> 19) & 1;
        q->alpha_tex = fmt == 1 || fmt == 6;
    }
}

static void draw_poly(const Poly *p, const Prep *q, const Raster *ra, int y0, int y1) {
    const ListState *st = cur_state;
    const SV *sv = q->sv;
    int full_x = st->vx1 == 0 && st->vx2 >= 255;
    int clip_x0 = full_x ? 0 : ra->margin + st->vx1 * ra->k;
    int clip_x1 = full_x ? ra->w - 1 : ra->margin + (st->vx2 + 1) * ra->k - 1;
    u32 attr = p->attr;
    u32 mode = (attr >> 4) & 3;
    if (mode == 3) return; /* ombres : non gerees */
    u32 raw_alpha = (attr >> 16) & 31;
    int wire = raw_alpha == 0;
    u32 palpha = wire ? 255 : raw_alpha * 255 / 31;
    u8 pid = (attr >> 24) & 63;
    u32 disp = st->disp3d;
    int blend_on = (disp >> 3) & 1;
    int alpha_test = (disp >> 2) & 1;
    int highlight = (disp >> 1) & 1;
    u32 aref = st->aref * 255 / 31;
    int update_depth = !p->translucent || ((attr >> 11) & 1);
    int keep_id = nds_edge_opaque && p->translucent;
    int depth_equal = (attr >> 14) & 1;
    int wmode = st->flags & 2;
    int smooth = ra->k > 1;
    const u32 *texels = q->texels;
    s32 tw = q->tex_w, th = q->tex_h;
    int wire_w = ra->k;
    for (int y = y0; y <= y1; y++) {
        float fy = y + 0.5f;
        float xl = 1e9f, xr = -1e9f;
        SV l, r;
        for (int i = 0; i < p->n; i++) {
            const SV *a = &sv[i], *b = &sv[(i + 1) % p->n];
            if ((a->sy <= fy) == (b->sy <= fy)) continue;
            float t = (fy - a->sy) / (b->sy - a->sy);
            float x = a->sx + (b->sx - a->sx) * t;
#define MIXV(o) o.iw = a->iw + (b->iw - a->iw) * t; o.zw = a->zw + (b->zw - a->zw) * t; o.rw = a->rw + (b->rw - a->rw) * t; o.gw = a->gw + (b->gw - a->gw) * t; o.bw = a->bw + (b->bw - a->bw) * t; o.sw = a->sw + (b->sw - a->sw) * t; o.tw = a->tw + (b->tw - a->tw) * t;
            if (x < xl) { xl = x; MIXV(l) }
            if (x > xr) { xr = x; MIXV(r) }
        }
        if (xl > xr) continue;
        int x0 = xl < clip_x0 ? clip_x0 : (int)(xl + 0.5f);
        int x1 = xr > clip_x1 + 1 ? clip_x1 : (int)(xr + 0.5f) - 1;
        if (x0 > x1) continue;
        float di = xr > xl ? 1.0f / (xr - xl) : 0;
        float diw = (r.iw - l.iw) * di, dzw = (r.zw - l.zw) * di, drw = (r.rw - l.rw) * di, dgw = (r.gw - l.gw) * di, dbw = (r.bw - l.bw) * di, dsw = (r.sw - l.sw) * di, dtw = (r.tw - l.tw) * di;
        float start = x0 + 0.5f - xl;
        float iw = l.iw + diw * start, zw = l.zw + dzw * start, rw = l.rw + drw * start, gw = l.gw + dgw * start, bw = l.bw + dbw * start, sw = l.sw + dsw * start, tcw = l.tw + dtw * start;
        u32 *colors = color_buf + y * ra->w;
        float *depths = z_buf + y * ra->w;
        u8 *ids = id_buf + y * ra->w;
        u8 *tids = tid_buf ? tid_buf + y * ra->w : 0;
        for (int x = x0; x <= x1; x++, iw += diw, zw += dzw, rw += drw, gw += dgw, bw += dbw, sw += dsw, tcw += dtw) {
            float w = 1.0f / iw;
            /* z/w varie lineairement a l'ecran ; mode W de l'echange : la profondeur est w */
            float z = wmode ? w : zw;
            if (depth_equal ? (z > depths[x] + 0.002f || z < depths[x] - 0.002f) : z >= depths[x]) continue;
            if (wire && x - x0 >= wire_w && x1 - x >= wire_w && y - y0 >= wire_w && y1 - y >= wire_w) continue;
            s32 cr = (s32)(rw * w * 8.2258f), cg = (s32)(gw * w * 8.2258f), cb = (s32)(bw * w * 8.2258f);
            cr = cr < 0 ? 0 : cr > 255 ? 255 : cr;
            cg = cg < 0 ? 0 : cg > 255 ? 255 : cg;
            cb = cb < 0 ? 0 : cb > 255 ? 255 : cb;
            if (mode == 2) {
                /* ombrage par la table de toon, indexee par le rouge du sommet */
                u32 toon = toon8[cr >> 3];
                if (highlight) {
                    s32 base = cr;
                    cr = base + (s32)(toon & 255);
                    cg = base + (s32)((toon >> 8) & 255);
                    cb = base + (s32)((toon >> 16) & 255);
                    cr = cr > 255 ? 255 : cr;
                    cg = cg > 255 ? 255 : cg;
                    cb = cb > 255 ? 255 : cb;
                } else {
                    cr = toon & 255;
                    cg = (toon >> 8) & 255;
                    cb = (toon >> 16) & 255;
                }
            }
            u32 a = palpha;
            if (texels) {
                float s = sw * w, t = tcw * w;
                u32 tr, tg, tb, ta;
                if (smooth) {
                    /* filtrage bilineaire ; les texels transparents ne deteignent pas sur leurs voisins */
                    float fs = s - 0.5f, ft = t - 0.5f;
                    float bs = ffloor(fs), bt = ffloor(ft);
                    u32 ux = (u32)((fs - bs) * 256.0f), uy = (u32)((ft - bt) * 256.0f);
                    s32 is = (s32)bs, it = (s32)bt;
                    s32 u0 = wrap_coord(is, tw, q->rep_s, q->flip_s), u1 = wrap_coord(is + 1, tw, q->rep_s, q->flip_s);
                    s32 v0 = wrap_coord(it, th, q->rep_t, q->flip_t) * tw, v1 = wrap_coord(it + 1, th, q->rep_t, q->flip_t) * tw;
                    u32 c00 = texels[v0 + u0], c01 = texels[v0 + u1], c10 = texels[v1 + u0], c11 = texels[v1 + u1];
                    if ((c00 & c01 & c10 & c11) >> 24 == 255) {
                        u32 vx = 256 - ux, vy = 256 - uy;
                        u32 top_rb = (((c00 & 0xFF00FF) * vx + (c01 & 0xFF00FF) * ux) >> 8) & 0xFF00FF;
                        u32 top_g = (((c00 & 0xFF00) * vx + (c01 & 0xFF00) * ux) >> 8) & 0xFF00;
                        u32 low_rb = (((c10 & 0xFF00FF) * vx + (c11 & 0xFF00FF) * ux) >> 8) & 0xFF00FF;
                        u32 low_g = (((c10 & 0xFF00) * vx + (c11 & 0xFF00) * ux) >> 8) & 0xFF00;
                        u32 rb = ((top_rb * vy + low_rb * uy) >> 8) & 0xFF00FF;
                        u32 gg = ((top_g * vy + low_g * uy) >> 8) & 0xFF00;
                        tr = rb & 255;
                        tg = gg >> 8;
                        tb = rb >> 16;
                        ta = 255;
                    } else {
                        const u32 cs[4] = {c00, c01, c10, c11};
                        const u32 wt[4] = {(256 - ux) * (256 - uy), ux * (256 - uy), (256 - ux) * uy, ux * uy};
                        u32 sum_a = 0, sum_r = 0, sum_g = 0, sum_b = 0;
                        for (int i = 0; i < 4; i++) {
                            u32 wa = (wt[i] >> 8) * (cs[i] >> 24) >> 8;
                            sum_a += wa;
                            sum_r += wa * (cs[i] & 255);
                            sum_g += wa * ((cs[i] >> 8) & 255);
                            sum_b += wa * ((cs[i] >> 16) & 255);
                        }
                        if (!sum_a) continue;
                        tr = sum_r / sum_a;
                        tg = sum_g / sum_a;
                        tb = sum_b / sum_a;
                        ta = sum_a > 255 ? 255 : sum_a;
                    }
                } else {
                    s32 u = wrap_coord((s32)ffloor(s), tw, q->rep_s, q->flip_s), v = wrap_coord((s32)ffloor(t), th, q->rep_t, q->flip_t);
                    u32 c = texels[v * tw + u];
                    if (!c) continue;
                    tr = c & 255;
                    tg = (c >> 8) & 255;
                    tb = (c >> 16) & 255;
                    ta = c >> 24;
                }
                /* bord d'une texture a trous : net, sans halo */
                if (!q->alpha_tex) {
                    if (ta < 128) continue;
                    ta = 255;
                }
                if (mode == 1) {
                    cr = (tr * ta + cr * (255 - ta)) / 255;
                    cg = (tg * ta + cg * (255 - ta)) / 255;
                    cb = (tb * ta + cb * (255 - ta)) / 255;
                } else {
                    cr = (cr * tr + 127) / 255;
                    cg = (cg * tg + 127) / 255;
                    cb = (cb * tb + 127) / 255;
                    a = (a * ta + 127) / 255;
                }
            }
            if (alpha_test && a <= aref) continue;
            if (!a) continue;
            int tpix = a < 255; /* nds_trans_id: a translucent pixel */
            if (tids && tpix && tids[x] == pid + 1) continue;
            u32 d = colors[x];
            if (blend_on && a < 255 && (d >> 24)) {
                u32 inv = 255 - a;
                cr = (cr * a + (d & 255) * inv) / 255;
                cg = (cg * a + ((d >> 8) & 255) * inv) / 255;
                cb = (cb * a + ((d >> 16) & 255) * inv) / 255;
                if ((d >> 24) > a) a = d >> 24;
            }
            colors[x] = (u32)cr | ((u32)cg << 8) | ((u32)cb << 16) | (a << 24);
            if (update_depth) depths[x] = z;
            if (!keep_id) ids[x] = pid;
            if (tids) tids[x] = tpix ? (u8)(pid + 1) : 0;
        }
    }
}

static void clear_band(void *arg, int band, int bands) {
    const Raster *ra = arg;
    const ListState *st = cur_state;
    u32 c = st->clear;
    u32 color = ((c & 31) * 255 / 31) | (((c >> 5) & 31) * 255 / 31) << 8 | (((c >> 10) & 31) * 255 / 31) << 16 | (((c >> 16) & 31) * 255 / 31) << 24;
    u8 clear_id = (c >> 24) & 63;
    float zclear = st->cdepth / 16383.5f - 1.0f;
    if (st->cdepth == 0x7FFF) zclear = 1.0001f;
    if (st->flags & 2) zclear = 1e30f;
    int y0 = ra->h * band / bands, y1 = ra->h * (band + 1) / bands;
    for (int i = y0 * ra->w; i < y1 * ra->w; i++) {
        color_buf[i] = color;
        z_buf[i] = zclear;
        id_buf[i] = clear_id;
    }
    if (tid_buf) nds_zero(tid_buf + y0 * ra->w, (u32)((y1 - y0) * ra->w));
}

/* Chaque fil prend la prochaine bande libre : les bandes chargees ne retardent pas tout le monde */
static void raster_band(void *arg, int band, int bands) {
    const Raster *ra = arg;
    for (;;) {
        int strip = __sync_fetch_and_add(&next_strip, 1);
        if (strip >= STRIPS) return;
        int y0 = ra->h * strip / STRIPS, y1 = ra->h * (strip + 1) / STRIPS - 1;
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < ra->n; i++) {
                if (prep_y1[i] < y0 || prep_y0[i] > y1 || ra->polys[i].translucent != pass) continue;
                draw_poly(&ra->polys[i], &prep[i], ra, prep_y0[i] > y0 ? prep_y0[i] : y0, prep_y1[i] < y1 ? prep_y1[i] : y1);
            }
        }
    }
}

/* contours : un pixel dont le voisin plus lointain appartient a un autre polygone */
static void edge_band(void *arg, int band, int bands) {
    const Raster *ra = arg;
    int y0 = ra->h * band / bands, y1 = ra->h * (band + 1) / bands;
    int step = ra->k > 2 ? ra->k / 2 : 1;
    if (y0 < step) y0 = step;
    if (y1 > ra->h - step) y1 = ra->h - step;
    for (int y = y0; y < y1; y++) {
        for (int x = step; x < ra->w - step; x++) {
            int at = y * ra->w + x;
            u8 id = id_buf[at];
            float z = z_buf[at];
            int n[4] = {at - step, at + step, at - step * ra->w, at + step * ra->w};
            for (int i = 0; i < 4; i++) {
                if (id_buf[n[i]] != id && z < z_buf[n[i]]) {
                    color_buf[at] = (color_buf[at] & 0xFF000000u) | edge8[id >> 3];
                    break;
                }
            }
        }
    }
}

/* --interpolate : image intermediaire entre les deux dernieres listes. Les polygones se retrouvent par leurs sommets d'origine, ceux qui n'ont
 * pas d'equivalent ou qui sautent trop loin (changement de plan) restent ou ils sont dans la nouvelle liste. */
#define INTERP_BUCKETS 16384
#define INTERP_MAX_JUMP 0.6f

static inline int same_poly(const Poly *a, const Poly *b) { return a->id == b->id && a->src_n == b->src_n && a->attr == b->attr && a->tex == b->tex && a->pal == b->pal; }

static inline float abs_f(float v) { return v < 0 ? -v : v; }

/* Le milieu se calcule sur les sommets d'avant le decoupage : decoupes ensuite, les polygones voisins restent joints au bord de l'ecran. */
static int interp_pair(Poly *out, const Poly *old, const Poly *now, float scene_w) {
    Vtx a[12];
    for (int i = 0; i < now->src_n; i++) {
        const Vtx *from = &old->src[i], *to = &now->src[i];
        /* un sommet proche de la camera, ou derriere elle, bouge beaucoup sans que ce soit un saut : on le juge a l'echelle de la scene */
        float far = abs_f(from->w) > abs_f(to->w) ? abs_f(from->w) : abs_f(to->w);
        float reach = (far > scene_w ? far : scene_w) * INTERP_MAX_JUMP;
        if (abs_f(from->x - to->x) > reach || abs_f(from->y - to->y) > reach) return 0;
        a[i] = *to;
        a[i].x = (from->x + to->x) * 0.5f;
        a[i].y = (from->y + to->y) * 0.5f;
        a[i].z = (from->z + to->z) * 0.5f;
        a[i].w = (from->w + to->w) * 0.5f;
    }
    int n = clip_poly(a, now->src_n);
    if (!n) return 0;
    out->n = n;
    for (int i = 0; i < n; i++) out->v[i] = a[i];
    return 1;
}

/* Rend 1 si assez de polygones se sont retrouves pour que l'image intermediaire ait un sens. Un meme modele peut etre dessine plusieurs fois :
 * chaque polygone de l'ancienne liste ne sert qu'une fois, dans l'ordre de dessin. */
static int interp_midpoint(void) {
    static int head[INTERP_BUCKETS], next[MAX_POLYS];
    const Poly *old = polys[list_old], *now = polys[list_shown];
    int old_n = poly_count[list_old], now_n = poly_count[list_shown];
    Poly *out = polys[LIST_MID];
    int moved = 0;
    float scene_w = 0;
    for (int i = 0; i < INTERP_BUCKETS; i++) head[i] = -1;
    for (int i = old_n - 1; i >= 0; i--) {
        u32 bucket = old[i].id & (INTERP_BUCKETS - 1);
        next[i] = head[bucket];
        head[bucket] = i;
    }
    for (int i = 0; i < now_n; i++) scene_w += abs_f(now[i].v[0].w);
    if (now_n) scene_w /= now_n;
    for (int i = 0; i < now_n; i++) {
        nds_copy(&out[i], &now[i], sizeof out[i]); /* pas d'affectation : gcc y appellerait memcpy, absent de certains jeux */
        int *link = &head[now[i].id & (INTERP_BUCKETS - 1)];
        while (*link >= 0 && !same_poly(&old[*link], &now[i])) link = &next[*link];
        if (*link < 0) continue;
        moved += interp_pair(&out[i], &old[*link], &now[i], scene_w);
        *link = next[*link];
    }
    poly_count[LIST_MID] = now_n;
    return moved > now_n / 4;
}

/* nds_wide_aspect: patches.json hook at the start of the game's projection (r0: its camera, the aspect at +76) */
void nds_hook_wide_aspect(u32 cam) {
    extern const u32 nds_wide_aspect;
#ifdef __3DS__
    static int wanted = -1; /* as gpu_render decides the wide picture below */
    if (wanted < 0) {
        const char *v = 0;
        extern const u32 nds_wide;
        int gpu = !(nds_arg("--gpu", &v) && v && *v == '0'), check = nds_arg("--gpu-check", 0);
        int wm = nds_arg("--wide", &v) && v ? (*v == '1' || *v == '2') : nds_wide != 0;
        wanted = gpu && !check && wm;
    }
    u32 *aspect = (u32 *)DS(cam + 76);
    if (wanted && nds_wide_aspect && *aspect == 0x1555) *aspect = nds_wide_aspect;
#else
    (void)cam;
#endif
}

/* Dans le fil de rendu : l'image 3D a cette definition, refaite si la liste ou la definition a change. */
#ifdef __3DS__
/* ------------------------------------------------------------------ the 3DS GPU (gx3d_pica.c) */
#include "pica.h"
static int gpu_on = -1, gpu_check_pending, gpu_pending;
static u32 gpu_check_every, gpu_frames, *gpu_buf;

/* --gpu 0: software drawing; --gpu-check N: every N frames, both drawings and their difference in the log */
static int gpu_render(const Raster *ra) {
    if (gpu_on < 0) {
        const char *v = 0;
        gpu_on = !(nds_arg("--gpu", &v) && v && *v == '0');
        if (nds_arg("--gpu-check", &v) && v) while (*v >= '0' && *v <= '9') gpu_check_every = gpu_check_every * 10 + *v++ - '0';
        extern const u32 nds_wide; /* per game (games/patches.json): 1 or 2 (gfx.c compose_gpu); "--wide 0|1|2" wins */
        u32 wm = nds_arg("--wide", &v) && v ? (*v == '1' || *v == '2' ? (u32)(*v - '0') : 0) : nds_wide <= 2 ? nds_wide : 1;
        pica_want_wide = gpu_check_every ? 0 : (int)wm; /* the software drawing has no wide picture */
        if (gpu_on && !pica_init()) {
            gpu_on = 0;
            nds_log("3D: the GPU cannot be used, software drawing");
        }
        if (gpu_on && pica_wide()) wide_x = 0.8f;
        extern const u32 nds_gpu_edge;
        if (gpu_on && nds_gpu_edge) pica_edge_init(nds_gpu_edge);
        if (gpu_on && gpu_check_every) gpu_buf = os_mem_alloc(0, MAX_W * MAX_H * 4);
    }
    if (!gpu_on || ra->w != 256 || ra->h != 192) return 0;
    const ListState *st = cur_state;
    static u32 warned;
    extern const u32 nds_gpu_edge;
    if ((st->disp3d & 0x20) && !nds_gpu_edge && !(warned & 1)) { warned |= 1; nds_log("3D: edge marking is not drawn by the GPU"); }
    if ((st->flags & 2) && !(warned & 2)) { warned |= 2; nds_log("3D: w-buffer"); }
    u32 c = st->clear;
    PicaFrame f;
    f.clear = ((c & 31) * 255 / 31) | (((c >> 5) & 31) * 255 / 31) << 8 | (((c >> 10) & 31) * 255 / 31) << 16 | (((c >> 16) & 31) * 255 / 31) << 24;
    f.clear_depth = st->cdepth == 0x7FFF || (st->flags & 2) ? 1.0f : st->cdepth / 32767.0f;
    f.wmode = (st->flags & 2) != 0;
    f.blend = (st->disp3d >> 3) & 1;
    f.alpha_ref = (st->disp3d >> 2) & 1 ? (int)(st->aref * 255 / 31) : 0;
    f.vx = st->vx1;
    f.vy = st->vy1;
    f.vw = st->vx2 - st->vx1 + 1;
    f.vh = st->vy2 - st->vy1 + 1;
    /* nds_gpu_edge (Pokemon Black 2: the outlines on the field) */
    f.edge = nds_gpu_edge && (st->disp3d & 0x20);
    f.clear_id = (c >> 24) & 63;
    for (int i = 0; i < 8; i++) f.edge_color[i] = edge8[i];
    /* nds_edge_aa (Pokemon HeartGold): with the anti-aliasing, the DS blends an edge pixel with the pixel behind it */
    extern const u32 nds_edge_aa;
    f.edge_aa = f.edge && nds_edge_aa && (st->disp3d & 0x10);
    f.trans_id = nds_trans_id && !f.edge;
    /* nds_wdepth (Super Mario 64 DS): with the w-buffer, the GPU interpolates the depth linearly on the screen, and
     * w / 4096 is not linear there: inside a large polygon the depth came out farther than it is (in
     * the middle of the seesaw bridge's planks in Bob-omb Battlefield, which let the axle under them show through).
     * 1 / w is linear on the screen: the depth 1 - wnear / w keeps the DS's order of w exactly at every pixel, with
     * wnear the frame's smallest w (no vertex nearer, so none is cut) */
    extern const u32 nds_wdepth;
    f.wnear = 0;
    if (nds_wdepth && f.wmode) {
        float m = 4096.0f;
        for (int i = 0; i < ra->n; i++)
            for (int j = 0; j < ra->polys[i].n; j++)
                if (ra->polys[i].v[j].w < m) m = ra->polys[i].v[j].w;
        f.wnear = m > 1.0f / 4096 ? m : 1.0f / 4096;
    }
    pica_begin(&f);
    int highlight = (st->disp3d >> 1) & 1;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < ra->n; i++) {
            const Poly *p = &ra->polys[i];
            if (p->translucent != pass) continue;
            u32 attr = p->attr, mode = (attr >> 4) & 3, raw_alpha = (attr >> 16) & 31;
            if (mode == 3 || !raw_alpha) continue; /* shadows (as the software path), wireframes */
            u32 texp = p->tex, fmt = (texp >> 26) & 7;
            PicaVtx v[10];
            float a = (float)(raw_alpha * 255 / 31) / 255.0f;
            for (int j = 0; j < p->n; j++) {
                const Vtx *s = &p->v[j];
                s32 cr = (s32)(s->r * 8.2258f), cg = (s32)(s->g * 8.2258f), cb = (s32)(s->b * 8.2258f);
                cr = cr < 0 ? 0 : cr > 255 ? 255 : cr;
                cg = cg < 0 ? 0 : cg > 255 ? 255 : cg;
                cb = cb < 0 ? 0 : cb > 255 ? 255 : cb;
                if (mode == 2) { /* toon or highlight, per vertex */
                    u32 toon = toon8[cr >> 3];
                    if (highlight) {
                        s32 base = cr;
                        cr = base + (s32)(toon & 255);
                        cg = base + (s32)((toon >> 8) & 255);
                        cb = base + (s32)((toon >> 16) & 255);
                        cr = cr > 255 ? 255 : cr;
                        cg = cg > 255 ? 255 : cg;
                        cb = cb > 255 ? 255 : cb;
                    } else {
                        cr = toon & 255;
                        cg = (toon >> 8) & 255;
                        cb = (toon >> 16) & 255;
                    }
                }
                v[j] = (PicaVtx){s->x, s->y, s->z, s->w, cr / 255.0f, cg / 255.0f, cb / 255.0f, a, s->s, s->t};
            }
            PicaPoly q;
            q.v = v;
            q.n = p->n;
            q.texels = (st->disp3d & 1) && fmt ? tex_decoded(texp, p->pal) : 0;
            q.tex_w = (u16)(8 << ((texp >> 20) & 7));
            q.tex_h = (u16)(8 << ((texp >> 23) & 7));
            q.wrap_s = (texp >> 16) & 1 ? ((texp >> 18) & 1 ? 2 : 1) : 0;
            q.wrap_t = (texp >> 17) & 1 ? ((texp >> 19) & 1 ? 2 : 1) : 0;
            q.decal = mode == 1;
            q.alpha_tex = fmt == 1 || fmt == 6;
            q.depth_write = !p->translucent || ((attr >> 11) & 1);
            q.depth_equal = (attr >> 14) & 1;
            q.id = (attr >> 24) & 63;
            q.keep_id = nds_edge_opaque && p->translucent;
            /* nds_trans_id: the GPU tests by polygon, not by pixel: with alpha 31, a translucent texture (A3I5, A5I3)
             * neither tests nor marks */
            q.tid = !p->translucent ? 0x80 : raw_alpha < 31 ? (unsigned char)(0x40 | ((attr >> 24) & 63)) : 0;
            pica_poly(&q);
        }
    }
    pica_submit();
    if (gpu_check_every && ++gpu_frames % gpu_check_every == 0) {
        pica_finish(gpu_buf);
        gpu_check_pending = 1;
        return 0; /* the software drawing follows, then gpu_compare */
    }
    gpu_pending = 1; /* gx_wait reads the picture back: the 2D lines are drawn meanwhile */
    return 1;
}

/* mean difference per channel between the GPU and the software picture, straight and upside down */
static void gpu_compare(void) {
    gpu_check_pending = 0;
    u64 d[2] = {0, 0}, da = 0;
    u32 far = 0;
    for (int y = 0; y < 192; y++) {
        for (int x = 0; x < 256; x++) {
            u32 sw = color_buf[y * 256 + x];
            for (int k = 0; k < 2; k++) {
                u32 g = gpu_buf[(k ? 191 - y : y) * 256 + x];
                u32 e = 0;
                for (int ch = 0; ch < 24; ch += 8) {
                    s32 t = (s32)((g >> ch) & 255) - (s32)((sw >> ch) & 255);
                    e += t < 0 ? -t : t;
                }
                d[k] += e;
                if (!k) {
                    s32 t = (s32)(g >> 24) - (s32)(sw >> 24);
                    da += t < 0 ? -t : t;
                    if (e > 96) far++;
                }
            }
        }
    }
    for (int i = 0, shown = 0; i < 256 * 192 && shown < 3; i += 4099) {
        if (color_buf[i] == gpu_buf[i]) continue;
        nds_log("gpu-check: pixel %d,%d software %08x gpu %08x", i % 256, i / 256, color_buf[i], gpu_buf[i]);
        shown++;
    }
    nds_log("gpu-check: %u polygons, rgb difference %u/1000 (upside down %u/1000), alpha %u/1000, %u pixels far",
            poly_count[list_shown], (u32)(d[0] * 1000 / (256 * 192 * 3)), (u32)(d[1] * 1000 / (256 * 192 * 3)), (u32)(da * 1000 / (256 * 192)), far);
}
#endif

/* the 3D picture of gx_render is complete in its buffer (the GPU may still be drawing it until then) */
void gx_wait(void) {
#ifdef __3DS__
    if (gpu_pending) {
        gpu_pending = 0;
        pica_finish(color_buf);
    }
#endif
}

#ifdef __3DS__
/* nds_gpu_compose (gfx.c): the GPU puts the 3D picture on the screens itself, gx_wait's read-back is not needed */
void gx_release(void) {
    if (gpu_pending) {
        gpu_pending = 0;
        pica_release();
    }
}

/* 1 when every 3D picture is drawn by the GPU (known after the first gx_render): no software drawing, no --gpu-check */
int gx_gpu_picture(void) { return gpu_on == 1 && !gpu_check_every; }

/* nds_compose_switch (gfx.c): a CPU-composed frame after GPU-composed ones; their pictures were never read back, so
 * the next gx_render draws the current list again instead of returning color_buf as it is */
static int redraw;
void gx_redraw(void) { redraw = 1; }
#else
static const int redraw = 0;
#endif

const u32 *gx_render(int w, int h, int k, int margin) {
    static int last_w, last_h;
    if (!color_buf) {
        color_buf = os_mem_alloc(0, MAX_W * MAX_H * 4);
        z_buf = os_mem_alloc(0, MAX_W * MAX_H * 4);
        id_buf = os_mem_alloc(0, MAX_W * MAX_H);
        if (nds_trans_id) tid_buf = os_mem_alloc(0, MAX_W * MAX_H);
        tex_arena = os_mem_alloc(0, TEX_ARENA * 4);
        if (!color_buf || !z_buf || !id_buf || !tex_arena) nds_fatal("memoire insuffisante pour la 3D");
    }
    static int calls_since, last_gap, final_pending;
    int interp = interp_on();
    while (__sync_lock_test_and_set(&list_lock, 1)) os_yield();
    int fresh = list_fresh;
    if (fresh) {
        int t = interp ? list_old : list_shown;
        if (interp) list_old = list_shown;
        list_shown = list_ready;
        list_ready = t;
        list_fresh = 0;
    }
    __sync_lock_release(&list_lock);
    calls_since++;
    if (fresh) {
        last_gap = calls_since;
        calls_since = 0;
    }
    /* un jeu a 30 images/s : a son image neuve, on montre d'abord le milieu du chemin depuis la precedente, puis l'image elle-meme */
    int mid = interp && fresh && last_gap >= 2 && last_gap <= 3 && interp_midpoint();
    int finish = !fresh && final_pending;
    final_pending = mid;
    if (!fresh && !finish && !redraw && w == last_w && h == last_h) return color_buf;
#ifdef __3DS__
    redraw = 0;
#endif
    last_w = w;
    last_h = h;
    cur_state = &list_state[list_shown];
    Raster ra = {w, h, k, margin, polys[mid ? LIST_MID : list_shown], poly_count[mid ? LIST_MID : list_shown]};
    for (int i = 0; i < 32; i++) {
        u32 c = cur_state->toon[i];
        toon8[i] = ((c & 31) * 255 / 31) | (((c >> 5) & 31) * 255 / 31) << 8 | (((c >> 10) & 31) * 255 / 31) << 16;
    }
    for (int i = 0; i < 8; i++) {
        u32 c = cur_state->edge[i];
        edge8[i] = ((c & 31) * 255 / 31) | (((c >> 5) & 31) * 255 / 31) << 8 | (((c >> 10) & 31) * 255 / 31) << 16;
    }
    tex_cache_check();
#ifdef __3DS__
    if (gpu_render(&ra)) return color_buf;
#endif
    prepare_polys(&ra);
    gfx_parallel(clear_band, &ra);
    next_strip = 0;
    gfx_parallel(raster_band, &ra);
    if (cur_state->disp3d & 0x20) gfx_parallel(edge_band, &ra);
#ifdef __3DS__
    if (gpu_check_pending) gpu_compare();
#endif
    return color_buf;
}

u32 nds_swaps;

/* nds_trans_id: the DS draws the translucent polygons sorted by their lowest, then their highest screen row (top row 0),
 * the list order among equals, unless SWAP_BUFFERS bit 0 asks for the list order; with the ID rule the first one drawn
 * at a pixel stays. The translucent polygons of the list are put in that order in their own slots (the opaque ones are
 * drawn first and keep theirs). */
static void trans_sort(Poly *list, int n) {
    static u32 key[MAX_POLYS];
    static u16 at[MAX_POLYS], idx[MAX_POLYS], tmp_idx[MAX_POLYS]; /* at: the list slot of the m-th translucent polygon */
    static Poly hold;
    int m = 0;
    float h = (float)(vp_y2 - vp_y1 + 1) * 0.5f;
    for (int i = 0; i < n; i++) {
        const Poly *p = &list[i];
        if (!p->translucent) continue;
        s32 top = 1 << 20, bottom = -(1 << 20);
        for (int j = 0; j < p->n; j++) {
            float w = p->v[j].w;
            s32 y = w > 0 ? 191 - vp_y1 - (s32)ffloor((p->v[j].y / w + 1.0f) * h) : 0;
            y = y < 0 ? 0 : y > 255 ? 255 : y;
            if (y < top) top = y;
            if (y > bottom) bottom = y;
        }
        key[m] = (u32)bottom << 8 | (u32)top;
        at[m] = (u16)i;
        idx[m] = (u16)m;
        m++;
    }
    if (m < 2) return;
    for (int w = 1; w < m; w *= 2) /* merge sort: stable */
        for (int lo = 0; lo < m; lo += 2 * w) {
            int mid = lo + w < m ? lo + w : m, hi = lo + 2 * w < m ? lo + 2 * w : m, a = lo, b = mid, o = lo;
            while (a < mid || b < hi) tmp_idx[o++] = b >= hi || (a < mid && key[idx[a]] <= key[idx[b]]) ? idx[a++] : idx[b++];
            for (int i = lo; i < hi; i++) idx[i] = tmp_idx[i];
        }
    /* slot at[k] takes the polygon of slot at[idx[k]]: the cycles of the permutation, one polygon held aside */
    for (int k = 0; k < m; k++) tmp_idx[k] = 0;
    for (int k = 0; k < m; k++) {
        if (tmp_idx[k] || idx[k] == k) continue;
        nds_copy(&hold, &list[at[k]], sizeof(Poly));
        int j = k;
        while (idx[j] != k) {
            nds_copy(&list[at[j]], &list[at[idx[j]]], sizeof(Poly));
            tmp_idx[j] = 1;
            j = idx[j];
        }
        nds_copy(&list[at[j]], &hold, sizeof(Poly));
        tmp_idx[j] = 1;
    }
}

/* appele a chaque VBlank par le fil du jeu : si le jeu a demande l'echange, sa liste part au dessin */
void gx_begin_frame(void) {
    if (!swap_pending) return;
    swap_pending = 0;
    nds_swaps++;
    ListState *st = &list_state[build];
    /* nds_gx_fast: the banks given to the textures and their palettes cannot be written by the CPU (on the DS they
     * have no CPU address until VRAMCNT gives them back): with no bank changed since this list's last copy, its
     * copy is still the same (about 2 ms of the game thread at each SWAP_BUFFERS) */
    extern u32 vram_generation;
    static u32 copied_at[4];
    int same = nds_gx_fast && copied_at[build] == vram_generation + 1;
    copied_at[build] = vram_generation + 1;
    /* and of the others only the slots whose bank changed (vram_slot_key: the bank and its generation) */
    extern u32 vram_slot_key(const u8 *p);
    static const u8 *tex_from[4][4], *pal_from[4][6];
    static u32 tex_key[4][4], pal_key[4][6];
    for (int i = 0; i < 4 && !same; i++) {
        u8 *src = vram_tex_slot(i);
        st->has_tex[i] = src != 0;
        if (nds_gx_fast) {
            u32 key = src ? vram_slot_key(src) : 0;
            if (src == tex_from[build][i] && key == tex_key[build][i]) continue;
            tex_from[build][i] = src, tex_key[build][i] = key;
        }
        if (src) nds_copy(st->tex[i], src, KB(128));
    }
    for (int i = 0; i < 6 && !same; i++) {
        u8 *src = vram_texpal_slot(i);
        st->has_pal[i] = src != 0;
        if (nds_gx_fast) {
            u32 key = src ? vram_slot_key(src) : 0;
            if (src == pal_from[build][i] && key == pal_key[build][i]) continue;
            pal_from[build][i] = src, pal_key[build][i] = key;
        }
        if (src) nds_copy(st->pal[i], src, KB(16));
    }
    st->disp3d = REG16(IO + 0x60);
    st->clear = REG32(IO + 0x350);
    st->cdepth = REG16(IO + 0x354) & 0x7FFF;
    st->aref = REG8(IO + 0x340) & 31;
    st->flags = swap_flags;
    nds_copy(st->toon, DS(IO + 0x380), 64);
    nds_copy(st->edge, DS(IO + 0x330), 16);
    st->vx1 = vp_x1;
    st->vy1 = vp_y1;
    st->vx2 = vp_x2;
    st->vy2 = vp_y2;
    if (nds_trans_id && !(swap_flags & 1)) trans_sort(polys[build], poly_count[build]);
    REG16(IO + 0x604) = (u16)poly_count[build];
    while (__sync_lock_test_and_set(&list_lock, 1)) os_yield();
    int t = list_ready;
    list_ready = build;
    build = t;
    list_fresh = 1;
    __sync_lock_release(&list_lock);
    poly_count[build] = 0;
    if (defer_n) { /* nds_swap_wait: the next frame's commands, up to its own SWAP_BUFFERS (the rest waits again) */
        u32 i = 0;
        while (i < defer_n && !swap_pending) {
            u32 cmd = defer_buf[i];
            exec(cmd, &defer_buf[i + 1]);
            i += 1 + param_count[cmd];
        }
        u32 k = 0;
        while (i < defer_n) defer_buf[k++] = defer_buf[i++];
        defer_n = k;
    }
}
