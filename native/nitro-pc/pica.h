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
} PicaPoly;

typedef struct {
    unsigned int clear;            /* RGBA 8 bits, R in the low byte */
    float clear_depth;         /* 0 (near) .. 1 (far) */
    int wmode;                 /* depth from w instead of z/w (SWAP_BUFFERS bit 1) */
    int blend;                 /* DISP3DCNT bit 3 */
    int alpha_ref;             /* fragments with alpha <= alpha_ref (0..255) are dropped */
    int vx, vy, vw, vh;        /* viewport, y from the bottom of the 256x192 screen */
} PicaFrame;

int pica_init(void);           /* 1 if the GPU path is ready (once; later calls return the first answer) */
void pica_begin(const PicaFrame *f);
void pica_poly(const PicaPoly *p);
void pica_submit(void);        /* starts the drawing on the GPU */
void pica_finish(unsigned int *out); /* waits for it; out: 256x192 RGBA 8 bits, R in the low byte, top row first */
void pica_tex_flush(void);     /* the decoded textures changed: forget the GPU copies */
