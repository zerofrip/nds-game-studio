/* The 3D lists of gx3d.c drawn by the 3DS GPU (gx3d_pica.c). Only C types: gx3d_pica.c includes libctru, whose
 * u32 (uint32_t, unsigned long with devkitARM) is not the one of nitro.h. */
#pragma once


/* a vertex in the DS clip space (x, y, z in -w..w), colour and alpha 0..1, texture coordinates in texels */
typedef struct { float x, y, z, w, r, g, b, a, s, t; } PicaVtx;

typedef struct {
    const PicaVtx *v;
    int n;                     /* 3 to 10, a convex fan */
    const unsigned int *texels;    /* RGBA 8 bits, R in the low byte (gx3d.c tex_decoded); 0 = no texture */
    unsigned short tex_w, tex_h;
    unsigned char wrap_s, wrap_t;    /* 0 clamp, 1 repeat, 2 mirrored repeat */
    unsigned char decal;             /* polygon mode 1: the texture over the vertex colour, by its alpha */
    unsigned char alpha_tex;         /* A3I5 / A5I3: the texture alpha is kept in decal mode */
    unsigned char depth_write, depth_equal;
    unsigned char id;                /* polygon ID (attr bits 24..29), kept for the edge marking */
    unsigned char keep_id;           /* nds_edge_opaque: a translucent polygon leaves the polygon ID under it */
    unsigned char tid;               /* nds_trans_id: 0x40 | ID, a translucent polygon (alpha < 31); 0x80 an opaque one; 0 neither test nor mark */
} PicaPoly;

typedef struct {
    unsigned int clear;            /* RGBA 8 bits, R in the low byte */
    float clear_depth;         /* 0 (near) .. 1 (far) */
    int wmode;                 /* depth from w instead of z/w (SWAP_BUFFERS bit 1) */
    float wnear;               /* nds_wdepth with wmode: the frame's smallest w (> 0), depth 1 - wnear / w; 0: w / 4096 */
    int blend;                 /* DISP3DCNT bit 3 */
    int alpha_ref;             /* fragments with alpha <= alpha_ref (0..255) are dropped */
    int vx, vy, vw, vh;        /* viewport, y from the bottom of the 256x192 screen */
    int edge;                  /* nds_gpu_edge with DISP3DCNT bit 5: the edge marking is drawn */
    int clear_id;              /* polygon ID of the clear (CLEAR_COLOR bits 24..29) */
    unsigned int edge_color[8]; /* RGB 8 bits, R in the low byte, by polygon ID / 8 */
    int edge_aa;               /* nds_edge_aa with DISP3DCNT bit 4: an edge pixel is blended with the pixel behind it */
    int trans_id;              /* nds_trans_id (without the edge marking): the translucent polygon IDs go to the stencil */
} PicaFrame;

int pica_init(void);           /* 1 if the GPU path is ready (once; later calls return the first answer) */
void pica_begin(const PicaFrame *f);
void pica_poly(const PicaPoly *p);
void pica_submit(void);        /* starts the drawing on the GPU */
void pica_finish(unsigned int *out); /* waits for it; out: 256x192 RGBA 8 bits, R in the low byte, top row first */
void pica_tex_flush(void);     /* the decoded textures changed: forget the GPU copies */
void pica_edge_init(unsigned mode); /* nds_gpu_edge: the buffers of the edge marking (once, right after pica_init); 2: drawn by the GPU */

/* nds_gpu_compose (gfx.c): the 2D of both engines and the 3D picture are put together by the GPU, straight into the
 * 3DS framebuffers (no read-back of the 3D, no CPU composition, no CPU copy to the screens) */
typedef struct {
    int with3d;                /* the engine shows the 3D (its 2D layer has pixels behind and over it) */
    int bright_mode, bright;   /* MASTER_BRIGHT: 1 brighter, 2 darker, by bright/16 */
    int wide;                  /* nds_wide: the 3D may fill the wide top screen (no capture, no BG behind the 3D) */
} PicaScreen;

extern int pica_want_wide;     /* nds_wide, set before pica_init */
int pica_wide(void);           /* 1: the 3D is drawn 320 DS pixels wide, gx3d.c narrows x by 256/320 */
int pica_compose_init(void);   /* 1 if the composition can be used (once; later calls return the first answer) */
int pica_layer16(void);          /* nds_layer16: engine 1 in an RGBA 5551 texture (gfx.c layer_row16); 0 if not composing */
unsigned int *pica_side(void);  /* nds_wide: the wide top screen's sides for the next frame, 0 if not composed wide */
unsigned int *pica_layer(int engine); /* the tiled 256x256 RGBA texture of engine 0 (main) or 1 (sub) for the next frame */
void pica_release(void);       /* the 3D is submitted and stays on the GPU: no read-back */
void pica_present(const PicaScreen *engines, int top_engine); /* both screens (engines[0] main, [1] sub), shown */
