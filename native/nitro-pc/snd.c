/* Son : le travail du firmware ARM7 (sequenceur SSEQ, banques SBNK, ondes SWAV, flux PCM) et le mixeur. */
#include "nitro.h"

#define RATE 32768
#define CHANNELS 16
#define PLAYERS 16
#define TRACKS 32
#define UPDATE_SAMPLES 171 /* le firmware met son sequenceur a jour toutes les 5,2 ms */

volatile u32 *snd_shared(void);

static volatile long lock_word;
static void lock(void) { while (__sync_lock_test_and_set(&lock_word, 1)) os_yield(); }
static void unlock(void) { __sync_lock_release(&lock_word); }

/* ------------------------------------------------------------------ tables */
static float cb_table[1024];     /* attenuation en 1/10 dB -> gain */
static float pitch_table[768];   /* demi-ton / 64 -> rapport */
static s16 vel_table[128];       /* volume 0..127 -> 1/10 dB */

static double ln(double x) {
#if defined(__i386__) || defined(_WIN32) /* sans libm sous Windows */
    double r;
    __asm__("fldln2\n fxch\n fyl2x" : "=t"(r) : "0"(x) : "st(1)");
    return r;
#else
    return __builtin_log(x);
#endif
}

/* nds_snd_db (Pokemon HeartGold, Black 2, SM64DS): one step of the attenuation table is 0.1 dB, as in the firmware's
 * volumes. Without it a step was 0.01 dB, so every volume difference was a tenth of what it should be: an echo track
 * at -18 dB played at -1.8 dB, released notes faded ten times too slowly and quiet sounds came out loud */
extern const u32 nds_snd_db;
/* nds_snd_pitch (Pokemon HeartGold, Black 2, SM64DS): pitch as the firmware makes it. A bend of 127 is the bend range
 * (not twice it); the modulation is a sine of depth * range / 2 in 1/64 semitones (pitch), of 60/16384 dB per unit
 * (volume) or 1/256 per unit (pan), one turn every 512 / speed updates, and it starts with each note after its delay;
 * a sweep (0xE3) and a portamento (0xC9/0xCE/0xCF) slide from their offset to the note over its length (or over
 * time^2 * offset / 2048 updates); a square wave takes one of its 8 steps per timer overflow (it was 8 times too high) */
extern const u32 nds_snd_pitch;
/* nds_snd_prio (same games): channels as the firmware gives them. A note's priority is its player's plus its track's
 * (64 unless 0xC6 says otherwise); a released note drops to priority 1, so any new note may take its channel, and it
 * stops once its whole volume (not only its envelope) is down to -72.3 dB; square waves only go on channels 8-13 and
 * noise on 14-15 */
extern const u32 nds_snd_prio;
/* nds_snd_cmds (same games): the rest of the firmware's commands and defaults. A track waits for its notes unless 0xC7
 * says otherwise, and a note of length 0 then holds the track until it has finished (a cry is one such note before the
 * end of its sequence: it was cut at once); the game's track pitch, pan, volume, priority and transpose (cries, footsteps)
 * are kept apart from the sequence's own; the game's sequence variables reach the sequences; a weak channel lock still
 * lets a track the game gave its own channels use them; square-wave and noise channels the game starts itself play;
 * the master volume applies */
extern const u32 nds_snd_cmds;
/* nds_snd_random (Super Mario 64 DS): 0xA0 gives the next command a random last argument between two values (the
 * sparkle of the title screen: its pitch, volume and rests); without it the command is skipped */
extern const u32 nds_snd_random;
/* nds_snd_close (Super Mario 64 DS): a track that ends (0xFF, or a command it cannot play) leaves its player's slot, as
 * in the firmware; without it the slot kept the number of a track that another player could then take, and stopping
 * the first player stopped that track too (the title music went silent when the game stopped a sound effect) */
extern const u32 nds_snd_close;

static void tables_init(void) {
    double step = nds_snd_db ? 1.0 / 1.0115794542 : 1.0 / 1.00115794542; /* nds_snd_db: 10^(-0.1/20) */
    double g = 1.0;
    for (int i = 0; i < 1024; i++) { cb_table[i] = (float)g; g *= step; }
    double p = 1.0, up = 1.00090293;   /* 2^(1/768) */
    for (int i = 0; i < 768; i++) { pitch_table[i] = (float)p; p *= up; }
    vel_table[0] = -723;
    for (int v = 1; v < 128; v++) {
        double db = 400.0 * ln(v / 127.0) / 2.302585093;
        vel_table[v] = (s16)(db < -723 ? -723 : db);
    }
}

static inline float gain(int level) {
    if (level >= 0) return 1.0f;
    if (level <= -1023) return 0;
    return cb_table[-level];
}

static float pitch_ratio(int fine) { /* fine : 1/64 de demi-ton */
    int oct = 0;
    while (fine < 0) { fine += 768; oct--; }
    while (fine >= 768) { fine -= 768; oct++; }
    float r = pitch_table[fine];
    while (oct > 0) { r *= 2; oct--; }
    while (oct < 0) { r *= 0.5f; oct++; }
    return r;
}

static const s16 ima_step[89] = {7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
static const s8 ima_index[8] = {-1,-1,-1,-1,2,4,6,8};

/* ------------------------------------------------------------------ canaux */
typedef struct {
    u8 active, kind; /* kind 0 onde, 1 carre, 2 bruit */
    u8 fmt, loop, locked, seq, player, track, note, velocity, prio, releasing, started;
    const u8 *data;
    u32 loop_start, loop_len, length; /* en octets */
    u32 pos_frac;                     /* position en octets (ou echantillons), fixe */
    u32 pos;                          /* echantillon */
    u32 nib;                          /* ADPCM : quartet suivant */
    s32 pred, index, loop_pred, loop_index, loop_saved, cur;
    u32 base_timer, timer;
    float step, gain_l, gain_r;
    s32 env;                          /* enveloppe, 0 = plein, -92544 = silence */
    u8 attack;
    u16 decay, release;
    s32 sustain;
    u8 phase;
    s32 ticks;                        /* duree restante de la note */
    int vol_raw, shift_raw, pan_raw;
    u32 noise;
    u32 duty;
    u16 lfo_cnt, lfo_wait;            /* nds_snd_pitch: modulation of this note (phase, delay) */
    s16 sw_pitch;                     /* nds_snd_pitch: sweep / portamento of this note */
    u8 sw_auto;
    s32 sw_len, sw_cnt;
    s32 f_vol, f_pitch, f_pan;        /* nds_snd_pitch: the track's values, kept from the note's release on */
    u8 f_mtype, f_mdepth, f_mrange, f_mspeed;
    u16 f_mdelay;
} Chan;
static Chan ch[CHANNELS];

static void chan_gain(Chan *c, float g, int pan) {
    if (pan < 0) pan = 0;
    if (pan > 127) pan = 127;
    c->gain_l = g * (127 - pan) / 127.0f;
    c->gain_r = g * pan / 127.0f;
}

static inline s32 chan_sample(Chan *c) {
    switch (c->kind) {
    case 1: { /* carre */
        u32 ph = (c->pos >> (nds_snd_pitch ? 16 : 13)) & 7; /* 8 pas ; nds_snd_pitch : un pas par debordement du minuteur */
        return ph <= c->duty ? 32767 : -32768;
    }
    case 2: { /* bruit */
        if (c->pos_frac >= 0x10000) {
            c->noise = (c->noise & 1) ? (c->noise >> 1) ^ 0x6000 : c->noise >> 1;
        }
        return (c->noise & 1) ? -32768 : 32767;
    }
    }
    return c->cur;
}

static void chan_advance_wave(Chan *c, u32 n) {
    while (n--) {
        switch (c->fmt) {
        case 0:
            c->pos++;
            if (c->pos >= c->length) {
                if (!c->loop) { c->active = 0; return; }
                c->pos = c->loop_start;
            }
            c->cur = (s8)c->data[c->pos] << 8;
            break;
        case 1:
            c->pos += 2;
            if (c->pos >= c->length) {
                if (!c->loop) { c->active = 0; return; }
                c->pos = c->loop_start;
            }
            c->cur = *(s16 *)(c->data + c->pos);
            break;
        default: {
            /* IMA ADPCM : 4 octets d'en-tete, puis deux quartets par octet */
            if (c->loop && !c->loop_saved && c->nib >= c->loop_start * 2) {
                c->loop_saved = 1;
                c->loop_pred = c->pred;
                c->loop_index = c->index;
            }
            if (c->nib >= c->length * 2) {
                if (!c->loop) { c->active = 0; return; }
                c->nib = c->loop_start * 2;
                c->pred = c->loop_pred;
                c->index = c->loop_index;
            }
            u32 v = (c->data[c->nib >> 1] >> ((c->nib & 1) * 4)) & 15;
            c->nib++;
            s32 st = ima_step[c->index];
            s32 diff = st >> 3;
            if (v & 1) diff += st >> 2;
            if (v & 2) diff += st >> 1;
            if (v & 4) diff += st;
            if (v & 8) { c->pred -= diff; if (c->pred < -32768) c->pred = -32768; }
            else { c->pred += diff; if (c->pred > 32767) c->pred = 32767; }
            c->index += ima_index[v & 7];
            if (c->index < 0) c->index = 0;
            if (c->index > 88) c->index = 88;
            c->cur = c->pred;
            break;
        }
        }
    }
}

static void chan_start_wave(Chan *c, const u8 *data, u32 fmt, u32 loop, u32 loop_start, u32 loop_len) {
    c->active = 1;
    c->kind = 0;
    c->data = data;
    c->fmt = (u8)fmt;
    c->loop = loop != 0 && loop != 2;
    c->loop_start = loop_start;
    c->loop_len = loop_len;
    c->length = loop_start + loop_len;
    c->pos = 0;
    c->pos_frac = 0;
    c->nib = 8;
    c->loop_saved = 0;
    if (fmt == 2) {
        c->pred = *(s16 *)data;
        c->index = data[2] & 127;
        if (c->index > 88) c->index = 88;
        c->cur = c->pred;
    } else if (fmt == 1) c->cur = *(s16 *)data;
    else c->cur = (s8)data[0] << 8;
}

/* ------------------------------------------------------------------ sequenceur */
typedef struct {
    u8 active, player, index, mute;
    const u8 *base, *pc, *call[3];
    const u8 *loop_pc[3];
    u8 loop_n[3], call_sp;
    u16 prog;
    s32 wait;
    u8 pan_raw;
    u8 vol, expr, prio, poly_mono, tie, bend_range, attack, decay, sustain, release;
    s8 pan_user, transpose, pitch_bend;
    s16 fader;
    u8 port_on, port_key, port_time;
    u8 mod_type, mod_speed, mod_depth, mod_range;
    u16 mod_delay;
    u16 mod_counter, mod_phase;
    s16 sweep;
    u16 alloc_mask;
    s32 cond;
    u8 prog_set;
    u8 prio_rel; /* nds_snd_prio: priority from 0xC6, added to the player's */
    u8 finish_wait, has_mask; /* nds_snd_cmds: waits for its notes to end; channels given by the game */
    s8 ext_pan;               /* nds_snd_cmds: the game's pan, pitch (1/64 semitone) */
    s16 ext_pitch;
    u8 rnd_buf[8], rnd_len;   /* nds_snd_random: the command with its drawn argument, played from here, then rnd_back */
    const u8 *rnd_back;
} Track;

typedef struct {
    u8 active, paused, prepared, prio;
    u8 tracks[16];
    const u8 *bank;
    u16 tempo, tempo_ratio, tempo_acc;
    s16 fader;
    u8 master_vol;
    u32 ticks;
} Player;

static Player players[PLAYERS];
static Track tracks[TRACKS];
static s16 global_var[16];

static s16 *var_ptr(Player *pl, u32 n, s16 *fallback) {
    volatile u32 *sh = snd_shared();
    if (!sh) return fallback;
    if (n >= 16) return (s16 *)((volatile u8 *)sh + 0x20 + 16 * 0x24) + (n - 16);
    int p = (int)(pl - players);
    return (s16 *)((volatile u8 *)sh + 0x20 + p * 0x24) + n;
}

static u32 varlen(const u8 **pc) {
    u32 v = 0;
    u8 b;
    do { b = *(*pc)++; v = (v << 7) | (b & 0x7F); } while (b & 0x80);
    return v;
}

static const u8 attack_low[19] = {0, 1, 5, 14, 26, 38, 51, 63, 73, 84, 92, 100, 109, 116, 123, 127, 132, 137, 143};

static u32 attack_rate(u32 v) { return v < 109 ? 255 - v : attack_low[127 - (v > 127 ? 127 : v)]; }
static u32 fall_rate(u32 v) {
    if (v == 127) return 0xFFFF;
    if (v == 126) return 0x3C00;
    if (v < 50) return v * 2 + 1;
    return 0x1E00 / (126 - v);
}

/* bank : banque en memoire DS ; ses archives d'ondes y sont rangees par adresse DS */
/* nds_snd_src_check (Pokemon Noir) : une archive ou une onde hors de la memoire principale (adresse non initialisee, 0xAAAA...)
 * n'est pas lue : la console lirait n'importe quoi sans planter, ici la lecture sort de la memoire DS */
extern const u32 nds_snd_src_check;
/* nds_snd_tick (Pokemon HeartGold, Black 2, SM64DS): the timing of the firmware's sequencer - a wait that reaches 0
 * lets the track go on in the same tick, and a note's length counts from the tick after it starts. Without it every
 * wait took one tick more */
extern const u32 nds_snd_tick;
/* nds_snd_alloc (Pokemon HeartGold, Black 2, SM64DS): the firmware reserves the tracks a sequence lists in its first
 * command (0xFE) when the sequence is prepared, so the game's per-track settings (allowed channels, mute) reach them
 * before they start, and 0x93 only gives a reserved track its start (nothing for a track not reserved). Without it the
 * tracks opened by 0x93 could use every channel: the music took the sound effects' channels, and its low-priority echo
 * tracks, which the console drops when the music's channels are full, played as loud copies of the melody */
extern const u32 nds_snd_alloc;
static int snd_bad(u32 a) { return nds_snd_src_check && (a < 0x02000000u || a >= 0x03000000u); }

static const u8 *arc_wave(const u8 *bank, u32 arc_slot, u32 wave) {
    u32 arc_addr = *(u32 *)(bank + 0x18 + arc_slot * 8);
    if (!arc_addr || snd_bad(arc_addr)) return 0;
    const u8 *arc = DS(arc_addr);
    if (wave >= *(u32 *)(arc + 0x38)) return 0;
    u32 v = *(u32 *)(arc + 0x3C + wave * 4);
    if (!v) return 0;
    if (v >= 0x02000000u && snd_bad(v)) return 0;
    return v < 0x02000000u ? arc + v : DS(v);
}

/* trouve l'instrument et son ton pour une note */
typedef struct { u32 kind, a, b; u8 note, attack, decay, sustain, release, pan; } Tone;

static int find_tone(const u8 *bank, u32 prog, u32 key, Tone *t) {
    if (!bank) return 0;
    if (prog >= *(u32 *)(bank + 0x38)) return 0;
    u32 entry = *(u32 *)(bank + 0x3C + prog * 4);
    u32 type = entry & 0xFF, off = entry >> 8;
    if (!type) return 0;
    const u8 *d = bank + off;
    if (type >= 16) {
        if (type == 16) {
            u32 lo = d[0], hi = d[1];
            if (key < lo || key > hi) return 0;
            d += 2 + (key - lo) * 12;
        } else {
            int i = 0;
            while (i < 8 && d[i] && key > d[i]) i++;
            if (i == 8 || !d[i]) return 0;
            d += 8 + i * 12;
        }
        type = *(u16 *)d;
        d += 2;
    }
    t->kind = type;
    t->a = *(u16 *)d;
    t->b = *(u16 *)(d + 2);
    t->note = d[4];
    t->attack = d[5];
    t->decay = d[6];
    t->sustain = d[7];
    t->release = d[8];
    t->pan = d[9];
    return 1;
}

static Chan *chan_alloc(Track *tr, int prio, u32 kind_mask) {
    u32 mask = tr->alloc_mask & kind_mask;
    Chan *best = 0;
    for (int i = CHANNELS - 1; i >= 0; i--) {
        if (!(mask & (1u << i)) || (ch[i].locked & 1) || ((ch[i].locked & 2) && !tr->has_mask)) continue;
        Chan *c = &ch[i];
        if (!c->active) return c;
        if (!best || c->prio < best->prio || (c->prio == best->prio && c->env < best->env)) best = c;
    }
    if (best && best->prio <= prio) return best;
    return 0;
}

/* nds_snd_pitch: sine over 128 steps, -127..127 */
static s32 sin_idx(u32 i) {
    static s8 tab[33];
    if (!tab[32]) {
        double x = 0;
        for (int k = 0; k <= 32; k++) { /* sine of k/128 of a turn, by its series */
            x = 3.14159265358979 * k / 64;
            double v = x - x * x * x / 6 + x * x * x * x * x / 120 - x * x * x * x * x * x * x / 5040 + x * x * x * x * x * x * x * x * x / 362880;
            tab[k] = (s8)(v * 127 + 0.5);
        }
    }
    i &= 127;
    if (i < 32) return tab[i];
    if (i < 64) return tab[64 - i];
    if (i < 96) return -tab[i - 64];
    return -tab[128 - i];
}

/* nds_snd_prio: the whole volume of a channel, in 0.1 dB (without modulation) */
static int chan_level(Chan *c) {
    Player *pl = &players[c->player];
    Track *tr = &tracks[c->track];
    if (nds_snd_pitch) return vel_table[c->velocity] + c->f_vol + tr->fader + pl->fader + c->env / 128;
    return vel_table[c->velocity] + vel_table[tr->vol] + vel_table[tr->expr] + vel_table[pl->master_vol] + tr->fader + pl->fader + c->env / 128;
}

static void chan_update_voice(Chan *c) {
    /* volume, panoramique et hauteur : recalcules a chaque pas */
    if (c->player >= PLAYERS) return;
    Player *pl = &players[c->player];
    Track *tr = &tracks[c->track];
    int level = vel_table[c->velocity] + vel_table[tr->vol] + vel_table[tr->expr] + vel_table[pl->master_vol] + tr->fader + pl->fader + c->env / 128;
    /* modulation */
    int mod = 0;
    if (tr->mod_depth && tr->mod_counter >= tr->mod_delay) {
        int ph = tr->mod_phase >> 8; /* 0..255 */
        int tri = ph < 64 ? ph : ph < 192 ? 128 - ph : ph - 256;
        mod = tri * tr->mod_depth * tr->mod_range / 64;
    }
    int pitch = tr->pitch_bend * tr->bend_range + (tr->mod_type == 0 ? mod : 0) + tr->sweep;
    int pan = (int)tr->pan_user + (tr->mod_type == 2 ? mod / 64 : 0) + c->pan_raw;
    if (nds_snd_pitch) {
        if (!c->releasing) { /* a released note keeps the track's volume, pitch, pan and modulation of its release */
            c->f_vol = vel_table[tr->vol] + vel_table[tr->expr] + vel_table[pl->master_vol];
            c->f_pitch = (tr->pitch_bend * (tr->bend_range << 6)) >> 7;
            c->f_pan = tr->pan_user;
            if (nds_snd_cmds) { c->f_pitch += tr->ext_pitch; c->f_pan += tr->ext_pan; }
            c->f_mtype = tr->mod_type; c->f_mdepth = tr->mod_depth; c->f_mrange = tr->mod_range;
            c->f_mspeed = tr->mod_speed; c->f_mdelay = tr->mod_delay;
        }
        level = vel_table[c->velocity] + c->f_vol + tr->fader + pl->fader + c->env / 128;
        pitch = c->f_pitch;
        if (c->sw_pitch && c->sw_cnt < c->sw_len) pitch += (s32)((s64)c->sw_pitch * (c->sw_len - c->sw_cnt) / c->sw_len);
        pan = c->f_pan + c->pan_raw;
        s32 lfo = 0;
        if (c->f_mdepth && c->lfo_wait >= c->f_mdelay) lfo = c->f_mrange * c->f_mdepth * sin_idx(c->lfo_cnt >> 8);
        if (c->f_mtype == 0) pitch += (lfo * 64) >> 14;
        else if (c->f_mtype == 1) { if (level > -32768) level += (lfo * 60) >> 14; }
        else if (c->f_mtype == 2) pan += (lfo * 64) >> 14;
    } else if (tr->mod_type == 1) level += mod / 64;
    float ratio = pitch_ratio(pitch);
    c->step = (float)(16756991.0 / (double)c->base_timer) * ratio / RATE;
    chan_gain(c, gain(level), pan);
}

/* nds_snd_pitch: the slide of a new note, from the sweep and portamento offset to 0 */
static void chan_sweep_start(Chan *c, Track *tr, int k, s32 length) {
    s32 sp = tr->sweep + (tr->port_on ? ((int)tr->port_key - k) * 64 : 0);
    c->sw_pitch = (s16)sp;
    if (!tr->port_time) {
        c->sw_len = length > 0 ? length : -1;
        c->sw_auto = 0;
    } else {
        s32 d = c->sw_pitch < 0 ? -c->sw_pitch : c->sw_pitch;
        c->sw_len = (tr->port_time * tr->port_time * d) >> 11;
        c->sw_auto = 1;
    }
    c->sw_cnt = 0;
}

static void note_on(Player *pl, Track *tr, u32 key, u32 vel, s32 length) {
    Tone t;
    int k = (int)key + tr->transpose;
    if (k < 0) k = 0;
    if (k > 127) k = 127;
    if (!find_tone(pl->bank, tr->prog, (u32)k, &t)) return;
    if (tr->tie) {
        for (int i = 0; i < CHANNELS; i++) {
            Chan *c = &ch[i];
            if (c->active && c->seq && c->player == tr->player && c->track == tr->index && !c->releasing) {
                c->velocity = (u8)vel;
                c->note = (u8)k;
                if (nds_snd_pitch) chan_sweep_start(c, tr, k, length);
                return;
            }
        }
    }
    int prio = tr->prio;
    u32 kind_mask = 0xFFFF;
    if (nds_snd_prio) {
        prio = pl->prio + tr->prio_rel;
        if (prio > 255) prio = 255;
        if (t.kind == 2) kind_mask = 0x3F00;
        else if (t.kind == 3) kind_mask = 0xC000;
    }
    Chan *c = chan_alloc(tr, prio, kind_mask);
    if (!c) return;
    int fine = (k - t.note) * 64;
    float r = pitch_ratio(fine);
    u32 timer;
    if (t.kind == 1) {
        const u8 *w = arc_wave(pl->bank, t.b, t.a);
        if (!w) return;
        u32 fmt = w[0], loop = w[1], tim = *(u16 *)(w + 4), ls = *(u16 *)(w + 6), ll = *(u32 *)(w + 8);
        chan_start_wave(c, w + 12, fmt, loop, ls * 4, ll * 4);
        timer = tim;
    } else if (t.kind == 2) { /* carre */
        c->active = 1; c->kind = 1; c->duty = t.a; c->pos = 0;
        timer = 8006;
        c->loop = 1;
    } else if (t.kind == 3) { /* bruit */
        c->active = 1; c->kind = 2; c->noise = 0x7FFF; c->pos = 0;
        timer = 8006;
        c->loop = 1;
    } else return;
    c->base_timer = (u32)(timer / r);
    if (c->base_timer < 1) c->base_timer = 1;
    c->seq = 1;
    c->player = (u8)(pl - players);
    c->track = tr->index;
    c->note = (u8)k;
    c->velocity = (u8)vel;
    c->prio = (u8)prio;
    c->pos_frac = 0;
    c->ticks = nds_snd_tick && length <= 0 ? -1 : length; /* nds_snd_tick: a length of 0 holds the note */
    c->releasing = 0;
    c->env = -92544;
    c->phase = 0;
    c->attack = (u8)attack_rate(tr->attack != 0xFF ? tr->attack : t.attack);
    c->decay = (u16)fall_rate(tr->decay != 0xFF ? tr->decay : t.decay);
    {
        int s = tr->sustain != 0xFF ? tr->sustain : t.sustain;
        c->sustain = (s32)vel_table[s] * 128;
    }
    c->release = (u16)fall_rate(tr->release != 0xFF ? tr->release : t.release);
    c->pan_raw = t.pan;
    if (nds_snd_pitch) { c->lfo_cnt = 0; c->lfo_wait = 0; chan_sweep_start(c, tr, k, length); }
    chan_update_voice(c);
}

static void track_stop(Track *tr) {
    tr->active = 0;
    for (int i = 0; i < CHANNELS; i++) {
        Chan *c = &ch[i];
        if (c->active && c->seq && c->player == tr->player && c->track == tr->index) {
            c->releasing = 1;
            if (nds_snd_prio) c->prio = 1;
        }
    }
}

/* nds_snd_close: the track gives up its slot in the player */
static void track_close(Player *pl, Track *tr) {
    track_stop(tr);
    if (!nds_snd_close) return;
    for (int t = 0; t < 16; t++)
        if (pl->tracks[t] == tr->index) pl->tracks[t] = 0xFF;
}

static void track_init(Track *tr, Player *pl, int index_in_player, const u8 *pc) {
    u8 idx = tr->index;
    nds_zero(tr, sizeof(*tr));
    tr->index = idx;
    tr->active = 1;
    tr->player = (u8)(pl - players);
    tr->pc = pc;
    tr->vol = 127;
    tr->expr = 127;
    tr->prio = pl->prio;
    tr->bend_range = 2;
    tr->pan_raw = 64;
    tr->attack = tr->decay = tr->sustain = tr->release = 0xFF;
    tr->mod_range = 1;
    tr->mod_speed = 16;
    tr->prio_rel = 64;
    tr->port_key = 60;
    if (nds_snd_cmds) tr->poly_mono = 1; /* the firmware's default: a note's length is the track's wait */
    tr->alloc_mask = 0xFFFF;
    (void)index_in_player;
}

static void track_tick(Player *pl, Track *tr) {
    if (tr->finish_wait) { /* nds_snd_cmds: a note of length 0 holds the track until it has ended */
        for (int i = 0; i < CHANNELS; i++)
            if (ch[i].active && ch[i].seq && ch[i].player == tr->player && ch[i].track == tr->index) return;
        tr->finish_wait = 0;
    }
    if (tr->wait > 0) {
        tr->wait--;
        if (!nds_snd_tick || tr->wait > 0) return;
    }
    int guard = 4096;
    while (tr->active && tr->wait <= 0 && !tr->finish_wait && guard-- > 0) {
        if (tr->rnd_back && tr->pc == tr->rnd_buf + tr->rnd_len) { tr->pc = tr->rnd_back; tr->rnd_back = 0; }
        const u8 *pc = tr->pc;
        u32 op = *pc++;
        int cond_ok = 1;
        if (op == 0xA2) { cond_ok = tr->cond; op = *pc++; }
        if (op < 0x80) {
            u32 vel = *pc++;
            s32 dur = varlen(&pc);
            tr->pc = pc;
            if (cond_ok && !tr->mute) note_on(pl, tr, op, vel, dur);
            if (cond_ok && nds_snd_pitch) { /* the next portamento starts from this note */
                int k = (int)op + tr->transpose;
                tr->port_key = (u8)(k < 0 ? 0 : k > 127 ? 127 : k);
            }
            if (tr->poly_mono) {
                tr->wait = dur;
                if (nds_snd_cmds && dur == 0) tr->finish_wait = 1;
            }
            continue;
        }
        s32 val16 = 0;
        switch (op) {
        case 0x80: tr->wait = varlen(&pc); tr->pc = pc; continue;
        case 0x81: {
            u32 v = varlen(&pc);
            if (cond_ok) tr->prog = (u16)v;
            break;
        }
        case 0x93: {
            u32 n = pc[0];
            u32 off = pc[1] | (pc[2] << 8) | (pc[3] << 16);
            pc += 4;
            if (cond_ok && n < 16 && nds_snd_alloc) {
                Track *o = pl->tracks[n] != 0xFF ? &tracks[pl->tracks[n]] : 0;
                if (o && o != tr && o->active && o->player == tr->player) {
                    for (int i = 0; i < CHANNELS; i++) {
                        Chan *c = &ch[i];
                        if (c->active && c->seq && c->player == o->player && c->track == o->index) {
                            c->releasing = 1;
                            if (nds_snd_prio) c->prio = 1;
                        }
                    }
                    o->base = tr->base;
                    o->pc = tr->base + off;
                }
            } else if (cond_ok && n < 16) {
                for (int i = 0; i < TRACKS; i++) {
                    if (!tracks[i].active) {
                        track_init(&tracks[i], pl, n, tr->base + off);
                        tracks[i].base = tr->base;
                        pl->tracks[n] = (u8)i;
                        break;
                    }
                }
            }
            break;
        }
        case 0x94: {
            u32 off = pc[0] | (pc[1] << 8) | (pc[2] << 16);
            pc += 3;
            if (cond_ok) pc = tr->base + off;
            break;
        }
        case 0x95: {
            u32 off = pc[0] | (pc[1] << 8) | (pc[2] << 16);
            pc += 3;
            if (cond_ok && tr->call_sp < 3) { tr->call[tr->call_sp++] = pc; pc = tr->base + off; }
            break;
        }
        case 0xC0: if (cond_ok) tr->pan_user = (s8)(pc[0] - 64); pc++; break;
        case 0xC1: if (cond_ok) tr->vol = pc[0] & 127; pc++; break;
        case 0xC2: if (cond_ok) pl->master_vol = pc[0] & 127; pc++; break;
        case 0xC3: if (cond_ok) tr->transpose = (s8)pc[0]; pc++; break;
        case 0xC4: if (cond_ok) tr->pitch_bend = (s8)pc[0]; pc++; break;
        case 0xC5: if (cond_ok) tr->bend_range = pc[0]; pc++; break;
        case 0xC6: if (cond_ok) { tr->prio = pc[0]; tr->prio_rel = pc[0]; } pc++; break;
        case 0xC7: if (cond_ok) tr->poly_mono = pc[0]; pc++; break;
        case 0xC8: if (cond_ok) tr->tie = pc[0]; pc++; break;
        case 0xC9: if (cond_ok) { tr->port_key = pc[0]; tr->port_on = 1; } pc++; break;
        case 0xCA: if (cond_ok) tr->mod_depth = pc[0]; pc++; break;
        case 0xCB: if (cond_ok) tr->mod_speed = pc[0]; pc++; break;
        case 0xCC: if (cond_ok) tr->mod_type = pc[0]; pc++; break;
        case 0xCD: if (cond_ok) tr->mod_range = pc[0]; pc++; break;
        case 0xCE: if (cond_ok) tr->port_on = pc[0]; pc++; break;
        case 0xCF: if (cond_ok) tr->port_time = pc[0]; pc++; break;
        case 0xD0: if (cond_ok) tr->attack = pc[0]; pc++; break;
        case 0xD1: if (cond_ok) tr->decay = pc[0]; pc++; break;
        case 0xD2: if (cond_ok) tr->sustain = pc[0]; pc++; break;
        case 0xD3: if (cond_ok) tr->release = pc[0]; pc++; break;
        case 0xD4:
            if (tr->call_sp < 3) {
                tr->loop_pc[tr->call_sp] = pc + 1;
                tr->loop_n[tr->call_sp] = pc[0];
                tr->call[tr->call_sp] = 0;
                tr->call_sp++;
            }
            pc++;
            break;
        case 0xD5: if (cond_ok) tr->expr = pc[0] & 127; pc++; break;
        case 0xD6: pc++; break;
        case 0xE0: val16 = *(s16 *)pc; pc += 2; if (cond_ok) tr->mod_delay = (u16)val16; break;
        case 0xE1: val16 = *(u16 *)pc; pc += 2; if (cond_ok) pl->tempo = (u16)val16; break;
        case 0xE3: val16 = *(s16 *)pc; pc += 2; if (cond_ok) tr->sweep = (s16)val16; break;
        case 0xFC:
            if (tr->call_sp) {
                int sp = tr->call_sp - 1;
                if (tr->loop_n[sp] == 0 || --tr->loop_n[sp]) pc = tr->loop_pc[sp];
                else tr->call_sp = (u8)sp;
            }
            break;
        case 0xFD:
            if (tr->call_sp) {
                const u8 *back = tr->call[tr->call_sp - 1];
                tr->call_sp--;
                if (back) pc = back;
            }
            break;
        case 0xFE: pc += 2; break;
        case 0xFF: track_close(pl, tr); tr->pc = pc; return;
        default:
            if (op >= 0xB0 && op <= 0xBD) {
                u32 n = *pc++;
                s16 v = *(s16 *)pc;
                pc += 2;
                static s16 dummy;
                s16 *var = var_ptr(pl, n, &dummy);
                if (cond_ok) {
                    switch (op) {
                    case 0xB0: *var = v; break;
                    case 0xB1: *var += v; break;
                    case 0xB2: *var -= v; break;
                    case 0xB3: *var *= v; break;
                    case 0xB4: if (v) *var /= v; break;
                    case 0xB5: *var = v >= 0 ? *var << v : *var >> -v; break;
                    case 0xB6: break;
                    case 0xB8: tr->cond = *var == v; break;
                    case 0xB9: tr->cond = *var >= v; break;
                    case 0xBA: tr->cond = *var > v; break;
                    case 0xBB: tr->cond = *var <= v; break;
                    case 0xBC: tr->cond = *var < v; break;
                    case 0xBD: tr->cond = *var != v; break;
                    }
                }
            } else if (op == 0xA0) {
                /* valeur aleatoire pour la commande suivante : on saute ses octets */
                u32 sub = *pc++;
                int known = sub <= 0x81 || (sub >= 0xB0 && sub <= 0xBD) || (sub >= 0xC0 && sub < 0xF0);
                if (nds_snd_random && cond_ok && known) {
                    static u32 seed = 0x6C078965u;
                    u8 *b = tr->rnd_buf;
                    int n = 0;
                    b[n++] = (u8)sub;
                    if (sub < 0x80 || (sub >= 0xB0 && sub <= 0xBD)) b[n++] = *pc++; /* velocity, variable */
                    s32 lo = (s16)(pc[0] | pc[1] << 8), hi = (s16)(pc[2] | pc[3] << 8);
                    pc += 4;
                    seed = seed * 1664525u + 1013904223u;
                    s32 v = hi > lo ? lo + (s32)(((u32)(hi - lo + 1) * (seed >> 16)) >> 16) : lo;
                    if (sub <= 0x81) { /* length, rest, program: a variable-length number */
                        u32 u = v < 0 ? 0 : (u32)v;
                        int k = 0;
                        while (k < 3 && (u >> (7 * (k + 1)))) k++;
                        for (; k > 0; k--) b[n++] = (u8)(0x80 | ((u >> (7 * k)) & 0x7F));
                        b[n++] = (u8)(u & 0x7F);
                    } else if (sub <= 0xBD || sub >= 0xE0) { b[n++] = (u8)v; b[n++] = (u8)(v >> 8); }
                    else b[n++] = (u8)v;
                    tr->rnd_len = (u8)n;
                    tr->rnd_back = pc;
                    tr->pc = b;
                    continue;
                }
                if (sub < 0x80) { pc += 1; pc += 4; }
                else if (sub >= 0xB0 && sub <= 0xBD) { pc += 1; pc += 4; }
                else if (sub >= 0xE0 && sub < 0xF0) pc += 4;
                else pc += 4;
            } else if (op == 0xA1) {
                u32 sub = *pc++;
                pc += sub >= 0xB0 && sub <= 0xBD ? 2 : 1;
            } else {
                /* commande inconnue : piste arretee plutot que du bruit */
                track_close(pl, tr);
                tr->pc = pc;
                return;
            }
            break;
        }
        tr->pc = pc;
    }
}

static void player_stop(Player *pl) {
    for (int i = 0; i < 16; i++) {
        if (pl->tracks[i] != 0xFF) { track_stop(&tracks[pl->tracks[i]]); pl->tracks[i] = 0xFF; }
    }
    pl->active = 0;
    pl->prepared = 0;
    volatile u32 *sh = snd_shared();
    if (sh) sh[1] &= ~(1u << (pl - players));
}

static void player_start(Player *pl, const u8 *base, u32 off, const u8 *bank) {
    player_stop(pl);
    pl->bank = bank;
    pl->tempo = 120;
    pl->tempo_ratio = 256;
    pl->tempo_acc = 240;
    pl->master_vol = 127;
    pl->active = 1;
    pl->paused = 1; /* attend START_PREPARED, ou demarre tout de suite */
    pl->prepared = 1;
    for (int i = 0; i < TRACKS; i++) {
        if (!tracks[i].active) {
            tracks[i].index = (u8)i;
            track_init(&tracks[i], pl, 0, base + off);
            tracks[i].base = base;
            pl->tracks[0] = (u8)i;
            break;
        }
    }
    if (nds_snd_cmds) /* the firmware starts a sequence with its own variables at -1 */
        for (u32 n = 0; n < 16; n++) { s16 *v = var_ptr(pl, n, 0); if (v) *v = -1; }
    /* only a sequence in main memory is read here (a bad address stopped the 3DS; Super Mario 64 DS's pause, taken for a
     * prepare, gave address 1) */
    if (nds_snd_alloc && HOST2DS(base) + off - 0x02000000u < 0x01000000u && base[off] == 0xFE) { /* reserved tracks: their start comes with 0x93 */
        u32 mask = base[off + 1] | (u32)base[off + 2] << 8;
        for (int t = 1; t < 16; t++) {
            if (!(mask & (1u << t))) continue;
            for (int i = 0; i < TRACKS; i++) {
                if (!tracks[i].active) {
                    tracks[i].index = (u8)i;
                    track_init(&tracks[i], pl, t, 0);
                    tracks[i].base = base;
                    pl->tracks[t] = (u8)i;
                    break;
                }
            }
        }
    }
    volatile u32 *sh = snd_shared();
    if (sh) sh[1] |= 1u << (pl - players);
}

static void seq_update(void) {
    for (int p = 0; p < PLAYERS; p++) {
        Player *pl = &players[p];
        if (!pl->active || pl->paused) continue;
        u32 add = (u32)pl->tempo * pl->tempo_ratio / 256;
        pl->tempo_acc += add;
        while (pl->tempo_acc >= 240) {
            pl->tempo_acc -= 240;
            if (nds_snd_tick) /* the lengths count down before the tracks play this tick (the notes started now keep theirs) */
                for (int i = 0; i < CHANNELS; i++) {
                    Chan *c = &ch[i];
                    if (c->active && c->seq && c->player == p && !c->releasing && c->ticks > 0) c->ticks--;
                }
            if (nds_snd_pitch) /* a sweep without portamento time slides over the note's length, one tick at a time */
                for (int i = 0; i < CHANNELS; i++) {
                    Chan *c = &ch[i];
                    if (c->active && c->seq && c->player == p && !c->sw_auto && c->sw_cnt < c->sw_len) c->sw_cnt++;
                }
            int any = 0;
            for (int t = 0; t < 16; t++) {
                if (pl->tracks[t] == 0xFF) continue;
                Track *tr = &tracks[pl->tracks[t]];
                if (!tr->active || !tr->pc) continue; /* nds_snd_alloc: a reserved track waits for its 0x93 */
                track_tick(pl, tr);
                if (tr->active) any = 1;
            }
            pl->ticks++;
            volatile u32 *sh = snd_shared();
            if (sh) *(u32 *)((volatile u8 *)sh + 0x20 + p * 0x24 + 0x20) = pl->ticks;
            if (!any) { player_stop(pl); break; }
            /* notes de duree limitee */
            for (int i = 0; i < CHANNELS; i++) {
                Chan *c = &ch[i];
                if (!c->active || !c->seq || c->player != p || c->releasing) continue;
                if (nds_snd_tick) {
                    if (c->ticks == 0) c->releasing = 1;
                } else if (c->ticks > 0 && --c->ticks == 0) c->releasing = 1;
                if (nds_snd_prio && c->releasing) c->prio = 1;
            }
        }
        /* modulation */
        for (int t = 0; t < 16; t++) {
            if (pl->tracks[t] == 0xFF) continue;
            Track *tr = &tracks[pl->tracks[t]];
            if (tr->mod_depth) {
                if (tr->mod_counter < tr->mod_delay) tr->mod_counter++;
                else tr->mod_phase = (u16)(tr->mod_phase + tr->mod_speed * 64);
            }
        }
    }
    /* enveloppes */
    for (int i = 0; i < CHANNELS; i++) {
        Chan *c = &ch[i];
        if (!c->active || !c->seq) continue;
        if (c->releasing) {
            c->env -= c->release;
            if (c->env <= -92544) { c->active = 0; continue; }
            if (nds_snd_prio && c->player < PLAYERS && chan_level(c) <= -723) { c->active = 0; continue; }
        } else if (c->phase == 0) {
            c->env = (s32)(((s64)c->env * c->attack) >> 8);
            if (c->env >= -128) { c->env = 0; c->phase = 1; }
        } else if (c->phase == 1) {
            c->env -= c->decay;
            if (c->env <= c->sustain) { c->env = c->sustain; c->phase = 2; }
        }
        chan_update_voice(c);
        if (nds_snd_pitch && c->player < PLAYERS) { /* the modulation and the timed slide move on after each update */
            if (c->lfo_wait < c->f_mdelay) c->lfo_wait++;
            else {
                u32 n = (u32)c->lfo_cnt + ((u32)c->f_mspeed << 6);
                c->lfo_cnt = (u16)((n & 0xFF) | (((n >> 8) & 127) << 8));
            }
            if (c->sw_auto && c->sw_pitch && c->sw_cnt < c->sw_len) c->sw_cnt++;
        }
    }
}

/* ------------------------------------------------------------------ alarmes (flux) */
/* nds_snd_alarm_frac (Pokemon Black 2's title, a PCM stream refilled every 0x1000 ticks): the alarm times keep their
 * fraction of a sample (frac, pfrac: 1/65536). Without it 0x1000 ticks are 256 samples instead of 256.31, the alarm
 * runs 0.12 % ahead of the stream's channel (256 of its samples per alarm on the DS), and the game's writes overtake
 * the playback: a lap of the stream buffer (31 ms) skipped now and then */
extern const u32 nds_snd_alarm_frac;
typedef struct { u8 active, id; u16 frac, pfrac; u32 next, period; } Alarm;
static Alarm alarms[8];
static u32 sample_clock;
static volatile u32 alarm_q[32], alarm_w, alarm_r;

#define TICKS_TO_SAMPLES(t) ((u32)(((u64)(t) * RATE) / 523655u))

static void alarms_step(void) {
    for (int i = 0; i < 8; i++) {
        Alarm *a = &alarms[i];
        if (!a->active) continue;
        if ((s32)(sample_clock - a->next) >= 0) {
            if (a->period) {
                u32 f = (u32)a->frac + a->pfrac;
                a->next += a->period + (f >> 16);
                a->frac = (u16)f;
            }
            else a->active = 0;
            alarm_q[alarm_w & 31] = i | ((u32)a->id << 8);
            alarm_w++;
        }
    }
}

/* ------------------------------------------------------------------ commandes */
static int pending_start[CHANNELS];
static float hw_master = 1.0f; /* nds_snd_cmds: the master volume the game sets (127 = 1) */

void snd_command(u32 id, u32 *arg) {
    lock();
    switch (id) {
    case 0: /* START_SEQ */
    case 2: /* PREPARE_SEQ */
        if (arg[0] < PLAYERS && !snd_bad(arg[1]) && !(arg[3] && snd_bad(arg[3]))) {
            /* sequence et banque : adresses DS ; banque 0 = aucune */
            player_start(&players[arg[0]], DS(arg[1]), arg[2], arg[3] ? DS(arg[3]) : 0);
            if (id == 0) players[arg[0]].paused = 0;
        }
        break;
    case 1: if (arg[0] < PLAYERS) player_stop(&players[arg[0]]); break;
    case 3: if (arg[0] < PLAYERS) players[arg[0]].paused = 0; break;
    case 4: if (arg[0] < PLAYERS) players[arg[0]].paused = arg[1] != 0; break;
    case 6: { /* parametre de lecteur : decalage dans la structure du firmware */
        if (arg[0] >= PLAYERS) break;
        Player *pl = &players[arg[0]];
        if (arg[1] == 6) pl->fader = (s16)arg[2];
        else if (arg[1] == 0x1A) pl->tempo_ratio = (u16)arg[2];
        else if (arg[1] == 4) pl->prio = (u8)arg[2];
        else if (arg[1] == 5 && nds_snd_cmds) pl->master_vol = (u8)arg[2] & 127;
        break;
    }
    case 7: { /* parametre de piste */
        u32 p = arg[0] & 0xFFFF;
        if (p >= PLAYERS) break;
        for (int t = 0; t < 16; t++) {
            if (!(arg[1] & (1u << t)) || players[p].tracks[t] == 0xFF) continue;
            Track *tr = &tracks[players[p].tracks[t]];
            if (arg[2] == 0xA) tr->fader = (s16)arg[3];
            else if (nds_snd_cmds) { /* offsets in the firmware's track */
                if (arg[2] == 9) tr->ext_pan = (s8)arg[3];
                else if (arg[2] == 0xC) tr->ext_pitch = (s16)arg[3];
                else if (arg[2] == 4) tr->vol = (u8)arg[3] & 127;
                else if (arg[2] == 5) tr->expr = (u8)arg[3] & 127;
                else if (arg[2] == 8) tr->pan_user = (s8)arg[3];
                else if (arg[2] == 0x12) tr->prio_rel = (u8)arg[3];
                else if (arg[2] == 0x13) tr->transpose = (s8)arg[3];
            }
            else if (arg[2] == 9) tr->pan_user = (s8)arg[3];
        }
        break;
    }
    case 8: { /* silence de pistes */
        u32 p = arg[0];
        if (p >= PLAYERS) break;
        for (int t = 0; t < 16; t++)
            if ((arg[1] & (1u << t)) && players[p].tracks[t] != 0xFF) tracks[players[p].tracks[t]].mute = arg[2] != 0;
        break;
    }
    case 9: { /* canaux permis */
        u32 p = arg[0];
        if (p >= PLAYERS) break;
        for (int t = 0; t < 16; t++)
            if ((arg[1] & (1u << t)) && players[p].tracks[t] != 0xFF) {
                tracks[players[p].tracks[t]].alloc_mask = (u16)arg[2];
                if (nds_snd_cmds) tracks[players[p].tracks[t]].has_mask = 1;
            }
        break;
    }
    case 12: { /* START_TIMER */
        for (int i = 0; i < CHANNELS; i++)
            if ((arg[0] & (1u << i)) && pending_start[i]) { ch[i].started = 1; pending_start[i] = 0; }
        for (int i = 0; i < 8; i++)
            if (arg[2] & (1u << i)) alarms[i].active = alarms[i].period || alarms[i].next ? 1 : 0;
        break;
    }
    case 13: { /* STOP_TIMER */
        for (int i = 0; i < CHANNELS; i++)
            if (arg[0] & (1u << i)) { ch[i].active = 0; ch[i].started = 0; }
        for (int i = 0; i < 8; i++)
            if (arg[2] & (1u << i)) alarms[i].active = 0;
        break;
    }
    case 14: { /* SETUP_CHANNEL_PCM */
        u32 n = arg[0] & 0xFFFF;
        if (n >= CHANNELS || snd_bad(arg[1])) break;
        Chan *c = &ch[n];
        u32 timer = arg[0] >> 16;
        u32 fmt = (arg[3] >> 24) & 3, loop = (arg[3] >> 26) & 3;
        u32 ls = (arg[3] & 0xFFFF) * 4, ll = (arg[2] & 0x3FFFFF) * 4;
        chan_start_wave(c, DS(arg[1]), fmt, loop, ls, ll);
        c->seq = 0;
        c->player = 0xFF;
        c->started = 0;
        pending_start[n] = 1;
        c->base_timer = timer ? timer : 1;
        c->step = (float)(16756991.0 / c->base_timer) / RATE;
        {
            u32 vol = arg[2] >> 24, shift = (arg[2] >> 22) & 3, pan = (arg[3] >> 16) & 127;
            static const u8 sh_tab[4] = {0, 1, 2, 4};
            c->vol_raw = vol & 127;
            c->shift_raw = sh_tab[shift];
            c->pan_raw = pan;
            chan_gain(c, (float)c->vol_raw / 127.0f / (float)(1 << c->shift_raw), pan);
        }
        break;
    }
    case 18: { /* SETUP_ALARM */
        u32 n = arg[0];
        if (n >= 8) break;
        alarms[n].id = (u8)arg[3];
        alarms[n].period = TICKS_TO_SAMPLES(arg[2]);
        alarms[n].next = sample_clock + TICKS_TO_SAMPLES(arg[1]);
        alarms[n].frac = alarms[n].pfrac = 0;
        if (nds_snd_alarm_frac) { /* the same times in 1/65536 of a sample */
            u64 per = ((u64)arg[2] * RATE << 16) / 523655u, first = ((u64)arg[1] * RATE << 16) / 523655u;
            alarms[n].period = (u32)(per >> 16);
            alarms[n].pfrac = (u16)per;
            alarms[n].next = sample_clock + (u32)(first >> 16);
            alarms[n].frac = (u16)first;
        }
        alarms[n].active = 0;
        break;
    }
    case 19: /* minuterie d'un canal */
        for (int i = 0; i < CHANNELS; i++)
            if ((arg[0] & (1u << i)) && arg[1]) { ch[i].base_timer = arg[1]; ch[i].step = (float)(16756991.0 / arg[1]) / RATE; }
        break;
    case 20: { /* volume de canaux */
        static const u8 sh_tab[4] = {0, 1, 2, 4};
        for (int i = 0; i < CHANNELS; i++) {
            if (!(arg[0] & (1u << i))) continue;
            ch[i].vol_raw = arg[1] & 127;
            ch[i].shift_raw = sh_tab[arg[2] & 3];
            if (!ch[i].seq) chan_gain(&ch[i], (float)ch[i].vol_raw / 127.0f / (float)(1 << ch[i].shift_raw), ch[i].pan_raw);
        }
        break;
    }
    case 21: /* panoramique */
        for (int i = 0; i < CHANNELS; i++) {
            if (!(arg[0] & (1u << i))) continue;
            ch[i].pan_raw = arg[1] & 127;
            if (!ch[i].seq) chan_gain(&ch[i], (float)ch[i].vol_raw / 127.0f / (float)(1 << ch[i].shift_raw), ch[i].pan_raw);
        }
        break;
    case 26: /* nds_snd_cmds: kind bit 0 = weak lock (a track with its own channels may still use the channel) */
        for (int i = 0; i < CHANNELS; i++)
            if (arg[0] & (1u << i)) { ch[i].locked |= nds_snd_cmds && (arg[1] & 1) ? 2 : 1; if (ch[i].seq) ch[i].active = 0; }
        break;
    case 27:
        for (int i = 0; i < CHANNELS; i++)
            if (arg[0] & (1u << i)) ch[i].locked &= nds_snd_cmds ? ~((arg[1] & 1) ? 2 : 1) : 0;
        break;
    case 10: /* nds_snd_cmds: a sequence variable of one player */
        if (nds_snd_cmds && arg[0] < PLAYERS && arg[1] < 16) { s16 *v = var_ptr(&players[arg[0]], arg[1], 0); if (v) *v = (s16)arg[2]; }
        break;
    case 11: /* nds_snd_cmds: a variable shared by all players */
        if (nds_snd_cmds && arg[0] < 16) { s16 *v = var_ptr(&players[0], arg[0] + 16, 0); if (v) *v = (s16)arg[1]; }
        break;
    case 15: case 16: { /* nds_snd_cmds: square wave / noise channel set up by the game */
        u32 n = arg[0] & 0xFFFF;
        if (!nds_snd_cmds || n >= CHANNELS) break;
        Chan *c = &ch[n];
        static const u8 sh_tab[4] = {0, 1, 2, 4};
        u32 timer = (arg[2] >> 8) & 0xFFFF;
        c->active = 1; c->kind = id == 15 ? 1 : 2; c->duty = arg[3]; c->pos = 0; c->pos_frac = 0; c->noise = 0x7FFF; c->loop = 1;
        c->seq = 0; c->player = 0xFF; c->started = 0; c->releasing = 0;
        pending_start[n] = 1;
        c->base_timer = timer ? timer : 1;
        c->step = (float)(16756991.0 / c->base_timer) / RATE;
        c->vol_raw = arg[1] & 127; c->shift_raw = sh_tab[(arg[1] >> 8) & 3]; c->pan_raw = arg[2] & 127;
        chan_gain(c, (float)c->vol_raw / 127.0f / (float)(1 << c->shift_raw), c->pan_raw);
        break;
    }
    case 23: if (nds_snd_cmds) hw_master = (float)(arg[0] & 127) / 127.0f; break; /* nds_snd_cmds: master volume */
    default: break;
    }
    unlock();
}

/* appelee par le fil du jeu a chaque image : remet les alarmes arrivees au SDK */
void io_fifo_push(u32 word);
void snd_frame(void) {
    while (alarm_r != alarm_w) {
        io_fifo_push(7u | (alarm_q[alarm_r & 31] << 6));
        alarm_r++;
        io_raise(1u << 18);
    }
}

/* ------------------------------------------------------------------ mixeur */
static float master = 0.6f;
static int muted;

/* Volume choisi dans le launcher (paquet, mot 15), en pour cent du volume d'origine. */
void snd_set_volume(u32 pct) {
    if (pct > 200) pct = 200;
    if (!muted) master = 0.6f * (float)pct / 100.0f;
}

static void mix_ds(s16 *out, u32 frames);

static void mix(s16 *out, u32 frames) {
    mix_ds(out, frames);
    if (nds_cb.audio) nds_mods_audio(out, frames);
}

/* nds_snd_db: with the right attenuation the mix is quieter; at the default volume (master 0.6) 1/0.6 gives the
 * console's own output: a channel at full volume panned to one side comes out at its sample's size, as on the DS
 * (SOUNDCNT master 127, the mixer's sum >> 8). 2.8 was measured once against an emulator; with the later sound fixes it
 * was 4.5 dB above melonDS on HeartGold (New Bark Town) and Super Mario 64 DS (title menu), and loud passages clipped. */
static float mix_level = 1.0f;

static void mix_ds(s16 *out, u32 frames) {
    static u32 until_update;
    for (u32 f = 0; f < frames; f++) {
        if (until_update == 0) {
            lock();
            seq_update();
            unlock();
            until_update = UPDATE_SAMPLES;
        }
        until_update--;
        sample_clock++;
        alarms_step();
        float l = 0, r = 0;
        for (int i = 0; i < CHANNELS; i++) {
            Chan *c = &ch[i];
            if (!c->active || (!c->seq && !c->started)) continue;
            s32 sample;
            if (c->kind == 0) {
                sample = c->cur;
                u32 step = (u32)(c->step * 65536.0f);
                c->pos_frac += step;
                u32 adv = c->pos_frac >> 16;
                c->pos_frac &= 0xFFFF;
                if (adv) chan_advance_wave(c, adv);
            } else if (c->kind == 1) {
                u32 step = (u32)(c->step * 65536.0f);
                c->pos += step;
                sample = chan_sample(c);
            } else {
                u32 step = (u32)(c->step * 65536.0f);
                c->pos_frac += step;
                sample = chan_sample(c);
                if (c->pos_frac >= 0x10000) c->pos_frac &= 0xFFFF;
            }
            l += sample * c->gain_l;
            r += sample * c->gain_r;
        }
        l *= master * mix_level * hw_master;
        r *= master * mix_level * hw_master;
        if (l > 32767) l = 32767;
        if (l < -32768) l = -32768;
        if (r > 32767) r = 32767;
        if (r < -32768) r = -32768;
        out[f * 2] = (s16)l;
        out[f * 2 + 1] = (s16)r;
    }
}

#define BUF_FRAMES 384

static void audio_thread(void *arg) {
    static s16 idle_buf[BUF_FRAMES * 2];
    OsAudio *dev = 0;
    if (!nds_arg("--mute", 0)) {
        dev = os_audio_open(RATE, BUF_FRAMES);
        if (!dev) nds_log("pas de sortie son");
    }
    os_thread_set_high_priority();
    if (dev) {
        /* amorce : tous les tampons sont remplis avant que la sortie ne commence a consommer */
        for (u32 i = os_audio_depth(dev); i; i--) {
            s16 *b = os_audio_acquire(dev);
            mix(b, BUF_FRAMES);
            os_audio_submit(dev);
        }
    }
    const char *wav_path = 0;
    OsFile wav = OS_BAD_FILE;
    u32 wav_bytes = 0;
    if (nds_arg("--wav", &wav_path) && wav_path) {
        wav = os_file_create(wav_path);
        master = 0.6f;
    }
    for (;;) {
        if (wav != OS_BAD_FILE) {
            os_sleep(BUF_FRAMES * 1000 / RATE);
            mix(idle_buf, BUF_FRAMES);
            os_file_write(wav, idle_buf, sizeof(idle_buf));
            wav_bytes += sizeof(idle_buf);
            (void)wav_bytes;
        } else if (dev) {
            s16 *b = os_audio_acquire(dev);
            mix(b, BUF_FRAMES);
            os_audio_submit(dev);
        } else {
            /* sans sortie son (ou --mute), le sequenceur avance quand meme : les flux en dependent */
            os_sleep(BUF_FRAMES * 1000 / RATE);
            mix(idle_buf, BUF_FRAMES);
        }
    }
}

/* --fixed-clock : pas de fil audio, le son avance d'une image a chaque VBlank */
void snd_fixed_frame(void) {
    static s16 buf[(RATE / 60 + 1) * 2];
    mix(buf, RATE / 60);
}

void snd_start_output(void) {
    tables_init();
    if (nds_snd_db) mix_level = 1.0f / 0.6f;
    for (int p = 0; p < PLAYERS; p++)
        for (int t = 0; t < 16; t++) players[p].tracks[t] = 0xFF;
    for (int t = 0; t < TRACKS; t++) tracks[t].index = (u8)t;
    if (nds_arg("--mute", 0)) { master = 0; muted = 1; }
    if (!nds_fixed_clock) os_thread_start(audio_thread, 0, 0x40000);
}
