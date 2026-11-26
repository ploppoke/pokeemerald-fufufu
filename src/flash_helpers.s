@ Flash helpers that are copied to RAM at runtime (see src/agb_flash.c).
@ Their copy sizes are computed from the _End and _Start labels below, so they
@ do not depend on the linker's function order (clang may place a helper after
@ its caller, which made the previous function-address subtraction underflow).
@ Flash must only ever be read as bytes, hence the ldrb loops.
@
@ _Start is a plain (even) label on purpose: function symbols carry the Thumb
@ bit, and the size must be an exact byte count.
	.syntax unified
	.thumb
	.text
	.align 2, 0

	.global ReadFlash1_Start
ReadFlash1_Start:
	.global ReadFlash1
	.type ReadFlash1, %function
	.thumb_func
ReadFlash1:
	ldrb	r0, [r0]
	bx	lr
	.size ReadFlash1, . - ReadFlash1
	.global ReadFlash1_End
ReadFlash1_End:

	.align 2, 0
	.global ReadFlash_Core_Start
ReadFlash_Core_Start:
	.global ReadFlash_Core
	.type ReadFlash_Core, %function
	.thumb_func
ReadFlash_Core:
	cmp	r2, #0
	beq	2f
1:
	ldrb	r3, [r0]
	strb	r3, [r1]
	adds	r0, #1
	adds	r1, #1
	subs	r2, #1
	bne	1b
2:
	bx	lr
	.size ReadFlash_Core, . - ReadFlash_Core
	.global ReadFlash_Core_End
ReadFlash_Core_End:

	.align 2, 0
	.global VerifyFlashSector_Core_Start
VerifyFlashSector_Core_Start:
	.global VerifyFlashSector_Core
	.type VerifyFlashSector_Core, %function
	.thumb_func
VerifyFlashSector_Core:
	push	{r4}
	cmp	r2, #0
	beq	3f
1:
	ldrb	r3, [r0]
	ldrb	r4, [r1]
	adds	r0, r0, #1
	adds	r1, r1, #1
	cmp	r3, r4
	bne	4f
	subs	r2, r2, #1
	bne	1b
3:
	movs	r0, #0
	pop	{r4}
	bx	lr
4:
	subs	r0, r1, #1
	pop	{r4}
	bx	lr
	.size VerifyFlashSector_Core, . - VerifyFlashSector_Core
	.global VerifyFlashSector_Core_End
VerifyFlashSector_Core_End:
