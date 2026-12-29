// SteamVR 2.19.7 Linux ARM64. Only the two dispatch branches and
// select_type through endcode are copied into a verified local client.
// x19 = packet, x20 = controller tables page, x21 = controller type,
// w22 = right hand. Reuse the client's focus checks and axis quantizer.
// The dispatch length check is reached only for frame_controller (16)
// or oculus_touch (12), after exact string comparison.
.text
.org 0x1c810
compare:
.org 0x592a8
readbuttons:
.org 0x5a060
quantize:
.org 0x5adac
focus:
.org 0x5ae58
b dispatch
frame:
.org 0x5aea4
finish:
.org 0x5af04
b select_type
unsupported_log:
.org 0xe3460
select_type:
 mov x0,x21
 adr x1,touch
 bl compare
 cbz w0,focus
 ldr x1,[sp,#0x60]
 b unsupported_log
touch: .asciz "oculus_touch"
.balign 4
dispatch:
 ldr x9,[sp,#0x68]
 cmp x9,#12
 b.eq pack

 stp xzr,xzr,[x19]
 b frame
pack:
 // OpenVR Linux 4-byte packed VRControllerState_t
 ldur x9,[sp,#0x84]
 ldur x10,[sp,#0x8c]
 .macro buttons src,dst
 ubfx \dst,\src,#7,#1
 ubfx x13,\src,#1,#1
 bfi \dst,x13,#1,#1
 ubfx x13,\src,#32,#1
 bfi \dst,x13,#3,#1
 .endm
 buttons x9,x11
 buttons x10,x12
 bfi x11,x9,#2,#1
 ubfx x13,x10,#33,#1
 bfi x12,x13,#2,#1
.balign 4

 stp x11,x12,[x19]
 stur xzr,[x19,#20]
 .macro axis src,dst
 ldr s0,[sp,#\src]
 bl quantize
 strb w0,[x19,#\dst]
 .endm
 axis 0x94,18
 axis 0x98,19
 axis 0x9c,17
 axis 0xa4,20
 // Native path for thumbrest, absent from legacy state.
 sub sp,sp,#16
 str xzr,[sp]
 mov x0,sp
 add x1,x20,#0x570
 add x3,x20,#0xb70
 cmp w22,#0
 csel x1,x1,x3,eq
 mov w2,#1
 bl readbuttons
 ldr x9,[sp]
 add sp,sp,#16
 ldr x10,[x19,#8]
 bfi x10,x9,#4,#1
 str x10,[x19,#8]
 mov w0,#1
 b finish
endcode:
