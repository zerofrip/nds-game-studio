/* Remplace le processeur ARM7 du DS (firmware son, tactile, horloge). */
#include "nitro.h"

void io_fifo_push(u32 word);
void hle_frame(void);
void snd_command(u32 id, u32 *arg);
void snd_frame(void);

typedef struct SNDCommand {
    u32 next;
    u32 id;
    u32 arg[4];
} SNDCommand;

extern const u32 nds_old_sdk, nds_snd_new_ids, nds_snd_old_ids, nds_snd_launch_ids;
static volatile u32 *shared; /* SNDSharedWork (dans la memoire DS) : son premier mot compte les listes de commandes traitees */
static u32 logged;

void snd_set_shared(u32 addr) { shared = addr ? (volatile u32 *)DS(addr) : 0; }
volatile u32 *snd_shared(void) { return shared; }

/* addr : adresse DS de la premiere commande, chainees par adresses DS */
static void snd_list(u32 addr) {
    /* une liste hors de la memoire principale est ignoree au lieu de planter (DQM Joker 2 Pro envoie 0x8e3b50, remplie de 0xff) ;
     * seul un jeu qui plantait ici change de comportement */
    for (SNDCommand *c = addr ? (SNDCommand *)DS(addr) : 0; c; c = c->next ? (SNDCommand *)DS(c->next) : 0) {
        u32 at = (u32)((u8 *)c - DS(0));
        if (at - 0x02000000u >= 0x01000000u) {
            static u32 bad;
            if (bad++ < 8) nds_log("liste du son hors memoire : %x (message %x)", at, addr);
            break;
        }
        /* SDK des premiers jeux : trois commandes de moins apres PREPARE_SEQ (SHARED_WORK = 26 au lieu de 29) ;
         * nds_snd_new_ids (Sims 2) : vieux SDK pour le reste, mais les numeros du son sont deja ceux d'aujourd'hui */
        /* nds_snd_old_ids (Zoo Keeper) : fils du SDK recent, mais numeros du son des premiers SDK (SHARED_WORK = 26) */
        u32 id = ((nds_old_sdk && !nds_snd_new_ids) || nds_snd_old_ids) && c->id >= 3 ? c->id + 3 : c->id;
        /* nds_snd_launch_ids (Super Mario 64 DS): SDK of the launch games, without MASTER_PAN either: 21 and up are
         * 4 apart (OUTPUT_SELECTOR = 21, SHARED_WORK = 25). Without SHARED_WORK the game's replies never come and its
         * command queue fills up (8 lists), then it waits forever. */
        if (nds_snd_launch_ids && c->id >= 21) id = c->id + 4;
        /* its command 2 is PAUSE_SEQ (player, pause): taken for PREPARE_SEQ, a pause gave a sequence at address 1 */
        if (nds_snd_launch_ids && c->id == 2) id = 4;
        static int snd_log = -1, snd_logged; /* essais : --snd-log ecrit les 200 premieres commandes du son */
        if (snd_log < 0) snd_log = nds_arg("--snd-log", 0);
        if (snd_log && snd_logged++ < 200) nds_log("son : commande %u (jeu %u) %x %x %x %x", id, c->id, c->arg[0], c->arg[1], c->arg[2], c->arg[3]);
        if (id == 29) snd_set_shared(c->arg[0]);
        snd_command(id, c->arg);
    }
    if (shared) shared[0]++;
    else {
        static u32 warned;
        if (!warned++) nds_log("sound: command list without SHARED_WORK, no reply goes to the game (command ids?)");
    }
}

/* ------------------------------------------------------------------ sauvegarde de la carte */
#define SAVE_SIZE (1u << 20)
static u8 *save;
static const char *save_path;
static u32 *card_cmd; /* dans la memoire DS : result, ?, ?, source, destination, longueur */

/* 3DS: writing the whole file to the SD card takes a good part of a second, and a game writes its save a page at a
 * time (Pokemon Black 2: thousands of writes on NEW GAME, the game ran at 2 frames per second); the file is written
 * once the game has not written for a second (arm7_tick), and at exit (os_exit). The PC writes at once, as before. */
static volatile int save_dirty, save_lock;
static u32 save_quiet;

/* the game thread (arm7_tick) or the exiting thread (os_exit): one write at a time, so that an exit waits for a write in
 * progress; a failed write stays due */
void nds_save_flush(void) {
    if (!save_path) return;
    while (__sync_lock_test_and_set(&save_lock, 1)) os_sleep(1);
    if (save_dirty) {
        save_dirty = 0;
        if (os_file_save(save_path, save, SAVE_SIZE) != 0) save_dirty = 1;
    }
    __sync_lock_release(&save_lock);
}

static void save_flush(void) {
    if (!save_path) return;
#ifdef __3DS__
    save_dirty = 1;
    save_quiet = 0;
#else
    os_file_save(save_path, save, SAVE_SIZE);
#endif
}

static void save_load(void) {
    save = os_mem_alloc(0, SAVE_SIZE);
    for (u32 i = 0; i < SAVE_SIZE; i++) save[i] = 0xFF;
    nds_arg("--save", &save_path);
    if (!save_path) return;
    os_file_read(save_path, save, SAVE_SIZE);
}

static void card_request(u32 req) {
    u32 src = card_cmd[3], dst = card_cmd[4], len = card_cmd[5];
    switch (req) {
    case 6: /* lecture */
        if (src + len <= SAVE_SIZE) nds_copy(DS(dst), save + src, len);
        break;
    case 7: case 8: /* ecriture */
        if (dst + len <= SAVE_SIZE) { nds_copy(save + dst, DS(src), len); save_flush(); }
        break;
    case 10: case 11: /* effacement */
        if (dst + len <= SAVE_SIZE) { for (u32 i = 0; i < len; i++) save[dst + i] = 0xFF; save_flush(); }
        break;
    case 12:
        for (u32 i = 0; i < SAVE_SIZE; i++) save[i] = 0xFF;
        save_flush();
        break;
    default: /* identification, verification : rien a faire */
        break;
    }
    card_cmd[0] = 0;
}

static void card_fifo(u32 data) {
    if (data == 0) return; /* la commande d'init : l'adresse du bloc de commande suit */
    if (data >= 0x02000000u) card_cmd = (u32 *)DS(data);
    else if (card_cmd) card_request(data);
    io_fifo_push(11u | (1u << 5));
}

/* ------------------------------------------------------------------ memoire flash du firmware (NVRAM, etiquette 4)
 * Seulement pour un jeu qui le demande (patches.json, values : nds_nvram) : les autres ne recoivent pas de reponse, comme
 * avant. Lecture : un firmware fabrique, ses reglages de l'utilisateur copies de la zone partagee (0x027FFC80) que le jeu
 * lit deja ; une page ecrite reste en memoire (le jeu la relit pour verifier), rien sur le disque (sauf la partie Wi-Fi
 * avec nds_wfc_profile, plus bas). */
extern const u32 nds_nvram, nds_wfc_profile, nds_twl_info_offset;
static u8 *nvram;
static u16 crc16(const u8 *p, u32 n, u32 crc) {
    for (u32 i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) crc = crc & 1 ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return (u16)crc;
}
/* nds_wfc_profile: the Nintendo Wi-Fi Connection settings (three 0x100-byte connections below the user settings) hold
 * connection 1, set up for the virtual access point of wfc.c: an open network, addresses from DHCP. The game's own
 * settings screen is a separate program (dwc/utility.bin in Pokemon Black 2) that the runtime does not run. */
