@ Fonctions ARM/Thumb du test sans rom (arm2c_test.py), chargees a 0x02000000.
@ Les octets sont recopies dans CASES de arm2c_test.py (pas d'assembleur ARM sur le PC Windows) ;
@ apres un changement ici : python arm2c_test.py --regen (clang avec la cible ARM, par exemple sur macOS).
    .syntax unified
    .text

    .arm
    .org 0x000
    .globl t_ldr
t_ldr:                      @ LDRW : mot non aligne -> rotation
    ldr r0, [r0]
    bx lr
    .size t_ldr, .-t_ldr

    .org 0x020
    .globl t_store
t_store:                    @ str/strh/strb : adresse alignee vers le bas
    str r1, [r0]
    strh r1, [r0, #6]
    strb r1, [r0, #9]
    bx lr
    .size t_store, .-t_store

    .org 0x040
    .globl t_cmpflags
t_cmpflags:                 @ NZCV de cmp r0, r1 -> 8|4|2|1
    mov r2, #0
    cmp r0, r1
    orrmi r2, r2, #8
    orreq r2, r2, #4
    orrcs r2, r2, #2
    orrvs r2, r2, #1
    mov r0, r2
    bx lr
    .size t_cmpflags, .-t_cmpflags

    .org 0x080
    .globl t_addflags
t_addflags:                 @ NZCV de adds r0, r1
    mov r2, #0
    adds r3, r0, r1
    orrmi r2, r2, #8
    orreq r2, r2, #4
    orrcs r2, r2, #2
    orrvs r2, r2, #1
    mov r0, r2
    bx lr
    .size t_addflags, .-t_addflags

    .org 0x0C0
    .globl t_lsrs
t_lsrs:                     @ retenue du decaleur : C = bit sorti
    movs r1, r0, lsr #1
    mov r0, #0
    orrcs r0, r0, #2
    orreq r0, r0, #4
    bx lr
    .size t_lsrs, .-t_lsrs

    .org 0x0E0
    .globl t_smax
t_smax:                     @ conditions signees
    cmp r0, r1
    movlt r0, r1
    bx lr
    .size t_smax, .-t_smax

    .org 0x100
    .globl t_pack10
t_pack10:                   @ 10 arguments (4 registres + 6 sur la pile) -> r0:r1, un quartet chacun
    orr r0, r0, r1, lsl #4
    orr r0, r0, r2, lsl #8
    orr r0, r0, r3, lsl #12
    ldr r12, [sp]
    orr r0, r0, r12, lsl #16
    ldr r12, [sp, #4]
    orr r0, r0, r12, lsl #20
    ldr r12, [sp, #8]
    orr r0, r0, r12, lsl #24
    ldr r12, [sp, #12]
    orr r0, r0, r12, lsl #28
    ldr r1, [sp, #16]
    ldr r12, [sp, #20]
    orr r1, r1, r12, lsl #4
    bx lr
    .size t_pack10, .-t_pack10

    .macro args10
    sub sp, sp, #24
    mov r4, #5
    str r4, [sp]
    mov r4, #6
    str r4, [sp, #4]
    mov r4, #7
    str r4, [sp, #8]
    mov r4, #8
    str r4, [sp, #12]
    mov r4, #9
    str r4, [sp, #16]
    mov r4, #10
    str r4, [sp, #20]
    mov r0, #1
    mov r1, #2
    mov r2, #3
    mov r3, #4
    .endm

    .org 0x180
    .globl t_call10
t_call10:                   @ bl d'une fonction traduite avec 10 arguments
    push {r4, lr}
    args10
    bl t_pack10
    add sp, sp, #24
    pop {r4, pc}
    .size t_call10, .-t_call10

    .org 0x200
    .globl t_callptr
t_callptr:                  @ pointeur de fonction du pool litteral (h_pack10, Thumb, fonction C) + blx
    push {r4, lr}
    args10
    ldr r12, .Lh_pack10
    blx r12
    add sp, sp, #24
    pop {r4, pc}
.Lh_pack10:
    .word 0x02000F01
    .size t_callptr, .-t_callptr

    .org 0x280
    .globl t_callreg
t_callreg:                  @ r0 = adresse DS d'une fonction, r1 = son argument
    push {r4, lr}
    mov r12, r0
    mov r0, r1
    blx r12
    pop {r4, pc}
    .size t_callreg, .-t_callreg

    .org 0x2C0
    .globl t_tail
t_tail:                     @ saut terminal bx rX
    mov r12, r0
    mov r0, r1
    bx r12
    .size t_tail, .-t_tail

    .org 0x300
    .globl t_gosub
t_gosub:                    @ sous-routines internes : retours bx lr, mov pc lr, pop {pc} ; x -> 4x+11
    push {r4, lr}
    bl .Ldbl
    bl .Linc
    bl .Lnest
    pop {r4, pc}
.Ldbl:
    mov r0, r0, lsl #1
    bx lr
.Linc:
    add r0, r0, #1
    mov pc, lr
.Lnest:
    push {lr}
    bl .Ldbl
    add r0, r0, #9
    pop {pc}
    .size t_gosub, .-t_gosub

    .thumb
    .org 0x380
    .globl t_thumb
    .thumb_func
t_thumb:                    @ Thumb, sous-routine interne ; x -> 4x+9
    push {lr}
    bl .Ltsub
    bl .Ltsub
    pop {pc}
.Ltsub:
    lsls r0, r0, #1
    adds r0, #3
    bx lr
    .size t_thumb, .-t_thumb

    .arm
    .org 0x400
    .globl t_args14
t_args14:                   @ arguments de pile au-dela du 6e (formatage a la printf) : r0 = 14e argument, r1 = 11e
    ldr r0, [sp, #36]
    ldr r1, [sp, #24]
    bx lr
    .size t_args14, .-t_args14

    .org 0x440
    .globl t_veneer
t_veneer:                   @ long-branch veneer: ldr pc, [pc, #-4] then the target (t_smax)
    ldr pc, [pc, #-4]
    .word t_smax
    .size t_veneer, .-t_veneer

    .org 0x460
    .globl t_badd
t_badd:                     @ r0 + r1; its body is also entered from t_bsub (as mwcc's _fadd and _fsub share code)
    nop
.Lbadd_body:
    add r0, r0, r1
    bx lr
    .size t_badd, .-t_badd

    .globl t_bsub
t_bsub:                     @ r0 - r1: negates r1 and goes on in t_badd's body, below its own entry
    rsb r1, r1, #0
    b .Lbadd_body
    .size t_bsub, .-t_bsub

    .org 0x474
    .globl t_msrf
t_msrf:                     @ 1 when bit 29 (C) of r0 is set, else 2: msr cpsr_f writes the flags (capstone: apsr_nzcvq)
    mov r1, r0
    msr cpsr_f, r1
    movcs r0, #1
    movcc r0, #2
    bx lr
    .size t_msrf, .-t_msrf

    .org 0x490
    .thumb
    .globl t_blxsub
    .thumb_func
t_blxsub:                   @ r0 + 2 * r1 by an ARM routine without a symbol (a lifted sub_), reached from Thumb by blx
    push {lr}
    blx .Larm_dbl
    pop {pc}
    .arm
    .align 2
.Larm_dbl:
    add r0, r0, r1, lsl #1
    bx lr
    .size t_blxsub, .-t_blxsub

    .arm
    .org 0x4a0
    .globl t_duff8
t_duff8:                    @ copies r2 (0 to 4) bytes from r0 to r1, as NitroSDK's MI_CpuCopy for small sizes:
    rsb r3, r2, #4          @ a jump into pairs of instructions, 8 bytes per entry (lsl #3)
    add pc, pc, r3, lsl #3
    mov r0, r0
    ldrb r3, [r0], #1
    strb r3, [r1], #1
    ldrb r3, [r0], #1
    strb r3, [r1], #1
    ldrb r3, [r0], #1
    strb r3, [r1], #1
    ldrb r3, [r0], #1
    strb r3, [r1], #1
    bx lr
    .size t_duff8, .-t_duff8

    .org 0x4e0
    .globl t_cmptab
t_cmptab:                   @ 0, 1, 2 -> 10, 20, 30, else 99: a table bounded by its cmp, 8 bytes per entry
    cmp r0, #2
    addls pc, pc, r0, lsl #3
    b .Lcmptab_other
    mov r0, #10
    bx lr
    mov r0, #20
    bx lr
    mov r0, #30
    bx lr
.Lcmptab_other:
    mov r0, #99
    bx lr
    .size t_cmptab, .-t_cmptab

    .org 0x520
    .globl t_rotimm
t_rotimm:                   @ r0 + 1 + C: an immediate with its own rotation, and the carry movs takes from it
    add r0, r0, #4, #2
    movs r1, #2, #2
    adc r0, r0, #0
    bx lr
    .size t_rotimm, .-t_rotimm

    .org 0x540
    .globl t_rrx
t_rrx:                      @ r2 + ((r1 >> 1) | 0x80000000) + 1: the rrx operand shifts in C (set by cmp), adc adds the same C
    cmp r0, r0
    adc r0, r2, r1, rrx
    bx lr
    .size t_rrx, .-t_rrx

    .org 0x560
    .globl t_ldrt
t_ldrt:                     @ copies the word at r0 to r1, returns the word + r0 + 4
    ldrt r2, [r0], #4
    strt r2, [r1], #0
    add r0, r2, r0
    bx lr
    .size t_ldrt, .-t_ldrt

    .org 0x580
    .globl t_qflag
t_qflag:                    @ Q after qadd r0 + r0, starting from Q clear: 0x08000000 when it saturates, else 0
    mov r1, #0
    msr cpsr_f, r1
    qadd r2, r0, r0
    mrs r0, cpsr
    and r0, r0, #0x08000000
    bx lr
    .size t_qflag, .-t_qflag

    .org 0x5a0
    .globl t_litrot
t_litrot:                   @ ldr from pc + 9: the aligned word 0x11223344, rotated by 8 (0x44112233)
    ldr r0, [pc, #1]
    bx lr
    .word 0x11223344
    .size t_litrot, .-t_litrot

    .org 0x5c0
    .globl t_stmwb
t_stmwb:                    @ stores r1, r2 at r0 & ~3, returns r0 + 8 (a misaligned base keeps its low bits)
    stmia r0!, {r1, r2}
    bx lr
    .size t_stmwb, .-t_stmwb

    .org 0x5e0
    .globl t_bxlocal
t_bxlocal:                  @ 6: ldr r1, =<an address in this function>; bx r1 jumps over mov r0, #9 (NitroSDK OS_*Irq)
    mov r0, #5
    ldr r1, =t_bxlocal_rest
    bx r1
    mov r0, #9
t_bxlocal_rest:
    add r0, r0, #1
    bx lr
    .ltorg
    .size t_bxlocal, .-t_bxlocal

    .thumb
    .org 0x600
    .globl t_swcb
    .thumb_func
t_swcb:                     @ mwcc Thumb switch, upper bound a copy of the lower one: 29..32 -> 10, 20, 30, 40, else 0
    movs r2, #100
    cmp r0, r2
    bgt 9f
    adds r1, r2, #0
    subs r1, #0x44          @ upper bound 100 - 0x44 = 32
    cmp r0, r1
    bgt 9f
    subs r2, #0x47          @ lower bound 100 - 0x47 = 29
    subs r1, r0, r2
    bmi 9f
    adds r1, r1, r1
    add r1, pc
    ldrh r1, [r1, #6]
    lsls r1, r1, #16
    asrs r1, r1, #16
    add pc, r1
1:
    .hword 2f - 1b - 2, 3f - 1b - 2, 4f - 1b - 2, 5f - 1b - 2
2:  movs r0, #10
    bx lr
3:  movs r0, #20
    bx lr
4:  movs r0, #30
    bx lr
5:  movs r0, #40
    bx lr
9:  movs r0, #0
    bx lr
    .size t_swcb, .-t_swcb

    .org 0x680
    .globl t_swlit
    .thumb_func
t_swlit:                    @ mwcc Thumb switch, bounds from the literal pool: -3..2 -> 10..15, else 0
    ldr r1, =2
    cmp r0, r1
    bgt 9f
    ldr r1, =3
    adds r1, r0, r1
    bmi 9f
    adds r1, r1, r1
    add r1, pc
    ldrh r1, [r1, #6]
    lsls r1, r1, #16
    asrs r1, r1, #16
    add pc, r1
1:
    .hword 2f - 1b - 2, 3f - 1b - 2, 4f - 1b - 2, 5f - 1b - 2, 6f - 1b - 2, 7f - 1b - 2
2:  movs r0, #10
    bx lr
3:  movs r0, #11
    bx lr
4:  movs r0, #12
    bx lr
5:  movs r0, #13
    bx lr
6:  movs r0, #14
    bx lr
7:  movs r0, #15
    bx lr
9:  movs r0, #0
    bx lr
    .ltorg
    .size t_swlit, .-t_swlit
    .arm
