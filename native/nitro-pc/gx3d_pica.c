/* The 3D of gx3d.c drawn by the PICA200 (citro3d) of the 3DS: the polygons are already transformed and clipped by gx3d.c,
 * the GPU fills them into a 256x192 target, which is read back for the 2D composition of gfx.c. Only on the 3DS. */
#ifdef __3DS__
#include <3ds.h>
#include <citro3d.h>
#include <stdlib.h>
#include <string.h>
#include "pica.h"

extern u32 nds_pica_shader[];          /* gx3d_pica.v.pica, assembled by the build */
extern const u32 nds_pica_shader_size; /* bytes */

#define W 256 /* the DS picture */
#define H 192
#define VBO_VERTS 24576
#define TEXC 1024 /* GPU textures, a power of two */
#define CMDBUF 0x80000 /* bytes of GPU commands per frame: a batch costs about 100 words with its state */
#define CMD_SPARE 512  /* words kept for a batch and the end of the frame (C3D_FrameEnd) */

typedef struct { float x, y, z, w, r, g, b, a, s, t; } GVtx;
typedef struct { const unsigned int *src; u16 w, h; C3D_Tex tex; } TexSlot;

static int ready = -1;
static LightLock gpu_lock; /* held by the render thread from pica_begin to pica_finish */
volatile int pica_stage;   /* 1 drawing, 2 submitted, 3 reading back, 0 idle (os_3ds.c watchdog) */
static C3D_RenderTarget *target;
static DVLB_s *dvlb;
static shaderProgram_s prog;
static C3D_AttrInfo attr;
static C3D_BufInfo buf;
static GVtx *vbo;
static u32 *readback;
static u32 *fence; /* 32 bytes of linear heap for queue_wait's copy */
static int vbo_n, batch_start, wmode, cmd_full;
static float wnear;
void nds_log(const char *fmt, ...);
static TexSlot texc[TEXC];
static int texc_full, tex_dirty;
#define TEXC_GONE ((const unsigned int *)1) /* a slot whose texture was dropped (pica_tex_drop) */
static u8 morton[64];
/* nds_wide (pica_wide): the 3D AW = 320 DS pixels wide instead of 256. gx3d.c narrows every vertex's x by 256/320
 * before clipping, so the middle 256 columns are the picture the DS draws and the 32 on each side show more of the
 * scene. The target is then TW = 512 wide (a texture's width is a power of two): the 3D in its columns 0..AW-1, the
 * DS picture in columns OX..OX+255. Without nds_wide TW = AW = W and OX = 0. */
int pica_want_wide; /* gx3d.c, before pica_init: nds_wide without --gpu-check */
static int TW = W, AW = W, OX, wide_geo, frame_full;
int pica_wide(void) { return wide_geo; } /* 0, else the nds_wide mode (1 or 2) */
/* nds_3ds_scale 3 (os_screen_scale): the 3D drawn at the screens' own size, 5/4 of the DS one, so that its pixels are
 * the screen's (the 2D stays sharp as with 2): TH = 240 rows, the AW DS columns in AP = AW * 5 / 4 target columns, the
 * DS picture in columns OP..OP+WP-1 (TW 512). Without it TH = H, AP = AW, OP = OX, WP = W, all in DS pixels. */
static int native, TH = H, AP = W, OP, WP = W;
static inline int npx(int v) { return native ? v * 5 / 4 : v; } /* DS pixels to target pixels */
static void tex_wide(C3D_Tex *t);

/* the state that a batch of triangles shares */
typedef struct { const unsigned int *texels; u16 tw, th; u8 wrap_s, wrap_t, decal, alpha_tex, depth_write, depth_equal, id, keep_id, tid; } Key;
static Key cur;
static int cur_valid;