static void wfc_profile(u8 *slots) {
    static const char ssid[] = "NDS-WFC";
    for (int k = 0; k < 3; k++) {
        u8 *s = slots + 0x100 * k;
        if (k == 0) {
            nds_copy(s + 0x40, ssid, sizeof ssid - 1);
            s[0xE6] = 0;                      /* no WEP */
            s[0xE7] = 0;                      /* normal connection */
            s[0xE8] = sizeof ssid - 1;        /* SSID length */
            s[0xEF] = 1;                      /* set up */
        } else s[0xE7] = 0xFF;                /* not set up */
        u16 crc = crc16(s, 0xFE, 0);
        s[0xFE] = (u8)crc; s[0xFF] = (u8)(crc >> 8);
    }
}
/* nds_wfc_profile also keeps the Wi-Fi part of the NVRAM (the connections and the Nintendo Wi-Fi Connection user ID the
 * game writes there at its first login) in <save>.wfc next to the save: without it each start is a new console, and
 * the game asks to replace the user information in its save (which would lose the friend list). */
#define WFC_KEEP_AT 0x3F000u
#define WFC_KEEP_SIZE 0xE00u /* up to the user settings at 0x3FE00 */
static char wfc_keep_path[512];
static void wfc_keep_name(void) {
    if (!nds_wfc_profile || !save_path) return;
    u32 n = 0;
    while (save_path[n] && n < sizeof wfc_keep_path - 5) { wfc_keep_path[n] = save_path[n]; n++; }
    nds_copy(wfc_keep_path + n, ".wfc", 5);
}
static void nvram_init(void) {
    nvram = os_mem_alloc(0, 0x40000);
    nds_zero(nvram, 0x40000);
    nvram[0x20] = 0xC0; nvram[0x21] = 0x7F; /* reglages de l'utilisateur a 0x7FC0 * 8 = 0x3FE00 */
    /* DSi mode: the version from which on the NVRAM has the DSi's three connections (0x200 bytes each, below the DS's). They
     * stay empty: the game finds them invalid and writes them back as not set up, without an error message */
    if (nds_twl_info_offset) nvram[0x1FE] = 0x20;
    for (int k = 0; k < 2; k++) {
        u8 *u = nvram + 0x3FE00 + 0x100 * k;
        nds_copy(u, DS(nds_sys(0x027FFC80u)), 0x70);
        u[0x70] = (u8)k; /* compteur des deux copies */
        u16 crc = crc16(u, 0x70, 0xFFFF);
        u[0x72] = (u8)crc; u[0x73] = (u8)(crc >> 8);
    }
    if (nds_wfc_profile) wfc_profile(nvram + 0x3FA00);
    wfc_keep_name();
    if (wfc_keep_path[0]) {
        static u8 kept[WFC_KEEP_SIZE];
        if (os_file_read(wfc_keep_path, kept, WFC_KEEP_SIZE) == WFC_KEEP_SIZE) nds_copy(nvram + WFC_KEEP_AT, kept, WFC_KEEP_SIZE);
    }
}
static void nvram_fifo(u32 data) {
    static u32 w[8], cmd;
    u32 idx = (data >> 16) & 0xF;
    if (data & (1u << 25)) { cmd = (data >> 8) & 0x7F; idx = 0; }
    if (idx < 8) w[idx] = data & 0xFFFF;
    if (!(data & (1u << 24))) return;
    if (cmd == 0x23 || cmd == 0x24) { /* lecture : adresse (24 bits), taille, destination */
        if (!nvram) nvram_init();
        u32 addr = (w[0] & 0xFF) << 16 | w[1], size = w[2] << 16 | w[3], dst = w[4] << 16 | w[5];
        if (addr < 0x40000 && size <= 0x40000 - addr) nds_copy(DS(dst), nvram + addr, size);
    }
    if (cmd == 0x25) { /* ecriture d'une page : adresse, taille (16 bits), source ; gardee en memoire seulement */
        if (!nvram) nvram_init();
        u32 addr = (w[0] & 0xFF) << 16 | w[1], size = w[2], src = w[3] << 16 | w[4];
        if (addr < 0x40000 && size <= 0x40000 - addr) {
            nds_copy(nvram + addr, DS(src), size);
            if (wfc_keep_path[0] && addr < WFC_KEEP_AT + WFC_KEEP_SIZE && addr + size > WFC_KEEP_AT)
                os_file_save(wfc_keep_path, nvram + WFC_KEEP_AT, WFC_KEEP_SIZE);
        }
    }
    /* registre d'etat : bit 1 (WEL) mis par 0x20 (autoriser l'ecriture), enleve par 0x21 et par une ecriture de page ;
     * jamais d'ecriture en cours (bit 0). Adresse du resultat en trois morceaux : bits 31-24, 23-8, 7-0 */
    static u8 wel;
    if (cmd == 0x20) wel = 2;
    if (cmd == 0x21 || cmd == 0x25) wel = 0;
    if (cmd == 0x22) *(u8 *)DS((w[0] & 0xFF) << 24 | w[1] << 8 | w[2] >> 8) = wel;
    io_fifo_push(4u | (((cmd | 0x80) << 8) << 6));
    io_raise(1u << 18);
}

