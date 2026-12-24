/*
 * Bare-metal lk2nd -> XNU (hakios) ARM64 boot shim entry point for karatep (MSM8937).
 *
 * Presents a standard Linux ARM64 Image header so lk2nd loads and jumps to _start with:
 *   x0 = FDT physical address (passed by lk2nd), MMU off, EL1 (or EL2).
 *
 * Runs completely position-independent (no .bss, stack at 0x9FF00000).
 */
.section .text.head, "ax"
.global _start
_start:
	/* Offset 0x00: ARM64 Linux Image header (64 bytes) */
	b	real_start		/* code0: branch past header */
	.long	0			/* code1 */
	.quad	0x00080000		/* text_offset (512 KiB above DRAM base) */
	.quad	0x02000000		/* image_size (patched by pack_bootimg.py) */
	.quad	0x0000000a		/* flags: LE, 4K pages, any 2M-aligned base */
	.quad	0			/* res2 */
	.quad	0			/* res3 */
	.quad	0			/* res4 */
	.ascii	"ARM\x64"		/* magic at 0x38 */
	.long	0			/* res5 (PE/COFF offset) */

real_start:
	/* Mask all interrupts and save lk2nd's FDT pointer */
	msr	daifset, #0xf
	mov	x19, x0

	/* Check CurrentEL; if EL2 (0x8), drop cleanly to EL1h (0x5) */
	mrs	x1, CurrentEL
	and	x1, x1, #0xc
	cmp	x1, #0x8
	b.ne	in_el1

	/* Configure EL1 AArch64, disable virtual offset, allow timer access */
	mrs	x2, hcr_el2
	orr	x2, x2, #(1 << 31)	/* RW = AArch64 */
	msr	hcr_el2, x2
	msr	cntvoff_el2, xzr
	mov	x2, #3
	msr	cnthctl_el2, x2
	mov	x2, #0x33ff
	msr	cptr_el2, x2
	msr	hstr_el2, xzr
	mov	x2, #0x3c5		/* EL1h, DAIF masked */
	msr	spsr_el2, x2
	adr	x2, in_el1
	msr	elr_el2, x2
	isb
	eret

in_el1:
	/* Ensure MMU and D-cache are off before we touch physical RAM */
	mrs	x2, sctlr_el1
	bic	x2, x2, #(1 << 0)	/* M = 0 */
	bic	x2, x2, #(1 << 2)	/* C = 0 */
	msr	sctlr_el1, x2
	isb

	/* Stack in clean DRAM gap below XNU physBase (0xA0000000) */
	movz	x2, #0x9ff0, lsl #16
	mov	sp, x2

	/* Compute address of XNU payload appended right after _shim_end (4K-aligned) */
	adr	x0, _start
	adrp	x1, _shim_end
	add	x1, x1, :lo12:_shim_end
	mov	x2, x1			/* x2 = payload PA */
	mov	x1, x0			/* x1 = shim load PA */
	mov	x0, x19			/* x0 = FDT PA from lk2nd */
	bl	shim_main

1:	wfi
	b	1b

/*
 * Bare-metal return / early exception handler called from XNU's Lloader_early_exception
 * (MMU is already OFF when entered):
 *   x0 = loader_log PA, x1 = loader_log_len, x2 = reason,
 *   x3 = ESR, x4 = ELR, x5 = FAR, x6 = LR, x7 = SP
 */
.align 4
.global shim_early_exception
shim_early_exception:
	msr	daifset, #0xf
	movz	x9, #0x9fee, lsl #16	/* separate stack so nothing clobbers saved state */
	mov	sp, x9
	bl	shim_report_exception
2:	wfi
	b	2b

/*
 * Clean & invalidate D-cache over [x0, x1), then invalidate I-cache.
 */
.global shim_flush_range
shim_flush_range:
	bic	x0, x0, #63
1:	cmp	x0, x1
	b.hs	2f
	dc	civac, x0
	add	x0, x0, #64
	b	1b
2:	dsb	sy
	ic	iallu
	dsb	sy
	isb
	ret

/*
 * Jump to XNU start(boot_args_pa) with MMU off, x0 = ba_pa.
 */
.global shim_jump_xnu
shim_jump_xnu:
	msr	daifset, #0xf
	mov	x19, x0			/* entry PA */
	mov	x0, x1			/* boot_args PA */
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	dsb	sy
	ic	iallu
	dsb	sy
	isb
	br	x19
