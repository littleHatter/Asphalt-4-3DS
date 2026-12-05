.syntax unified
.arm
.text
.align 2

/* Guest ARM code uses Darwin's 4-byte alignment and can clobber r9. */
.global call_game
call_game:
    push {r4, r9, ip, lr}
    mov r4, r0
    mov r0, r1
    mov r1, r2
    mov r2, r3
    blx r4
    pop {r4, r9, ip, pc}

/* Eight word arguments, first four in registers and four on the guest stack. */
.global call_game_words
call_game_words:
    push {r4-r9, ip, lr}
    mov r4, r0
    ldm r1!, {r5, r6, r7, r8}
    ldm r1, {r0-r3}
    push {r0-r3}
    mov r0, r5
    mov r1, r6
    mov r2, r7
    mov r3, r8
    blx r4
    add sp, sp, #16
    pop {r4-r9, ip, pc}

/* A thunk supplies the host target in ip and preserves guest arguments. */
/* Instrument the bounded natural-boot allocator with its guest caller. */
.global bridge_new
bridge_new:
    mov r1, lr
    b bridge_host

.global bridge_host
bridge_host:
    push {r4, lr}
    mov r4, sp
    bic sp, sp, #7
    blx ip
    mov sp, r4
    pop {r4, pc}

/* Pass the original Darwin stack pointer as a fifth host argument.
 * The host wrappers decode the stacked CGRect, matrix or upload arguments. */
.global bridge_stack
bridge_stack:
    push {r4, lr}
    mov r4, sp
    bic sp, sp, #7
    sub sp, sp, #8
    ldr lr, [r4, #4]
    str lr, [sp, #4]
    add lr, r4, #8
    str lr, [sp]
    blx ip
    mov sp, r4
    pop {r4, pc}

/* Adapt CPlayingGame's car physics call, including the Darwin stack argument. */
.global bridge_race_steering
bridge_race_steering:
    ldr r1, [sp, #48]
    mov r3, fp
    push {r4, lr}
    mov r4, sp
    bic sp, sp, #7
    sub sp, sp, #8
    ldr ip, [r4, #8]
    str ip, [sp]
    ldr ip, [r4, #144]
    str ip, [sp, #4]
    bl update_race_car
    mov sp, r4
    pop {r4, lr}
    ldr r2, [fp, #4]
    ldr ip, =race_steering_resume
    ldr pc, [ip]

.global bridge_unresolved
bridge_unresolved:
    mov r0, ip
    mov r1, lr
    bic sp, sp, #7
    bl unresolved_import
    udf #0

#ifdef ASPHALT_HARDWARE
.global clean_data
clean_data:
    svc 0x92
    bx lr
#endif

.global invalidate_code
invalidate_code:
    svc 0x94
    bx lr

.section .note.GNU-stack,"",%progbits
