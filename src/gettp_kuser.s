.arch armv5te
.code 32
.global __a_gettp_cp15
.type __a_gettp_cp15, %function
__a_gettp_cp15:
    mov r0, #0xff000000
    orr r0, r0, #0x00ff0000
    add r0, r0, #0xf00
    add r0, r0, #0xe0
    bx r0