int pica_init(void) {
    if (ready >= 0) return ready;
    ready = 0;
    LightLock_Init(&gpu_lock);
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            morton[y * 8 + x] = (u8)((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3));
    if (!C3D_Init(CMDBUF)) return 0;
    extern int os_screen_scale; /* os_3ds.c: the wide 3D needs the 1.25 times larger, sharp screens */
    if (pica_want_wide && os_screen_scale >= 2) {
        wide_geo = pica_want_wide, TW = 512, AW = 320, OX = 32;
        nds_log("3D: %d pixels wide (nds_wide)", AW);
    }
    native = os_screen_scale == 3;
    if (native) TW = 512, TH = H * 5 / 4;
    AP = npx(AW), OP = npx(OX), WP = npx(W);
    if (native) nds_log("3D: drawn %dx%d, the screens' pixels (nds_3ds_scale 3)", AP, TH);
    target = C3D_RenderTargetCreate(TW, TH, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    vbo = linearAlloc(VBO_VERTS * sizeof(GVtx));
    readback = linearAlloc(TW * TH * 4);
    fence = linearAlloc(32);
    dvlb = DVLB_ParseFile(nds_pica_shader, nds_pica_shader_size);
    if (!target || !vbo || !readback || !fence || !dvlb) return 0;
    shaderProgramInit(&prog);
    shaderProgramSetVsh(&prog, &dvlb->DVLE[0]);
    AttrInfo_Init(&attr);
    AttrInfo_AddLoader(&attr, 0, GPU_FLOAT, 4); /* position */
    AttrInfo_AddLoader(&attr, 1, GPU_FLOAT, 4); /* colour */
    AttrInfo_AddLoader(&attr, 2, GPU_FLOAT, 2); /* texture coordinates */
    BufInfo_Init(&buf);
    BufInfo_Add(&buf, vbo, sizeof(GVtx), 3, 0x210);
    ready = 1;
    return 1;
}

static void tex_forget(void) {
    for (int i = 0; i < TEXC; i++)
        if (texc[i].src) {
            if (texc[i].src != TEXC_GONE) C3D_TexDelete(&texc[i].tex);
            texc[i].src = 0;
        }
    texc_full = 0;
}

/* called between frames (gx_render): no GPU command uses the textures any more */
void pica_tex_flush(void) { tex_dirty = 1; }

/* nds_tex_partial: one decoded texture is no longer used; its GPU copy is deleted at the next pica_begin. A deleted
 * slot keeps a marker so that the slots probed after it stay reachable; a new texture may take it. */
static const unsigned int *tex_drops[256];
static int tex_ndrops;
void pica_tex_drop(const unsigned int *src) {
    if (tex_ndrops < 256) tex_drops[tex_ndrops++] = src;
    else tex_dirty = 1; /* too many: every GPU copy goes */
}

/* the GPU copy of a decoded texture: tiled 8x8 (Morton order inside a tile), bytes A, B, G, R; row t of the DS texture is v = t/h */
static C3D_Tex *tex_get(const unsigned int *src, int w, int h) {
    u32 at = ((u32)(uintptr_t)src >> 4) * 2654435761u >> 22 & (TEXC - 1);
    TexSlot *gone = 0; /* the first deleted slot on the way */
    for (int probe = 0; probe < TEXC; probe++, at = (at + 1) & (TEXC - 1)) {
        TexSlot *e = &texc[at];
        if (e->src == src && e->w == w && e->h == h) return &e->tex;
        if (e->src == TEXC_GONE && !gone) gone = e;
        if (e->src && !(gone && probe == TEXC - 1)) continue;
        if (gone) e = gone;
        if (texc_full || (!gone && probe >= TEXC / 2) || !C3D_TexInit(&e->tex, (u16)w, (u16)h, GPU_RGBA8)) {
            texc_full = 1; /* the linear heap or the table is full: the next frame starts again from an empty cache */
            tex_dirty = 1;
            return 0;
        }
        u32 *dst = e->tex.data;
        for (int y = 0; y < h; y++) {
            const unsigned int *row = src + (h - 1 - y) * w; /* the GPU's t = 0 is the bottom row: DS row 0 goes last */
            u32 *tiles = dst + (y >> 3) * (w >> 3) * 64;
            const u8 *m = morton + (y & 7) * 8;
            for (int x = 0; x < w; x++) tiles[(x >> 3) * 64 + m[x & 7]] = __builtin_bswap32(row[x]);
        }
        C3D_TexFlush(&e->tex);
        C3D_TexSetFilter(&e->tex, GPU_NEAREST, GPU_NEAREST);
        e->src = src;
        e->w = (u16)w;
        e->h = (u16)h;
        return &e->tex;
    }
    texc_full = tex_dirty = 1; /* every slot taken: the cache restarts at the next frame */
    return 0;
}

static void flush_batch(void) {
    if (vbo_n > batch_start) C3D_DrawArrays(GPU_TRIANGLES, batch_start, vbo_n - batch_start);
    batch_start = vbo_n;
}

static const GPU_TEXTURE_WRAP_PARAM wraps[3] = {GPU_CLAMP_TO_EDGE, GPU_REPEAT, GPU_MIRRORED_REPEAT};

/* nds_gpu_edge: the polygon IDs go to the stencil (8 bits beside the 24-bit depth); after the drawing the CPU marks
 * the edges in the target (edge_pass) */
static int edge_on, edge_pending, edge_failed;
static u32 edge_word[8]; /* the edge colours as target words (bytes A, B, G, R), alpha 0 */
static u8 *edge_mark;    /* by tiled index, 4 bits a pixel: 0, or 1 + the edge colour of an edge pixel */
static u16 edge_col[512]; /* the tiled index of column x in row 0 (Morton bits of x, tile column), TW columns */
/* nds_gpu_edge 2: the marks go to edge_ov, a texture of the target's tiled layout in the linear heap (the CPU may
 * not write the target, it lies in VRAM), which the GPU draws over the target: no copy of the colour buffer */
static u32 *edge_ov;     /* by tiled index: 0, or the edge colour with alpha 255 */
static u32 *edge_list;   /* the tiled indexes marked last time, to clear them */
static int edge_nlist;   /* > EDGE_LIST: too many, the whole of edge_ov is cleared */
#define EDGE_LIST (TW * TH / 4)
static C3D_Tex edge_tex;
static GVtx *edge_quad;
static C3D_BufInfo edge_buf;
/* nds_edge_aa: the colours of the target, untiled as the depth, to blend each edge pixel with its farther neighbour
 * (the pixel behind it) as the DS anti-aliasing does: 17/32 of the edge colour */
static int edge_aa, edge_back_failed;
/* nds_trans_id: the stencil holds 0x40 | the ID of the translucent pixel drawn there, or 0 */
static int trans_on;
static u32 *edge_back;
static void tex_alias(C3D_Tex *t, void *data);

static void apply(const Key *k) {
    C3D_DepthTest(true, k->depth_equal ? GPU_LEQUAL : GPU_LESS, k->depth_write ? GPU_WRITE_ALL : GPU_WRITE_COLOR);
    if (edge_on) C3D_StencilTest(true, GPU_ALWAYS, k->id, 0xFF, k->keep_id ? 0 : 0xFF); /* keep_id: the ID stays */
    else if (trans_on) {
        if (k->tid & 0x40) C3D_StencilTest(true, GPU_NOTEQUAL, k->tid, 0x7F, 0x7F); /* not over its own ID, then marks it */
        else if (k->tid) C3D_StencilTest(true, GPU_ALWAYS, 0, 0x7F, 0x7F);         /* an opaque pixel clears the mark */
        else C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    }
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_Tex *t = k->texels ? tex_get(k->texels, k->tw, k->th) : 0;
    if (!t) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        return;
    }
    C3D_TexSetWrap(t, wraps[k->wrap_s], wraps[k->wrap_t]);
    C3D_TexBind(0, t);
    if (k->decal) {
        /* rgb = texture * texture alpha + vertex * (1 - texture alpha) */
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_TEXTURE0);
        C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_INTERPOLATE);
        if (k->alpha_tex) {
            C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
            C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        } else { /* the holes of an opaque texture stay holes */
            C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
            C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
        }
    } else {
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
    }
}

void pica_begin(const PicaFrame *f) {
    if (tex_dirty) {
        tex_forget();
        tex_dirty = 0;
    }
    for (int d = 0; d < tex_ndrops; d++) {
        u32 at = ((u32)(uintptr_t)tex_drops[d] >> 4) * 2654435761u >> 22 & (TEXC - 1);
        for (int probe = 0; probe < TEXC && texc[at].src; probe++, at = (at + 1) & (TEXC - 1))
            if (texc[at].src == tex_drops[d]) {
                C3D_TexDelete(&texc[at].tex);
                texc[at].src = TEXC_GONE;
                /* nothing is probed after a deleted slot that an empty one follows: it is empty too */
                if (!texc[(at + 1) & (TEXC - 1)].src)
                    for (; texc[at].src == TEXC_GONE; at = (at - 1) & (TEXC - 1)) texc[at].src = 0;
                break;
            }
    }
    tex_ndrops = 0;
    LightLock_Lock(&gpu_lock);
    pica_stage = 1;
    C3D_FrameBegin(0);
    C3D_FrameDrawOn(target);
    C3D_BindProgram(&prog);
    C3D_SetAttrInfo(&attr);
    C3D_SetBufInfo(&buf);
    C3D_CullFace(GPU_CULL_NONE); /* gx3d.c has culled */
    u32 c = f->clear;
    float d = f->clear_depth < 0 ? 0 : f->clear_depth > 1 ? 1 : f->clear_depth;
    edge_on = f->edge && (edge_mark || edge_ov);
    edge_pending = edge_on;
    edge_aa = edge_on && f->edge_aa;
    trans_on = !edge_on && f->trans_id;
    if (edge_on) {
        for (int i = 0; i < 8; i++) edge_word[i] = __builtin_bswap32(f->edge_color[i]) & 0xFFFFFF00u;
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE); /* the ID of every drawn pixel (as gx3d.c) */
    } else if (trans_on)
        C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE); /* apply() sets the test of each batch */
    else
        C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    /* depth in bits 0..23, stencil (the clear's polygon ID) in bits 24..31 */
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, __builtin_bswap32(c), (u32)(d * 0xFFFFFF) | (u32)(edge_on ? f->clear_id & 63 : 0) << 24);
    if (wide_geo) {
        /* nds_wide: the viewport 5/4 as wide about its middle, as gx3d.c narrowed x (a full-width one fills columns
         * 0..AW-1); a narrower one keeps its own DS columns (scissor), so its picture is the DS one */
        frame_full = f->vx == 0 && f->vw == W;
        const int x0 = OX + f->vx - f->vw / 8, x1 = x0 + f->vw + f->vw / 4;
        C3D_SetViewport((u32)npx(x0), (u32)npx(f->vy), (u32)(npx(x1) - npx(x0)), (u32)(npx(f->vy + f->vh) - npx(f->vy)));
        if (frame_full) C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, (u32)npx(f->vy), (u32)AP, (u32)npx(f->vy + f->vh));
        else C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)npx(OX + f->vx), (u32)npx(f->vy), (u32)npx(OX + f->vx + f->vw), (u32)npx(f->vy + f->vh));
    } else { /* nds_3ds_scale 3: every edge 5/4 as far (npx), as the target */
        C3D_SetViewport((u32)npx(f->vx), (u32)npx(f->vy), (u32)(npx(f->vx + f->vw) - npx(f->vx)), (u32)(npx(f->vy + f->vh) - npx(f->vy)));
        C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)npx(f->vx), (u32)npx(f->vy), (u32)npx(f->vx + f->vw), (u32)npx(f->vy + f->vh));
    }
    /* depth = -z/w: gx3d.c gives z/w in -1..1 (near at -1), the vertices carry -(z + w) / 2 */
    C3D_DepthMap(true, -1.0f, 0.0f);
    wmode = f->wmode;
    wnear = f->wnear;
    if (f->blend)
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_MAX, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ONE);
    else
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_AlphaTest(true, GPU_GREATER, f->alpha_ref);
    vbo_n = batch_start = 0;
    cur_valid = 0;
}

void pica_poly(const PicaPoly *p) {
    if (p->n < 3 || vbo_n + (p->n - 2) * 3 > VBO_VERTS) return;
    Key k;
    memset(&k, 0, sizeof k); /* the padding too: the keys are compared with memcmp */
    if (p->texels) {
        k.texels = p->texels;
        k.tw = p->tex_w;
        k.th = p->tex_h;
        k.wrap_s = p->wrap_s;
        k.wrap_t = p->wrap_t;
        k.decal = p->decal;
        k.alpha_tex = p->alpha_tex;
    }
    k.depth_write = p->depth_write;
    k.depth_equal = p->depth_equal;
    k.keep_id = edge_on && p->keep_id;
    k.id = edge_on && !k.keep_id ? p->id & 63 : 0; /* without the edge marking the ID does not split the batches */
    k.tid = trans_on ? p->tid : 0;
    if (!cur_valid || memcmp(&k, &cur, sizeof k)) {
        /* a new batch: the command buffer must hold it (an overflow stops the console, svcBreak in libctru) */
        u32 size, offset;
        GPUCMD_GetBuffer(0, &size, &offset);
        if (offset + CMD_SPARE > size) {
            if (!cmd_full) nds_log("3D: GPU command buffer full, polygons dropped");
            cmd_full = 1;
            return;
        }
        flush_batch();
        apply(&k);
        cur = k;
        cur_valid = 1;
    }
    float is = p->tex_w ? 1.0f / p->tex_w : 0, it = p->tex_h ? 1.0f / p->tex_h : 0;
    GVtx g[10];
    for (int i = 0; i < p->n; i++) {
        const PicaVtx *v = &p->v[i];
        GVtx *o = &g[i];
        o->x = v->x;
        o->y = v->y;
        o->w = v->w;
        /* z mode: depth (z/w + 1) / 2; w mode: depth w / 4096, linear between the vertices */
        o->z = wmode ? (wnear > 0 ? wnear - v->w : -v->w * v->w * (1.0f / 4096)) : -(v->z + v->w) * 0.5f;
        o->r = v->r;
        o->g = v->g;
        o->b = v->b;
        o->a = v->a;
        o->s = v->s * is;
        o->t = v->t * it;
    }
    for (int i = 1; i + 1 < p->n; i++) {
        vbo[vbo_n++] = g[0];
        vbo[vbo_n++] = g[i];
        vbo[vbo_n++] = g[i + 1];
    }
}

void pica_submit(void) {
    flush_batch();
    GSPGPU_FlushDataCache(vbo, (u32)vbo_n * sizeof(GVtx));
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    pica_stage = 2;
}

/* nds_gpu_edge: once, after pica_init; mode 2 draws the marks by the GPU (falls back to mode 1 without the memory) */
void pica_edge_init(unsigned mode) {
    if (ready != 1 || edge_mark || edge_ov || edge_failed) return;
    for (int x = 0; x < TW; x++) edge_col[x] = (u16)((x >> 3) * 64 + morton[x & 7]);
    if (mode == 2) {
        edge_ov = linearAlloc(TW * TH * 4);
        edge_list = malloc(EDGE_LIST * sizeof *edge_list);
        edge_quad = linearAlloc(4 * sizeof(GVtx));
        if (edge_ov && edge_list && edge_quad) {
            memset(edge_ov, 0, TW * TH * 4);
            edge_nlist = 0;
            /* the target's AP columns (all without nds_wide); texture rows from the top: t = 1 - row / 256 (rows
             * TH..255 are never sampled) */
            static const float corner[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
            const float right = (float)AP / TW;
            for (int i = 0; i < 4; i++)
                edge_quad[i] = (GVtx){corner[i][0] > 0 ? 2 * right - 1 : -1.0f, corner[i][1], -0.5f, 1, 1, 1, 1, 1,
                                      corner[i][0] > 0 ? right : 0.0f, corner[i][1] > 0 ? 1.0f : 1.0f - (float)TH / 256};
            GSPGPU_FlushDataCache(edge_quad, 4 * sizeof(GVtx));
            BufInfo_Init(&edge_buf);
            BufInfo_Add(&edge_buf, edge_quad, sizeof(GVtx), 3, 0x210);
            tex_alias(&edge_tex, edge_ov);
            tex_wide(&edge_tex);
            return;
        }
        if (edge_ov) linearFree(edge_ov);
        if (edge_quad) linearFree(edge_quad);
        free(edge_list);
        edge_ov = 0;
        nds_log("3D: no memory for the edge marking by the GPU, by the CPU");
    }
    edge_mark = malloc(TW * TH / 2);
    if (!edge_mark) {
        edge_failed = 1;
        nds_log("3D: no memory for the edge marking");
        return;
    }
}

/* the last C3D_SyncDisplayTransfer / C3D_SyncTextureCopy has ended when this returns. They wait for the PPF event,
 * which an earlier transfer (the screens of the last frame) may have left set, and then return while the copy still
 * runs; a second, 16-byte copy first waits for citro3d's queue, which holds the first one. */
static void queue_wait(void) {
    C3D_SyncTextureCopy(fence, GX_BUFFER_DIM(1, 0), fence + 4, GX_BUFFER_DIM(1, 0), 16, GX_TRANSFER_RAW_COPY(1));
}

/* a raw copy of a tiled buffer, ended when this returns */
static void edge_copy(u32 *src, u32 *dst) {
    const u32 dim = GX_BUFFER_DIM(TW * 8 * 4 >> 4, 0); /* a row of tiles, no gap */
    C3D_SyncTextureCopy(src, dim, dst, dim, TW * TH * 4, GX_TRANSFER_RAW_COPY(1));
    queue_wait();
}

/* the tiled index of row y, column 0: Morton bits of y and the tile row (morton[] is separable in x and y) */
static inline u32 edge_row(int y) { return (u32)(y >> 3) * (TW >> 3) * 64 + morton[(y & 7) * 8]; }

/* the edge marking of gx3d.c edge_band on the drawn target: a pixel whose neighbour (left, right, above, below) has another
 * polygon ID and is farther takes the edge colour of its own ID / 8, its alpha stays. The depth/stencil buffer and
 * then the colour buffer are copied as they are (tiled) into readback, the changed colours copied back. The test is the
 * same whichever way the rows run, so only the tiling is undone. Waits for the drawing (outside a citro3d frame). */
static void edge_pass_gpu(void);
static void edge_pass(void) {
    edge_pending = 0;
    if (edge_ov) {
        edge_pass_gpu();
        return;
    }
    edge_copy((u32 *)target->frameBuf.depthBuf, readback);
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)readback, TW * TH * 4);
    const u32 *dep = readback;
    memset(edge_mark, 0, TW * TH / 2);
    int changed = 0;
    for (int y = 1; y < TH - 1; y++) {
        u32 r = edge_row(y), up = edge_row(y - 1), down = edge_row(y + 1);
        for (int x = 1; x < AP - 1; x++) {
            u32 at = r + edge_col[x];
            u32 d = dep[at], id = d >> 24, z = d & 0xFFFFFF;
            u32 n0 = dep[r + edge_col[x - 1]], n1 = dep[r + edge_col[x + 1]], n2 = dep[up + edge_col[x]], n3 = dep[down + edge_col[x]];
            if (((n0 >> 24) != id && z < (n0 & 0xFFFFFF)) || ((n1 >> 24) != id && z < (n1 & 0xFFFFFF)) ||
                ((n2 >> 24) != id && z < (n2 & 0xFFFFFF)) || ((n3 >> 24) != id && z < (n3 & 0xFFFFFF))) {
                edge_mark[at >> 1] |= (u8)((1 + ((id & 63) >> 3)) << ((at & 1) * 4));
                changed = 1;
            }
        }
    }
    if (!changed) return;
    edge_copy((u32 *)target->frameBuf.colorBuf, readback);
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)readback, TW * TH * 4);
    for (u32 i = 0; i < (u32)TW * TH / 2; i++) {
        u32 m = edge_mark[i];
        if (!m) continue;
        if (m & 15) readback[i * 2] = (readback[i * 2] & 0xFF) | edge_word[(m & 15) - 1];
        if (m >> 4) readback[i * 2 + 1] = (readback[i * 2 + 1] & 0xFF) | edge_word[(m >> 4) - 1];
    }
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)readback, TW * TH * 4);
    edge_copy(readback, (u32 *)target->frameBuf.colorBuf);
}

/* nds_gpu_edge 2: the same test, the marks into edge_ov, then one quad over the target: rgb from edge_ov where its
 * alpha is not 0, the target's alpha stays. The depth/stencil buffer is untiled by the GPU (the transfer of
 * pica_finish: row 0 is the top, as row 0 of the tiles), so the test reads the rows in order and passes over a pixel
 * whose four neighbours have its polygon ID at once. */
static void edge_pass_gpu(void) {
    C3D_SyncDisplayTransfer((u32 *)target->frameBuf.depthBuf, GX_BUFFER_DIM(TW, TH), readback, GX_BUFFER_DIM(TW, TH),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    int aa = edge_aa && !edge_back_failed;
    if (aa && !edge_back && !(edge_back = linearAlloc(TW * TH * 4))) {
        edge_back_failed = 1;
        aa = 0;
        nds_log("3D: no memory for the edge blending, plain edges");
    }
    if (aa)
        C3D_SyncDisplayTransfer((u32 *)target->frameBuf.colorBuf, GX_BUFFER_DIM(TW, TH), edge_back, GX_BUFFER_DIM(TW, TH),
                                GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    queue_wait();
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)readback, TW * TH * 4);
    if (aa) svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)edge_back, TW * TH * 4);
    if (edge_nlist > EDGE_LIST) memset(edge_ov, 0, TW * TH * 4);
    else
        for (int i = 0; i < edge_nlist; i++) edge_ov[edge_list[i]] = 0;
    int n = 0;
    for (int y = 1; y < TH - 1; y++) {
        const u32 *row = readback + y * TW, *above = row - TW, *below = row + TW;
        u32 r = edge_row(y);
        for (int x = 1; x < AP - 1; x++) {
            u32 d = row[x], n0 = row[x - 1], n1 = row[x + 1], n2 = above[x], n3 = below[x];
            if (!(((n0 ^ d) | (n1 ^ d) | (n2 ^ d) | (n3 ^ d)) >> 24)) continue;
            u32 id = d >> 24, z = d & 0xFFFFFF;
            /* the farther neighbour that makes the edge: left, right, above, below */
            int k = (n0 >> 24) != id && z < (n0 & 0xFFFFFF)   ? -1
                    : (n1 >> 24) != id && z < (n1 & 0xFFFFFF) ? 1
                    : (n2 >> 24) != id && z < (n2 & 0xFFFFFF) ? -TW
                    : (n3 >> 24) != id && z < (n3 & 0xFFFFFF) ? TW
                                                              : 0;
            if (k) {
                u32 at = r + edge_col[x], e = edge_word[(id & 63) >> 3];
                if (aa) {
                    u32 b = edge_back[y * TW + x + k]; /* bytes A, B, G, R; a clear pixel (alpha 0) leaves the edge colour */
                    if (b & 0xFF) {
                        u32 m = 0;
                        for (int s = 8; s < 32; s += 8) m |= ((((e >> s) & 255) * 17 + ((b >> s) & 255) * 15) >> 5) << s;
                        e = m;
                    }
                }
                edge_ov[at] = e | 0xFF;
                if (n < EDGE_LIST) edge_list[n] = at;
                n++;
            }
        }
    }
    edge_nlist = n;
    if (!n) return;
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)edge_ov, TW * TH * 4);
    C3D_FrameBegin(0);
    C3D_FrameDrawOn(target);
    C3D_BindProgram(&prog);
    C3D_SetAttrInfo(&attr);
    C3D_SetBufInfo(&edge_buf);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_AlphaTest(true, GPU_GREATER, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ZERO, GPU_ONE);
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexBind(0, &edge_tex);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, 0, 4);
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
}

void pica_finish(unsigned int *out) {
    pica_stage = 3;
    if (edge_pending) edge_pass();
    /* waits for the drawing, then copies the tiled target to a linear buffer (row 0 = the top of the picture) */
    C3D_SyncDisplayTransfer((u32 *)target->frameBuf.colorBuf, GX_BUFFER_DIM(TW, TH), readback, GX_BUFFER_DIM(TW, TH),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    queue_wait();
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)readback, TW * TH * 4); /* 0.25 ms; through GSP: 1.7 ms */
    if (!native)
        for (int y = 0; y < H; y++) { /* nds_wide: the DS picture's columns */
            const u32 *src = readback + y * TW + OX;
            unsigned int *dst = out + y * W;
            for (int x = 0; x < W; x++) dst[x] = __builtin_bswap32(src[x]);
        }
    else /* nds_3ds_scale 3: the target pixel at the middle of each DS pixel */
        for (int y = 0; y < H; y++) {
            const u32 *src = readback + (y * 5 + 2) / 4 * TW + OP;
            unsigned int *dst = out + y * W;
            for (int x = 0; x < W; x++) dst[x] = __builtin_bswap32(src[(x * 5 + 2) / 4]);
        }
    pica_stage = 0;
    LightLock_Unlock(&gpu_lock);
}

/* at exit (os_exit, another thread): waits up to 2 s for the render thread's frame to end, then releases citro3d.
 * The lock is kept: a render thread that comes back stays in pica_begin until the process ends. 0 after a timeout:
 * the render thread is still inside a frame and may submit GPU commands, so GSP must stay open (os_exit skips
 * gfxExit; a submission after it faulted on the unmapped GSP shared memory and stopped the console). */