/* wmsp.c: the wireless manager, for the games that keep their own WM library (nds_wm_pxi) */
extern const u32 nds_wm_pxi;
void wm_pxi(u32 addr);
void wm_start(void);

void arm7_fifo_send(u32 word) {
    u32 tag = word & 31, data = word >> 6;
    if (tag == 4 && nds_nvram) {
        nvram_fifo(data);
        return;
    }
    if (tag == 10 && nds_wm_pxi) {
        wm_pxi(data);
        return;
    }
    if (tag == 7) {
        if (data) snd_list(data);
        return;
    }
    if (tag == 11) {
        card_fifo(data);
        return;
    }
    if (tag == 6 || tag == 8 || tag == 9) {
        /* tactile, alimentation, memoire du firmware : un message commence au bit 25, finit au bit 24, reponse = commande | 0x80 et 0 (succes) */
        static u32 command[32];
        if (data & (1u << 25)) command[tag] = (data >> 8) & 0x7F;
        if (data & (1u << 24)) {
            io_fifo_push(tag | ((((command[tag] | 0x80) << 8)) << 6));
            io_raise(1u << 18);
        }
        return;
    }
    if (tag == 5) {
        /* horloge : la reponse suffit, RTC_GetDateTime est remplace dans hle.c */
        io_fifo_push(5u | ((((data >> 8) & 0x7F) | 0x80) << 8) << 6);
        io_raise(1u << 18);
        return;
    }
    /* nds_wvr (patches.json): before its wireless (Nintendo WFC too), the game hands VRAM to the ARM7's wireless code and
     * waits for the answer (command 0x10000 start, 0x20000 end; answer: the command and 0, success) */
    extern const u32 nds_wvr;
    if (nds_wvr && tag == 15 && (data == 0x10000 || data == 0x20000)) {
        io_fifo_push(15u | (data << 6));
        io_raise(1u << 18);
        return;
    }
    /* DSi mode, SNDEX (volume, microphone filter, shutter sound): one command at a time in bits 16-23, answered with the
     * command and 0 (success). Nothing to do here, but without the answer the microphone test waits for good */
    if (nds_twl_info_offset && tag == 24) {
        io_fifo_push(24u | (data & 0xFF0000u) << 6);
        io_raise(1u << 18);
        return;
    }
    /* nds_soft_reset (patches.json): OS_ResetSystem asks the ARM7 to restart the console (command 0x10), with its parameter
     * at 0x027FFC20 (0x02FFFC20 for TwlSDK). Pokemon Black 2 goes back to its title this way after a Mystery Gift. */
    extern const u32 nds_soft_reset, nds_twl_shared;
    if (nds_soft_reset && tag == 12 && data == 0x1000 && os_restart(REG32(nds_twl_shared ? 0x02FFFC20u : 0x027FFC20u))) return;
    if (logged++ < 40) nds_log("pxi tag=%u err=%u data=%x", tag, (word >> 5) & 1, data);
}

void snd_start_output(void);
void arm7_init(void) {
    save_load();
    wm_start();
    snd_start_output();
}
void arm7_tick(void) {
    hle_frame();
    snd_frame();
#ifdef __3DS__
    if (save_dirty && ++save_quiet >= 60) nds_save_flush();
#endif
}
