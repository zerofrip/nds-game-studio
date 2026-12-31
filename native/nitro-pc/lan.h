/* The local wireless of the DS over the network (lan.c), for the ARM7's wireless manager (wmsp.c). */
#ifndef LAN_H
#define LAN_H
#include "nitro.h"

#define LAN_FRAME 640   /* the largest frame carried: the 12-byte radio header, then an 802.11 frame of at most 0x204 bytes of data */
#define LAN_REPLY 576   /* the most of a child's answer that is kept */
#define AIR_HEAD 12     /* before each frame: status, run-ahead time, rate (+8), channel (+9), length with the FCS (+10) */

enum { LAN_BEACON = 0, LAN_CMD, LAN_ACK, LAN_LOST };

typedef struct {
    u8 kind;
    u8 sender;          /* the player it comes from */
    u8 replied;         /* LAN_CMD: the prepared answer went out with it */
    u32 len;
    u64 time;           /* microseconds of the sender's radio clock */
    u8 f[LAN_FRAME];
} LanEvent;             /* LAN_BEACON: any frame outside the multi-poll cycle */

typedef struct {
    u16 asked, missing; /* children (bit = aid) */
    u16 len[16];
    u8 data[16][LAN_REPLY]; /* by aid, with the radio header */
} LanCycle;

void lan_init(void);                  /* at start: opens the session when an argument asks for it */
int lan_on(void);
u32 lan_ms(void);
u64 lan_us(void);                     /* the radio clock */
void lan_power(int on);               /* the game's wireless is on: the other players are told */
void lan_send(const u8 *f, u32 len);
LanEvent *lan_event(void);            /* the oldest event, or 0; lan_event_done() frees it */
void lan_event_done(void);
void lan_child(u32 aid, const u8 *mac, const u8 *parent, u32 channel); /* this DS is that child of that parent; 0: no longer */
int lan_answer(const u8 *f, u32 len); /* the answer to the parent's next poll; 0 when one still waits */
int lan_answer_back(void);            /* takes a waiting answer back: 1 when it had not left */
int lan_cycle(const u8 *f, u32 len, u16 children, u32 next); /* parent: polls the children; 0 while a cycle runs. next: microseconds to the next one */
LanCycle *lan_cycle_end(void);        /* the finished cycle, or 0; lan_cycle_done() frees it */
void lan_cycle_done(void);
#endif