int pica_exit(void) {
    if (ready != 1) return 1;
    for (int i = 0; i < 200; i++) {
        if (LightLock_TryLock(&gpu_lock) == 0) {
            C3D_Fini();
            return 1;
        }
        svcSleepThread(10000000);
    }
    return 0;
}
/* ------------------------------------------------------------------ composition on the GPU (nds_gpu_compose, gfx.c) */
/* The 2D of an engine comes as a 256x256 RGBA texture of which rows 0..191 are used (gfx.c writes only those, the
 * memory holds only those): rgb the colour, alpha its weight over the 3D (255 solid 2D, 0 the 3D in front of this
 * colour, between: the 2D blended over the 3D). The 3D target is read as a texture of the same layout. A screen
 * is drawn in up to four passes over black, the same sums as gfx.c compose_rows:
 *   1. the 2D where alpha = 0 (the colour behind the 3D)
 *   2. the 3D, blended by its own alpha over that
 *   3. the 2D where alpha > 0, blended by that alpha over the 3D (alpha 255: the 2D alone)
 *   4. MASTER_BRIGHT: white or black, blended by bright/16
 * The framebuffers then receive the two targets (citro3d's display transfer) and are swapped at the VBlank. */
#define LAYER_BYTES (W * H * 4)
volatile unsigned int pica_shown; /* frames given to the screens (os_3ds.c counts them) */
static int compose_ready = -1, layer_buf;
static C3D_RenderTarget *screen_target[2];
static C3D_Tex layer_tex[2][2], tex3d; /* [buffer][engine]: the CPU fills one set while the GPU may still read the other */
static GVtx *quad;                     /* strips of 4 vertices at the Q_ indexes below */
static C3D_BufInfo quad_buf;
/* os_screen_scale (os_3ds.c, nds_3ds_scale): 1 and 2 show the picture 1.25 times as large, 320x240. With 2 each
 * screen is composed at the DS size into a coarse target, copied at twice the size (every DS pixel 2x2) into a fine
 * target, which is then drawn on the screen with linear filtering: edges of a DS pixel blend over less than one
 * screen pixel, the pixels keep one width (1 takes the nearest pixel: one column and row in four is doubled).
 * Composing straight at twice the size gives the same picture but costs the GPU 2 ms more a frame (SM64DS). */
static C3D_RenderTarget *fine_target[2], *coarse_target[2];
static C3D_Tex fine_tex[2], coarse_tex[2];
static int fine;
/* nds_wide: the top screen's coarse target holds AW columns, the DS picture in columns OX..OX+255. A frame whose
 * engine shows the 3D across the whole width (PicaScreen.wide, gfx.c) is composed wide: the 3D over all the columns,
 * the 2D layer's edges stretched over the sides (as melonDS-X432R's extended screen masks: a dark veil, a bar or a
 * text box that reaches the edge goes on beside it, a transparent edge leaves the 3D alone), then the AW columns
 * fill the 400 pixels of the top screen; another frame shows the middle 256 columns as without nds_wide. The edges
 * come from gfx.c (pica_side): a texture 8 wide, column 0 for the left side, 1 for the right, by row. */
static int wide_top;
static C3D_Tex side_tex[2]; /* [buffer], as layer_tex */
/* the vertices, + 4 * s for screen s */
#define Q_SCREEN 0      /* the picture on screen s: the layer without a fine target, else the fine target */
#define Q_SCREEN3D 8    /* without a fine target: the 3D at the same place */
#define Q_LAYER 16      /* the layer in the coarse target */
#define Q_3D 24         /* the 3D's DS columns at the same place */
#define Q_FULL 32       /* all the columns of the coarse target: a constant colour */
#define Q_COPY 40       /* the coarse target at twice the size over the fine target */
#define Q_WIDE3D 48     /* wide frame: the 3D's AW columns over the top coarse target */
#define Q_SIDE 52       /* + 4 * k: the top coarse target's columns left and right of the DS picture, side_tex column k */
#define Q_WIDESCREEN 60 /* wide frame: the fine target's 2 * AW columns over the whole top screen */
#define Q_NAT3D 64      /* nds_3ds_scale 3: the 3D's DS picture (WP columns) on screen s, pixel for pixel */
#define Q_NATWIDE3D 72  /* nds_3ds_scale 3, wide frame: the 3D's AP columns over the whole top screen */
#define QUADS 76
/* nds_smooth_2d (per game, 0 by default): 1 - the bottom screen, when it shows no 3D, is enlarged by Scale2x instead
 * of the 2x2 copy: each DS pixel becomes four, and a corner of the four takes the colour of the two neighbours beside
 * it when they agree (and the other two differ), so stair steps of pixel art and text become diagonals without blur.
 * The 512x384 picture (RGBA 5551, made by the CPU from the layer) is then filtered down to the screen as the fine
 * target is. Redone only when the layer changed. */
extern const u32 nds_smooth_2d;
static int smooth_on;
static C3D_Tex smooth_tex[2]; /* [buffer], as layer_tex: 512x512, rows 0..383 used */
static u64 smooth_hash[2][24];  /* by row of tiles, a hash of the layer each smooth_tex was made from */
static u16 smooth_col[512];   /* the tiled index of column x in row 0 */

/* the tiled index of row y, column 0, of a texture with `tiles` tiles a row */
static inline u32 smooth_row(int y, int tiles) { return (u32)(y >> 3) * tiles * 64 + morton[(y & 7) * 8]; }

static u32 smooth_rows, smooth_us, smooth_frames; /* --profile: the rows redone, the time taken */
typedef struct { const u32 *cur; int t16, n, rows[24]; u64 *tex; } SmoothJob;
void gfx_parallel(void (*fn)(void *arg, int band, int bands), void *arg); /* gfx.c: the render thread and the helpers */
#define SMOOTH_BANDS 8 /* gfx.c MAX_THREADS */

/* the rows of tiles job->rows[band], [band + bands]...: each row's 10 lines untiled into a small buffer, its 16 output
 * lines made in another and copied into the texture at once (the 3DS's memory is slow for scattered writes) */
static void smooth_band(void *arg, int band, int bands) {
    const SmoothJob *job = arg;
    static u16 lines_all[SMOOTH_BANDS][10][256];                                  /* lines 8 ty - 1 .. 8 ty + 8 */
    static u64 out_all[SMOOTH_BANDS][2 * 64 * 16] __attribute__((aligned(32))); /* output tile rows 2 ty, 2 ty + 1 */
    if (band >= SMOOTH_BANDS) return;
    if (bands > SMOOTH_BANDS) bands = SMOOTH_BANDS;
    u16 (*lines)[256] = lines_all[band];
    u64 *out = out_all[band];
    const u32 *cur = job->cur;
    for (int k = band; k < job->n; k += bands) {
        int ty = job->rows[k];
        for (int i = 0; i < 10; i++) {
            int y = ty * 8 - 1 + i;
            y = y < 0 ? 0 : y >= H ? H - 1 : y;
            u16 *o = lines[i];
            if (job->t16) {
                const u16 *d = (const u16 *)cur + smooth_row(y, 32);
                for (int x = 0; x < W; x++) o[x] = d[smooth_col[x]];
            } else { /* bytes A, B, G, R: 5 bits of each colour, alpha 1 (a screen without the 3D is solid) */
                const u32 *d = cur + smooth_row(y, 32);
                for (int x = 0; x < W; x++) {
                    u32 c = d[smooth_col[x]];
                    o[x] = (u16)((c >> 27) << 11 | ((c >> 19) & 31) << 6 | ((c >> 11) & 31) << 1 | 1);
                }
            }
        }
        /* a DS pixel (x, y) gives the 2x2 block (2x, 2y) of the 512-wide texture: in Morton order its four texels
         * are consecutive, in tile (x >> 2, y >> 2) of the 2x2 tiles of DS tile (x >> 3, y >> 3), at 4 * morton(x & 3, y & 3) */
        for (int r = 0; r < 8; r++) {
            const u16 *up = lines[r], *cu = lines[r + 1], *dn = lines[r + 2];
            u64 *row = out + (r >> 2) * 64 * 16 + morton[(r & 3) * 8];
            for (int x = 0; x < W; x++) {
                u16 b2 = up[x], d = cu[x ? x - 1 : x], e = cu[x], f = cu[x + 1 < W ? x + 1 : x], h = dn[x];
                u64 q = e * 0x0001000100010001ull;
                if (b2 != h && d != f) { /* texels: (0,0) (1,0) (0,1) (1,1) */
                    u64 p0 = d == b2 ? d : e, p1 = b2 == f ? f : e, p2 = d == h ? d : e, p3 = h == f ? f : e;
                    q = p0 | p1 << 16 | p2 << 32 | p3 << 48;
                }
                row[(x >> 2) * 16 + morton[x & 3]] = q;
            }
        }
        memcpy(job->tex + ty * 2 * 64 * 16, out, sizeof out_all[0]);
    }
}

typedef struct { const u32 *cur; int row_words; u32 t16; u64 *hash; int *changed; } SmoothHash;

/* the hashes of the rows of tiles band, band + bands...: changed when not the one kept */
static void smooth_hash_band(void *arg, int band, int bands) {
    const SmoothHash *j = arg;
    for (int ty = band; ty < 24; ty += bands) {
        const u32 *w = j->cur + ty * j->row_words;
        u32 h1 = 0x9E3779B9u ^ j->t16, h2 = 0;
        for (int i = 0; i < j->row_words; i += 4) {
            h1 = (h1 ^ w[i]) * 0x01000193u + w[i + 1];
            h2 = (h2 + w[i + 2]) * 0x2C1B3C6Du ^ w[i + 3];
        }
        u64 h = (u64)h1 << 32 | h2;
        j->changed[ty] = h != j->hash[ty];
        j->hash[ty] = h;
    }
}

/* smooth_tex[b] from the engine's layer texture, redone by rows of tiles: a row of 8 lines whose layer differs from
 * the one smooth_tex[b] was made from (a hash of each row, smooth_hash[b]), and the rows above and below it (Scale2x
 * reads one line beyond), shared out by smooth_band. 0 when nothing changed */
static int smooth_make(const C3D_Tex *L, int b) {
    const int t16 = L->fmt == GPU_RGBA5551, row_words = 32 * 64 * (t16 ? 2 : 4) / 4;
    const u32 *cur = L->data;
    u64 t_start = svcGetSystemTick();
    int changed[24], any = 0;
    SmoothHash sh = {cur, row_words, (u32)t16, smooth_hash[b], changed};
    gfx_parallel(smooth_hash_band, &sh); /* the hashes too are shared out */
    for (int ty = 0; ty < 24; ty++) any |= changed[ty];
    smooth_frames++;
    if (!any) return 0;
    SmoothJob job = {cur, t16, 0, {0}, smooth_tex[b].data};
    for (int ty = 0; ty < 24; ty++)
        if (changed[ty] || (ty && changed[ty - 1]) || (ty < 23 && changed[ty + 1])) job.rows[job.n++] = ty;
    smooth_rows += (u32)job.n;
    gfx_parallel(smooth_band, &job); /* the render thread and the helper threads, a row each in turn */
    smooth_us += (u32)((svcGetSystemTick() - t_start) / (SYSCLOCK_ARM11 / 1000000));
    return 1;
}

static void tex_alias(C3D_Tex *t, void *data) {
    memset(t, 0, sizeof *t);
    t->data = data;
    t->fmt = GPU_RGBA8;
    t->size = 256 * 256 * 4;
    t->width = 256;
    t->height = 256;
    t->param = GPU_TEXTURE_MODE(GPU_TEX_2D) | GPU_TEXTURE_MAG_FILTER(GPU_NEAREST) | GPU_TEXTURE_MIN_FILTER(GPU_NEAREST) |
               GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_EDGE) | GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_EDGE);
}

/* a texture of the 3D target's layout: TW columns */
static void tex_wide(C3D_Tex *t) {
    t->width = (u16)TW;
    t->size = (u32)TW * 256 * 4;
}

/* a strip over the pixels x0..x1, y0..y1 (rows from the top) of a tw x th target that is not tilted (as edge_quad),
 * the texture's u0..u1 from left to right, v0..v1 from top to bottom */
static void quad_on(GVtx *q, float tw, float th, float x0, float x1, float y0, float y1, float u0, float u1, float v0, float v1) {
    static const float corner[4][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
    for (int i = 0; i < 4; i++) {
        float x = corner[i][0] ? x1 : x0, y = corner[i][1] ? y1 : y0;
        q[i] = (GVtx){x * 2 / tw - 1, 1 - y * 2 / th, -0.5f, 1, 1, 1, 1, 1, corner[i][0] ? u1 : u0, corner[i][1] ? v1 : v0};
    }
}

/* the same over the pixels x0..x0+w, y0..y0+h of screen s (400 or 320 x 240, tilted) */
static void quad_screen(GVtx *q, int s, float x0, float w, float y0, float h, float u0, float u1, float v0, float v1) {
    static const int screen_w[2] = {400, 320};
    C3D_Mtx proj;
    Mtx_OrthoTilt(&proj, 0.0f, (float)screen_w[s], 240.0f, 0.0f, 1.0f, -1.0f, true);
    static const float corner[4][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
    for (int i = 0; i < 4; i++) {
        C3D_FVec p = Mtx_MultiplyFVec4(&proj, FVec4_New(x0 + corner[i][0] * w, y0 + corner[i][1] * h, 0.5f, 1.0f));
        q[i] = (GVtx){p.x, p.y, p.z, p.w, 1, 1, 1, 1, corner[i][0] ? u1 : u0, corner[i][1] ? v1 : v0};
    }
}

/* --profile (gfx.c): nds_smooth_2d's cost since the last line */
void pica_smooth_report(void) {
    if (!smooth_frames) return;
    nds_log("profile: bottom screen smoothed in %u us a frame, %u rows of tiles redone in %u frames", (unsigned)(smooth_us / smooth_frames),
            (unsigned)smooth_rows, (unsigned)smooth_frames);
    smooth_us = smooth_rows = smooth_frames = 0;
}

int pica_compose_init(void) {
    if (compose_ready >= 0) return compose_ready;
    compose_ready = 0;
    if (ready != 1) return 0;
    static const int screen_w[2] = {400, 320};
    const u32 out = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
    quad = linearAlloc(QUADS * sizeof(GVtx));
    if (!quad) return 0;
    memset(quad, 0, QUADS * sizeof(GVtx));
    extern int os_screen_scale;
    const int scale = os_screen_scale, dw = scale ? 320 : W, dh = scale ? 240 : H;
    int cw[2] = {W, W}, ox[2] = {0, 0}, aw[2] = {W, W}; /* coarse target width, the DS picture's column, columns used */
    if (scale >= 2) {
        fine = 1;
        if (wide_geo) cw[0] = 512, ox[0] = OX, aw[0] = AW;
        for (int s = 0; s < 2 && fine; s++) {
            fine_target[s] = C3D_RenderTargetCreate(2 * cw[s], 2 * H, GPU_RB_RGBA8, -1);
            coarse_target[s] = C3D_RenderTargetCreate(cw[s], H, GPU_RB_RGBA8, -1);
            if (!fine_target[s] || !coarse_target[s]) fine = 0;
        }
        if (!fine) {
            for (int s = 0; s < 2; s++) {
                if (fine_target[s]) C3D_RenderTargetDelete(fine_target[s]), fine_target[s] = 0;
                if (coarse_target[s]) C3D_RenderTargetDelete(coarse_target[s]), coarse_target[s] = 0;
            }
            nds_log("3DS screens: no memory for the fine targets, the nearest pixel");
        }
        for (int s = 0; s < 2 && fine; s++) { /* read as textures: rows 192..255 (fine: 384..511) are never sampled */
            tex_alias(&coarse_tex[s], coarse_target[s]->frameBuf.colorBuf);
            coarse_tex[s].width = (u16)cw[s];
            coarse_tex[s].size = (u32)cw[s] * 256 * 4;
            tex_alias(&fine_tex[s], fine_target[s]->frameBuf.colorBuf);
            fine_tex[s].width = (u16)(2 * cw[s]);
            fine_tex[s].height = 512;
            fine_tex[s].size = (u32)(2 * cw[s]) * 512 * 4;
            fine_tex[s].param = GPU_TEXTURE_MODE(GPU_TEX_2D) | GPU_TEXTURE_MAG_FILTER(GPU_LINEAR) |
                                GPU_TEXTURE_MIN_FILTER(GPU_LINEAR) | GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_EDGE) |
                                GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_EDGE);
        }
        wide_top = fine && wide_geo;
    }
    if (scale) nds_log("3DS screens: the picture 1.25 times as large, %s", fine ? "sharp" : "the nearest pixel");
    if (nds_smooth_2d == 1 && fine) {
        for (int b = 0; b < 2; b++) {
            memset(smooth_hash[b], 0xA5, sizeof smooth_hash[b]); /* no row matches: all made the first time */
            void *mem = linearAlloc(512 * 512 * 2);
            if (mem) memset(mem, 0, 512 * 512 * 2);
            tex_alias(&smooth_tex[b], mem);
            smooth_tex[b].fmt = GPU_RGBA5551;
            smooth_tex[b].width = 512;
            smooth_tex[b].height = 512;
            smooth_tex[b].size = 512 * 512 * 2;
            smooth_tex[b].param = GPU_TEXTURE_MODE(GPU_TEX_2D) | GPU_TEXTURE_MAG_FILTER(GPU_LINEAR) | GPU_TEXTURE_MIN_FILTER(GPU_LINEAR) |
                                  GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_EDGE) | GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_EDGE);
        }
        smooth_on = smooth_tex[0].data && smooth_tex[1].data;
        for (int x = 0; x < 512; x++) smooth_col[x] = (u16)((x >> 3) * 64 + morton[x & 7]);
        nds_log(smooth_on ? "3DS screens: the bottom screen's 2D smoothed (nds_smooth_2d)" : "3DS screens: no memory for nds_smooth_2d");
    }
    if (native && !fine) { /* the 3D at the screens' size is composed with the fine targets only: the CPU composes */
        nds_log("3DS screens: the 3D at the screens' size needs the fine targets, no composition by the GPU");
        return 0;
    }
    if (wide_geo && !wide_top) nds_log("3DS screens: the wide 3D needs the fine targets, its middle is shown");
    /* texture rows 0..191 from the top: v = 1 - row / 256 (a fine target: rows 0..383 of 512, the same v); the 3D's
     * DS columns OX..OX+255 of TW */
    const float vb = 1.0f - H / 256.0f, u3a = (float)OX / TW, u3b = (float)(OX + W) / TW;
    for (int s = 0; s < 2; s++) {
        float x0 = (float)((screen_w[s] - dw) / 2), y0 = (float)((240 - dh) / 2);
        if (fine) {
            quad_on(&quad[Q_LAYER + s * 4], cw[s], H, ox[s], ox[s] + W, 0, H, 0, 1, 1, vb);
            quad_on(&quad[Q_3D + s * 4], cw[s], H, ox[s], ox[s] + W, 0, H, u3a, u3b, 1, vb);
            quad_on(&quad[Q_FULL + s * 4], cw[s], H, 0, aw[s], 0, H, 0, 1, 1, vb);
            quad_on(&quad[Q_COPY + s * 4], 2 * cw[s], 2 * H, 0, 2 * aw[s], 0, 2 * H, 0, (float)aw[s] / cw[s], 1, vb);
            quad_screen(&quad[Q_SCREEN + s * 4], s, x0, dw, y0, dh, (float)ox[s] / cw[s], (float)(ox[s] + W) / cw[s], 1, vb);
        } else {
            quad_screen(&quad[Q_SCREEN + s * 4], s, x0, dw, y0, dh, 0, 1, 1, vb);
            quad_screen(&quad[Q_SCREEN3D + s * 4], s, x0, dw, y0, dh, u3a, u3b, 1, vb);
        }
    }
    if (wide_top) {
        quad_on(&quad[Q_WIDE3D], cw[0], H, 0, AW, 0, H, 0, (float)AW / TW, 1, vb);
        quad_on(&quad[Q_SIDE], cw[0], H, 0, OX, 0, H, 0.5f / 8, 0.5f / 8, 1, vb);
        quad_on(&quad[Q_SIDE + 4], cw[0], H, OX + W, AW, 0, H, 1.5f / 8, 1.5f / 8, 1, vb);
        for (int b = 0; b < 2 && wide_top; b++) {
            void *mem = linearAlloc(8 * 256 * 4);
            if (!mem) {
                wide_top = 0;
                nds_log("3DS screens: no memory for the wide sides, the middle is shown");
                break;
            }
            memset(mem, 0, 8 * 256 * 4);
            tex_alias(&side_tex[b], mem);
            side_tex[b].width = 8;
            side_tex[b].size = 8 * 256 * 4;
        }
        quad_screen(&quad[Q_WIDESCREEN], 0, 0, 400, 0, 240, 0, (float)AW / cw[0], 1, vb);
    }
    if (native) { /* the 3D target's rows 0..TH-1: v = 1 - row / 256 */
        const float nb = 1.0f - (float)TH / 256;
        for (int s = 0; s < 2; s++)
            quad_screen(&quad[Q_NAT3D + s * 4], s, (float)((screen_w[s] - dw) / 2), dw, 0, dh, (float)OP / TW, (float)(OP + WP) / TW, 1, nb);
        if (wide_top) quad_screen(&quad[Q_NATWIDE3D], 0, 0, 400, 0, 240, 0, (float)AP / TW, 1, nb);
    }
    for (int s = 0; s < 2; s++) {
        screen_target[s] = C3D_RenderTargetCreate(240, screen_w[s], GPU_RB_RGBA8, -1);
        if (!screen_target[s]) return 0;
        C3D_RenderTargetSetOutput(screen_target[s], s ? GFX_BOTTOM : GFX_TOP, GFX_LEFT, out);
        for (int b = 0; b < 2; b++) {
            void *mem = linearAlloc(LAYER_BYTES);
            if (!mem) return 0;
            memset(mem, 0, LAYER_BYTES);
            tex_alias(&layer_tex[b][s], mem);
        }
    }
    GSPGPU_FlushDataCache(quad, QUADS * sizeof(GVtx));
    BufInfo_Init(&quad_buf);
    BufInfo_Add(&quad_buf, quad, sizeof(GVtx), 3, 0x210);
    tex_alias(&tex3d, target->frameBuf.colorBuf); /* the 3D target: rows 192..255 are never sampled */
    tex_wide(&tex3d);
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    compose_ready = 1;
    return 1;
}

unsigned int *pica_layer(int engine) { return layer_tex[layer_buf][engine & 1].data; }

/* nds_wide: the sides' texture for the next frame (8 wide, tiled), 0 when the top screen is not composed wide */
unsigned int *pica_side(void) { return wide_top ? side_tex[layer_buf].data : 0; }

static unsigned layer_flush[2] = {LAYER_BYTES, LAYER_BYTES}; /* the bytes of each engine's texture the CPU writes */

/* nds_layer16: engine B's textures become RGBA 5551; only its rows 0..191 are written (and flushed) */
int pica_layer16(void) {
    if (compose_ready != 1) return 0;
    for (int b = 0; b < 2; b++) {
        layer_tex[b][1].fmt = GPU_RGBA5551;
        layer_tex[b][1].size = 256 * 256 * 2;
    }
    layer_flush[1] = W * H * 2;
    return 1;
}

void pica_release(void) {
    pica_stage = 0;
    LightLock_Unlock(&gpu_lock);
}

static void pass(int first, C3D_Tex *t, u32 constant, int blend, GPU_TESTFUNC test) {
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    if (t) {
        C3D_TexBind(0, t);
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
    } else {
        C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, 0, 0);
        C3D_TexEnvColor(env, constant);
    }
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    C3D_AlphaTest(test != GPU_ALWAYS, test, 0);
    if (blend == 2) /* premultiplied colours (pass_premul) */
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ZERO);
    else if (blend)
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ZERO);
    else
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, 4);
}

/* nds_3ds_scale 3: a copy with rgb * alpha, so that the linear filtering of the screen pass blends the 2D's weights
 * and not the colour of a pixel behind the 3D into its neighbours */
static void pass_premul(int first, C3D_Tex *t) {
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexBind(0, t);
    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_TEXTURE0, 0);
    C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
    C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, 0, 0);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, first, 4);
}

void pica_present(const PicaScreen *engines, int top_engine) {
    LightLock_Lock(&gpu_lock);
    pica_stage = 4;
    if (edge_pending) edge_pass(); /* the 3D frame of this picture (pica_release) */
    for (int e = 0; e < 2; e++) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)layer_tex[layer_buf][e].data, layer_flush[e]); /* not through GSP: much faster */
    if (wide_top) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)side_tex[layer_buf].data, 8 * 256 * 4);
    C3D_FrameBegin(0);
    C3D_BindProgram(&prog);
    C3D_SetAttrInfo(&attr);
    C3D_SetBufInfo(&quad_buf);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0); /* the 3D frame clips to its viewport */
    for (int s = 0; s < 2; s++) {
        int e = s ? !top_engine : top_engine;
        const PicaScreen *p = &engines[e];
        C3D_Tex *layer = &layer_tex[layer_buf][e];
        const int wide = !s && wide_top && p->wide && p->with3d && frame_full;
        if (s == 1 && smooth_on && !p->with3d) { /* nds_smooth_2d: the Scale2x picture filtered down to the screen */
            if (smooth_make(layer, layer_buf)) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)smooth_tex[layer_buf].data, 512 * 2 * H * 2);
            C3D_RenderTargetClear(screen_target[s], C3D_CLEAR_ALL, 0x000000FF, 0);
            C3D_FrameDrawOn(screen_target[s]);
            pass(Q_SCREEN + 4, &smooth_tex[layer_buf], 0, 0, GPU_ALWAYS);
            if ((p->bright_mode == 1 || p->bright_mode == 2) && p->bright) {
                u32 a = p->bright >= 16 ? 255 : (u32)p->bright * 16;
                pass(Q_SCREEN + 4, 0, a << 24 | (p->bright_mode == 1 ? 0xFFFFFF : 0), 1, GPU_ALWAYS);
            }
            continue;
        }
        C3D_RenderTarget *dst = fine ? coarse_target[s] : screen_target[s];
        const int ql = (fine ? Q_LAYER : Q_SCREEN) + s * 4, q3 = (fine ? Q_3D : Q_SCREEN3D) + s * 4, qc = (fine ? Q_FULL : Q_SCREEN) + s * 4;
        C3D_RenderTargetClear(dst, C3D_CLEAR_ALL, 0x000000FF, 0);
        C3D_FrameDrawOn(dst);
        if (native && p->with3d) {
            /* nds_3ds_scale 3: the 2D layer alone (its weights kept) at twice the size, then on the screen the 2D
             * behind the 3D, the 3D pixel for pixel, the 2D over it (premultiplied), MASTER_BRIGHT */
            const int qs = wide ? Q_WIDESCREEN : Q_SCREEN + s * 4;
            if (wide) {
                pass(Q_SIDE, &side_tex[layer_buf], 0, 0, GPU_ALWAYS);
                pass(Q_SIDE + 4, &side_tex[layer_buf], 0, 0, GPU_ALWAYS);
            }
            pass(ql, layer, 0, 0, GPU_ALWAYS);
            C3D_FrameDrawOn(fine_target[s]);
            pass(Q_COPY + s * 4, &coarse_tex[s], 0, 0, GPU_ALWAYS);
            C3D_RenderTargetClear(screen_target[s], C3D_CLEAR_ALL, 0x000000FF, 0);
            C3D_FrameDrawOn(screen_target[s]);
            pass(qs, &fine_tex[s], 0, 0, GPU_EQUAL);
            pass(wide ? Q_NATWIDE3D : Q_NAT3D + s * 4, &tex3d, 0, 1, GPU_ALWAYS);
            C3D_FrameDrawOn(fine_target[s]);
            pass_premul(Q_COPY + s * 4, &coarse_tex[s]);
            C3D_FrameDrawOn(screen_target[s]);
            pass(qs, &fine_tex[s], 0, 2, GPU_GREATER);
            if ((p->bright_mode == 1 || p->bright_mode == 2) && p->bright) {
                u32 a = p->bright >= 16 ? 255 : (u32)p->bright * 16;
                pass(qs, 0, a << 24 | (p->bright_mode == 1 ? 0xFFFFFF : 0), 1, GPU_ALWAYS);
            }
            continue;
        }
        if (p->with3d) {
            if (wide) { /* beside the DS picture: its edges, the same passes */
                pass(Q_SIDE, &side_tex[layer_buf], 0, 0, GPU_EQUAL);
                pass(Q_SIDE + 4, &side_tex[layer_buf], 0, 0, GPU_EQUAL);
            }
            pass(ql, layer, 0, 0, GPU_EQUAL);
            pass(wide ? Q_WIDE3D : q3, &tex3d, 0, 1, GPU_ALWAYS);
        }
        pass(ql, layer, 0, 1, GPU_GREATER);
        if (wide) {
            pass(Q_SIDE, &side_tex[layer_buf], 0, 1, GPU_GREATER);
            pass(Q_SIDE + 4, &side_tex[layer_buf], 0, 1, GPU_GREATER);
        }
        if ((p->bright_mode == 1 || p->bright_mode == 2) && p->bright) {
            u32 a = p->bright >= 16 ? 255 : (u32)p->bright * 16;
            pass(qc, 0, a << 24 | (p->bright_mode == 1 ? 0xFFFFFF : 0), 1, GPU_ALWAYS);
        }
        if (fine) { /* the composed picture at twice the size, then filtered down to the screen */
            C3D_FrameDrawOn(fine_target[s]);
            pass(Q_COPY + s * 4, &coarse_tex[s], 0, 0, GPU_ALWAYS);
            C3D_RenderTargetClear(screen_target[s], C3D_CLEAR_ALL, 0x000000FF, 0);
            C3D_FrameDrawOn(screen_target[s]);
            pass(wide ? Q_WIDESCREEN : Q_SCREEN + s * 4, &fine_tex[s], 0, 0, GPU_ALWAYS);
        }
    }
    C3D_FrameEnd(0);
    layer_buf ^= 1;
    pica_shown++;
    pica_stage = 0;
    LightLock_Unlock(&gpu_lock);
}
#else
typedef int gx3d_pica_unused; /* the PC builds: nothing */
#endif
