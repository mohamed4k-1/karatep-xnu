/*
 * Bare-metal lk2nd -> XNU (hakios) boot shim for Lenovo K6 Note (karatep / MSM8937).
 *
 * Completely freestanding and position-independent (all scratch state lives in the clean
 * DRAM window 0x9FE00000..0x9FEFFFFF, stacks at 0x9FF00000 / 0x9FEE0000, below XNU physBase
 * 0xA0000000 and far above framebuffer 0x90001000..0x905EFC00).
 */
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long uint64_t;
typedef long int64_t;
typedef unsigned long size_t;

extern void shim_early_exception(void);
extern void shim_flush_range(uint64_t start, uint64_t end);
extern void shim_jump_xnu(uint64_t entry_pa, uint64_t boot_args_pa) __attribute__((noreturn));

/* karatep / MSM8937 hardware constants (verified from msm8937-lenovo-karatep.dts) */
#define FB_BASE         0x90001000ULL
#define FB_WIDTH        1080u
#define FB_HEIGHT       1920u
#define FB_STRIDE       (FB_WIDTH * 3u)
#define FB_SIZE         ((uint64_t)FB_HEIGHT * FB_STRIDE)

#define GIC_IO_BASE     0x0b000000ULL
#define GIC_IO_SIZE     0x01000000ULL
#define GICD_OFFSET     0x0000ULL
#define GICD_SIZE       0x1000ULL
#define GICC_OFFSET     0x2000ULL
#define GICC_SIZE       0x1000ULL

/* Clean DRAM window above TZ/modem/ADSP/FB (below 0x90600000) and rmtfs (ends 0x92280000);
 * lk2nd ramoops (0xBFF80000..0xC0000000) is reserved via hakios,ramoops. */
#ifndef XNU_PHYS_BASE
#define XNU_PHYS_BASE   0xA0000000ULL
#endif
#define XNU_WIN_DEFAULT 0x40000000ULL   /* 1 GiB fallback */
#define XNU_WIN_MAX     0x80000000ULL   /* 2 GiB cap (0xA0000000..0x120000000) */
#define PANIC_RESERVE   0x00100000ULL
#define PANIC_LOG_SIZE  0x00080000u

/* Match lk2nd-msm8952 ramoops region: SCRATCH_ADDR (0xA0100000) + 511MB - 512KB = 0xBFF80000.
 * `fastboot oem ramoops console` stages the pram_buf at +0x40000 (0xBFFC0000, 256 KB). */
#define RAMOOPS_BASE     0xBFF80000ULL
#define RAMOOPS_SIZE     0x00080000ULL
#define RAMOOPS_CON_BASE 0xBFFC0000ULL
#define RAMOOPS_CON_SIZE 0x00040000u
#define RAMOOPS_SIG      0x43474244u /* "DBGC" */
#define RESTART_REASON_ADDR 0x0860065CULL /* MSM_SHARED_IMEM_BASE + 0x65C */
#define FASTBOOT_MODE    0x77665500u
#define PSCI_SYSTEM_RESET 0x84000009u

struct pram_buf {
	uint32_t sig;
	uint32_t offt;
	uint32_t size;
	uint8_t  data[];
};

#define KERNEL_VIRT_BASE    0xFFFFFFF004000000ULL
#define KERNEL_LINK_OFFSET  0x03000000ULL
#define PAGE_SIZE_MAX       0x4000ULL
#define NVRAM_BANK_SIZE     0x2000u
#define BOOT_LINE_LENGTH    1024u

#define MH_MAGIC_64     0xFEEDFACFu
#define LC_SEGMENT_64   0x19u
#define LC_UNIXTHREAD   0x5u

#ifndef STATE_ADDR
#define STATE_ADDR      0x9FE00000ULL
#endif
#ifndef NVRAM_ADDR
#define NVRAM_ADDR      0x9FE10000ULL
#endif

struct shim_state {
	uint32_t col, row;
};

static inline struct shim_state *
st_get(void)
{
	return (struct shim_state *)STATE_ADDR;
}

static inline uint64_t
rd_sysreg_cntfrq(void)
{
	uint64_t v;
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (v));
	return v;
}

static inline uint64_t
rd_sysreg_cntvct(void)
{
	uint64_t v;
	__asm__ volatile ("mrs %0, cntvct_el0" : "=r" (v));
	return v;
}

static inline uint64_t
rd_sysreg_mpidr(void)
{
	uint64_t v;
	__asm__ volatile ("mrs %0, mpidr_el1" : "=r" (v));
	return v;
}

static inline uint64_t
rd_sysreg_currentel(void)
{
	uint64_t v;
	__asm__ volatile ("mrs %0, CurrentEL" : "=r" (v));
	return v >> 2;
}

void *
memset(void *dst, int c, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	while (n--) {
		*d++ = (uint8_t)c;
	}
	return dst;
}

static void
s_memset(void *dst, int c, size_t n)
{
	(void)memset(dst, c, n);
}

void *
memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	while (n--) {
		*d++ = *s++;
	}
	return dst;
}

static void
s_memcpy(void *dst, const void *src, size_t n)
{
	(void)memcpy(dst, src, n);
}

static size_t
s_strlen(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

static uint32_t
be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t
be64(const uint8_t *p)
{
	return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

static int
s_starts_with(const char *s, const char *prefix)
{
	while (*prefix) {
		if (*s++ != *prefix++) {
			return 0;
		}
	}
	return 1;
}

static int
s_eq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int64_t
psci_smc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	return (int64_t)x0;
}

/* Parse /memory reg from lk2nd's FDT to find available DRAM size at XNU_PHYS_BASE */
static uint64_t
fdt_find_win_size(uint64_t fdt_pa, uint64_t *out_bank_base, uint64_t *out_bank_size,
                  uint64_t *out_bases, uint64_t *out_sizes, uint32_t *out_count)
{
	*out_bank_base = 0;
	*out_bank_size = 0;
	*out_count = 0;
	if (fdt_pa == 0) {
		return XNU_WIN_DEFAULT;
	}
	const uint8_t *f = (const uint8_t *)fdt_pa;
	if (be32(f) != 0xd00dfeedU) {
		return XNU_WIN_DEFAULT;
	}
	uint32_t off_struct = be32(f + 8);
	uint32_t off_strings = be32(f + 12);
	uint32_t sz_struct = be32(f + 36);
	const uint8_t *p = f + off_struct;
	const uint8_t *end = p + sz_struct;
	const char *strtab = (const char *)(f + off_strings);

	int depth = 0, in_mem = 0;
	uint32_t acells = 2, scells = 2;
	uint64_t best = XNU_WIN_DEFAULT;

	while (p + 4 <= end) {
		uint32_t tok = be32(p);
		p += 4;
		if (tok == 1 /* FDT_BEGIN_NODE */) {
			const char *name = (const char *)p;
			size_t nlen = s_strlen(name);
			p += (nlen + 4) & ~3u;
			depth++;
			if (depth == 2 && (s_eq(name, "memory") || s_starts_with(name, "memory@"))) {
				in_mem = 1;
			}
		} else if (tok == 2 /* FDT_END_NODE */) {
			if (depth == 2) {
				in_mem = 0;
			}
			depth--;
		} else if (tok == 3 /* FDT_PROP */) {
			if (p + 8 > end) {
				break;
			}
			uint32_t len = be32(p);
			uint32_t nameoff = be32(p + 4);
			const uint8_t *val = p + 8;
			const char *pname = strtab + nameoff;
			p += 8 + ((len + 3u) & ~3u);
			if (depth == 1 && s_eq(pname, "#address-cells") && len == 4) {
				acells = be32(val);
			} else if (depth == 1 && s_eq(pname, "#size-cells") && len == 4) {
				scells = be32(val);
			} else if (in_mem && s_eq(pname, "reg")) {
				uint32_t esz = (acells + scells) * 4u;
				for (uint32_t off = 0; esz > 0 && off + esz <= len; off += esz) {
					uint64_t b = (acells == 2) ? be64(val + off) : be32(val + off);
					uint64_t s = (scells == 2) ? be64(val + off + acells * 4u) : be32(val + off + acells * 4u);
					if (s > *out_bank_size) {
						*out_bank_base = b;
						*out_bank_size = s;
					}
					if (*out_count < 8u) {
						out_bases[*out_count] = b;
						out_sizes[*out_count] = s;
						(*out_count)++;
					}
					if (XNU_PHYS_BASE >= b && XNU_PHYS_BASE < b + s) {
						uint64_t avail = (b + s) - XNU_PHYS_BASE;
						avail &= ~0x01ffffffULL; /* 32 MiB aligned */
						if (avail > XNU_WIN_MAX) {
							avail = XNU_WIN_MAX;
						}
						if (avail >= XNU_WIN_DEFAULT) {
							best = avail;
						}
					}
				}
			}
		} else if (tok == 4 /* FDT_NOP */) {
			continue;
		} else if (tok == 9 /* FDT_END */) {
			break;
		} else {
			break;
		}
	}
	return best;
}

/* --- RGB24 framebuffer console (2x scale: 12x16 cells -> 90x120) --------- */
static const uint8_t fb24_font5x7[95][7] = {
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
	{0x04,0x04,0x04,0x04,0x04,0x00,0x04}, /* '!' */
	{0x0a,0x0a,0x00,0x00,0x00,0x00,0x00}, /* '"' */
	{0x0a,0x1f,0x0a,0x0a,0x1f,0x0a,0x00}, /* '#' */
	{0x04,0x0f,0x14,0x0e,0x05,0x1e,0x04}, /* '$' */
	{0x18,0x19,0x02,0x04,0x08,0x13,0x03}, /* '%' */
	{0x0c,0x12,0x14,0x08,0x15,0x12,0x0d}, /* '&' */
	{0x04,0x04,0x00,0x00,0x00,0x00,0x00}, /* "'" */
	{0x02,0x04,0x08,0x08,0x08,0x04,0x02}, /* '(' */
	{0x08,0x04,0x02,0x02,0x02,0x04,0x08}, /* ')' */
	{0x00,0x04,0x15,0x0e,0x15,0x04,0x00}, /* '*' */
	{0x00,0x04,0x04,0x1f,0x04,0x04,0x00}, /* '+' */
	{0x00,0x00,0x00,0x00,0x04,0x04,0x08}, /* ',' */
	{0x00,0x00,0x00,0x1f,0x00,0x00,0x00}, /* '-' */
	{0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}, /* '.' */
	{0x01,0x01,0x02,0x04,0x08,0x10,0x10}, /* '/' */
	{0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, /* '0' */
	{0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}, /* '1' */
	{0x0e,0x11,0x01,0x02,0x04,0x08,0x1f}, /* '2' */
	{0x1f,0x02,0x04,0x02,0x01,0x11,0x0e}, /* '3' */
	{0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, /* '4' */
	{0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}, /* '5' */
	{0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, /* '6' */
	{0x1f,0x01,0x02,0x04,0x08,0x08,0x08}, /* '7' */
	{0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, /* '8' */
	{0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}, /* '9' */
	{0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x00}, /* ':' */
	{0x00,0x0c,0x0c,0x00,0x0c,0x04,0x08}, /* ';' */
	{0x02,0x04,0x08,0x10,0x08,0x04,0x02}, /* '<' */
	{0x00,0x00,0x1f,0x00,0x1f,0x00,0x00}, /* '=' */
	{0x08,0x04,0x02,0x01,0x02,0x04,0x08}, /* '>' */
	{0x0e,0x11,0x01,0x02,0x04,0x00,0x04}, /* '?' */
	{0x0e,0x11,0x17,0x15,0x17,0x10,0x0e}, /* '@' */
	{0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, /* 'A' */
	{0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}, /* 'B' */
	{0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, /* 'C' */
	{0x1c,0x12,0x11,0x11,0x11,0x12,0x1c}, /* 'D' */
	{0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, /* 'E' */
	{0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}, /* 'F' */
	{0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, /* 'G' */
	{0x11,0x11,0x11,0x1f,0x11,0x11,0x11}, /* 'H' */
	{0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, /* 'I' */
	{0x07,0x02,0x02,0x02,0x02,0x12,0x0c}, /* 'J' */
	{0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* 'K' */
	{0x10,0x10,0x10,0x10,0x10,0x10,0x1f}, /* 'L' */
	{0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, /* 'M' */
	{0x11,0x11,0x19,0x15,0x13,0x11,0x11}, /* 'N' */
	{0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, /* 'O' */
	{0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}, /* 'P' */
	{0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, /* 'Q' */
	{0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}, /* 'R' */
	{0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, /* 'S' */
	{0x1f,0x04,0x04,0x04,0x04,0x04,0x04}, /* 'T' */
	{0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, /* 'U' */
	{0x11,0x11,0x11,0x11,0x11,0x0a,0x04}, /* 'V' */
	{0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, /* 'W' */
	{0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}, /* 'X' */
	{0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, /* 'Y' */
	{0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}, /* 'Z' */
	{0x0e,0x08,0x08,0x08,0x08,0x08,0x0e}, /* '[' */
	{0x10,0x10,0x08,0x04,0x02,0x01,0x01}, /* '\\' */
	{0x0e,0x02,0x02,0x02,0x02,0x02,0x0e}, /* ']' */
	{0x04,0x0a,0x11,0x00,0x00,0x00,0x00}, /* '^' */
	{0x00,0x00,0x00,0x00,0x00,0x00,0x1f}, /* '_' */
	{0x08,0x04,0x00,0x00,0x00,0x00,0x00}, /* '`' */
	{0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f}, /* 'a' */
	{0x10,0x10,0x16,0x19,0x11,0x11,0x1e}, /* 'b' */
	{0x00,0x00,0x0e,0x10,0x10,0x11,0x0e}, /* 'c' */
	{0x01,0x01,0x0d,0x13,0x11,0x11,0x0f}, /* 'd' */
	{0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e}, /* 'e' */
	{0x06,0x09,0x08,0x1c,0x08,0x08,0x08}, /* 'f' */
	{0x00,0x0f,0x11,0x11,0x0f,0x01,0x0e}, /* 'g' */
	{0x10,0x10,0x16,0x19,0x11,0x11,0x11}, /* 'h' */
	{0x04,0x00,0x0c,0x04,0x04,0x04,0x0e}, /* 'i' */
	{0x02,0x00,0x06,0x02,0x02,0x12,0x0c}, /* 'j' */
	{0x10,0x10,0x12,0x14,0x18,0x14,0x12}, /* 'k' */
	{0x0c,0x04,0x04,0x04,0x04,0x04,0x0e}, /* 'l' */
	{0x00,0x00,0x1a,0x15,0x15,0x11,0x11}, /* 'm' */
	{0x00,0x00,0x16,0x19,0x11,0x11,0x11}, /* 'n' */
	{0x00,0x00,0x0e,0x11,0x11,0x11,0x0e}, /* 'o' */
	{0x00,0x00,0x1e,0x11,0x1e,0x10,0x10}, /* 'p' */
	{0x00,0x00,0x0d,0x13,0x0f,0x01,0x01}, /* 'q' */
	{0x00,0x00,0x16,0x19,0x10,0x10,0x10}, /* 'r' */
	{0x00,0x00,0x0e,0x10,0x0e,0x01,0x1e}, /* 's' */
	{0x08,0x08,0x1c,0x08,0x08,0x09,0x06}, /* 't' */
	{0x00,0x00,0x11,0x11,0x11,0x13,0x0d}, /* 'u' */
	{0x00,0x00,0x11,0x11,0x11,0x0a,0x04}, /* 'v' */
	{0x00,0x00,0x11,0x11,0x15,0x15,0x0a}, /* 'w' */
	{0x00,0x00,0x11,0x0a,0x04,0x0a,0x11}, /* 'x' */
	{0x00,0x00,0x11,0x11,0x0f,0x01,0x0e}, /* 'y' */
	{0x00,0x00,0x1f,0x02,0x04,0x08,0x1f}, /* 'z' */
	{0x02,0x04,0x04,0x08,0x04,0x04,0x02}, /* '{' */
	{0x04,0x04,0x04,0x04,0x04,0x04,0x04}, /* '|' */
	{0x08,0x04,0x04,0x02,0x04,0x04,0x08}, /* '}' */
	{0x00,0x00,0x08,0x15,0x02,0x00,0x00}, /* '~' */
};


#define FB_SCALE 2u
#define FB_COLS  (FB_WIDTH / (6u * FB_SCALE))
#define FB_ROWS  (FB_HEIGHT / (8u * FB_SCALE))

static void
fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b)
{
	for (uint32_t yy = y; yy < y + h && yy < FB_HEIGHT; yy++) {
		volatile uint8_t *p = (volatile uint8_t *)(FB_BASE + (uint64_t)yy * FB_STRIDE + x * 3u);
		for (uint32_t xx = 0; xx < w && x + xx < FB_WIDTH; xx++) {
			p[0] = r;
			p[1] = g;
			p[2] = b;
			p += 3;
		}
	}
}

static void
fb_clear_all(void)
{
	volatile uint8_t *p = (volatile uint8_t *)FB_BASE;
	for (uint64_t i = 0; i < FB_SIZE; i++) {
		p[i] = 0;
	}
	st_get()->col = 0;
	st_get()->row = 0;
}

static void
fb_draw_char(uint32_t col, uint32_t row, char c, uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t idx = (c >= 0x20 && c <= 0x7e) ? (uint32_t)(c - 0x20) : 0;
	uint32_t x0 = col * (6u * FB_SCALE);
	uint32_t y0 = row * (8u * FB_SCALE);

	for (uint32_t gy = 0; gy < 7; gy++) {
		uint8_t bits = fb24_font5x7[idx][gy];
		for (uint32_t sy = 0; sy < FB_SCALE; sy++) {
			uint32_t y = y0 + gy * FB_SCALE + sy;
			if (y >= FB_HEIGHT) {
				return;
			}
			volatile uint8_t *line = (volatile uint8_t *)(FB_BASE + (uint64_t)y * FB_STRIDE + x0 * 3u);
			for (uint32_t gx = 0; gx < 5; gx++) {
				int on = (bits & (1u << (4 - gx))) != 0;
				for (uint32_t sx = 0; sx < FB_SCALE; sx++) {
					line[0] = on ? r : 0;
					line[1] = on ? g : 0;
					line[2] = on ? b : 0;
					line += 3;
				}
			}
		}
	}
}

static void
fb_putc_color(char c, uint8_t r, uint8_t g, uint8_t b)
{
	struct shim_state *st = st_get();
	if (c == '\n') {
		st->col = 0;
		if (++st->row >= FB_ROWS) {
			st->row = 8;
		}
		fb_fill_rect(0, st->row * (8u * FB_SCALE), FB_WIDTH, 8u * FB_SCALE, 0, 0, 0);
		return;
	}
	if (c == '\r') {
		st->col = 0;
		return;
	}
	if (st->col >= FB_COLS) {
		fb_putc_color('\n', r, g, b);
	}
	fb_draw_char(st->col++, st->row, c, r, g, b);
}

static void
fb_puts_color(const char *s, uint8_t r, uint8_t g, uint8_t b)
{
	while (*s) {
		fb_putc_color(*s++, r, g, b);
	}
}

static void
fb_puts(const char *s)
{
	fb_puts_color(s, 0xe8, 0xf0, 0xe8);
}

static void
fb_put_hex(uint64_t v)
{
	static const char hex[] = "0123456789abcdef";
	fb_puts("0x");
	int started = 0;
	for (int s = 60; s >= 0; s -= 4) {
		uint8_t d = (uint8_t)((v >> s) & 0xf);
		if (d || started || s == 0) {
			started = 1;
			fb_putc_color(hex[d], 0xa0, 0xe0, 0xff);
		}
	}
}

static void
fb_put_dec(uint64_t v)
{
	char tmp[24];
	int i = 0;
	do {
		tmp[i++] = (char)('0' + (v % 10));
		v /= 10;
	} while (v);
	while (i > 0) {
		fb_putc_color(tmp[--i], 0xff, 0xe8, 0x80);
	}
}

/* --- Minimal XNU structures ---------------------------------------------- */
struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t revision;
	uint16_t version;
	uint64_t virtBase;
	uint64_t physBase;
	uint64_t memSize;
	uint64_t topOfKernelData;
	struct boot_video video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char commandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags;
	uint64_t memSizeActual;
};

struct mach_header_64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};
struct load_command {
	uint32_t cmd, cmdsize;
};
struct segment_command_64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};

/* --- Apple device tree writer -------------------------------------------- */
struct dt_writer {
	uint8_t *base, *cur, *end;
	uint32_t *counts[16];
	int depth;
	int overflow;
};

static void
dt_begin(struct dt_writer *w, const char *name)
{
	if (w->depth >= 15 || (uint64_t)(w->end - w->cur) < 8) {
		w->overflow = 1;
		return;
	}
	if (w->depth > 0) {
		w->counts[w->depth - 1][1]++;
	}
	uint32_t *hdr = (uint32_t *)w->cur;
	hdr[0] = 0;
	hdr[1] = 0;
	w->counts[w->depth++] = hdr;
	w->cur += 8;

	/* Emit "name" property inside every node (Apple DT convention) */
	uint32_t len = (uint32_t)s_strlen(name) + 1;
	uint32_t pad = (len + 3u) & ~3u;
	if ((uint64_t)(w->end - w->cur) < 36 + pad) {
		w->overflow = 1;
		return;
	}
	s_memset(w->cur, 0, 32);
	s_memcpy(w->cur, "name", 4);
	*(uint32_t *)(w->cur + 32) = len;
	s_memset(w->cur + 36, 0, pad);
	s_memcpy(w->cur + 36, name, len);
	w->cur += 36 + pad;
	w->counts[w->depth - 1][0]++;
}

static void
dt_end(struct dt_writer *w)
{
	if (w->depth > 0) {
		w->depth--;
	}
}

static void
dt_prop(struct dt_writer *w, const char *name, const void *data, uint32_t len)
{
	uint32_t pad = (len + 3u) & ~3u;
	if (w->overflow || (uint64_t)(w->end - w->cur) < 36 + pad) {
		w->overflow = 1;
		return;
	}
	s_memset(w->cur, 0, 32);
	s_memcpy(w->cur, name, s_strlen(name));
	*(uint32_t *)(w->cur + 32) = len;
	s_memset(w->cur + 36, 0, pad);
	s_memcpy(w->cur + 36, data, len);
	w->cur += 36 + pad;
	w->counts[w->depth - 1][0]++;
}

static void dt_prop_str(struct dt_writer *w, const char *name, const char *val) {
	dt_prop(w, name, val, (uint32_t)s_strlen(val) + 1);
}
static void dt_prop_u32(struct dt_writer *w, const char *name, uint32_t val) {
	dt_prop(w, name, &val, sizeof(val));
}
static void dt_prop_u64(struct dt_writer *w, const char *name, uint64_t val) {
	dt_prop(w, name, &val, sizeof(val));
}
static void dt_prop_padded(struct dt_writer *w, const char *name, const char *val, uint32_t size) {
	uint8_t buf[64];
	s_memset(buf, 0, sizeof(buf));
	s_memcpy(buf, val, s_strlen(val));
	dt_prop(w, name, buf, size);
}

/* --- Minimal CHRP NVRAM image (IOKit requires this) ---------------------- */
static void
nvram_chrp_header(uint8_t *h, uint8_t sig, uint32_t bytes, const char *name)
{
	uint16_t blocks = (uint16_t)(bytes / 16u);
	uint16_t sum = sig;

	s_memset(h, 0, 16);
	h[0] = sig;
	h[2] = (uint8_t)blocks;
	h[3] = (uint8_t)(blocks >> 8);
	s_memcpy(h + 4, name, s_strlen(name));
	for (int i = 2; i < 16; i++) {
		sum = (uint16_t)(sum + h[i]);
	}
	while (sum > 0xffu) {
		sum = (uint16_t)((sum & 0xffu) + (sum >> 8));
	}
	h[1] = (uint8_t)sum;
}

static void
build_nvram_image(uint8_t *image)
{
	uint32_t lo = 1, hi = 0, gen = 1;

	s_memset(image, 0, NVRAM_BANK_SIZE);
	nvram_chrp_header(image, 0x5a, 0x20, "nvram");
	nvram_chrp_header(image + 0x20, 0x70, NVRAM_BANK_SIZE - 0x20, "common");
	s_memcpy(image + 20, &gen, 4);
	for (uint32_t i = 20; i < NVRAM_BANK_SIZE; i++) {
		lo = (lo + image[i]) % 65521u;
		hi = (hi + lo) % 65521u;
	}
	uint32_t adler = (hi << 16) | lo;
	s_memcpy(image + 16, &adler, 4);
}

/* --- Minimal FDT header sanity check ------------------------------------- */
static void
log_fdt_info(uint64_t fdt_pa)
{
	fb_puts("FDT: ");
	fb_put_hex(fdt_pa);
	if (fdt_pa == 0) {
		fb_puts(" (none)\n");
		return;
	}
	const uint8_t *f = (const uint8_t *)fdt_pa;
	uint32_t magic = be32(f);
	uint32_t totalsize = be32(f + 4);
	fb_puts(" magic=");
	fb_put_hex(magic);
	fb_puts(" size=");
	fb_put_dec(totalsize);
	fb_puts("\n");
}

/* --- Bare-metal crash / return reporter (MMU OFF) ------------------------ */
void
shim_report_exception(uint64_t log_pa, uint64_t log_len, uint64_t reason,
                      uint64_t esr, uint64_t elr, uint64_t far, uint64_t lr, uint64_t sp)
{
	struct shim_state *st = st_get();
	st->col = 0;
	st->row = 8;
	fb_fill_rect(0, 8 * 8 * FB_SCALE, FB_WIDTH, FB_HEIGHT - 8 * 8 * FB_SCALE, 0, 0, 0);

	fb_puts_color("!!! XNU RETURN / EARLY EXCEPTION !!!\n", 0xff, 0x50, 0x50);
	fb_puts("reason="); fb_put_dec(reason);
	fb_puts("  ESR="); fb_put_hex(esr);
	fb_puts("  ELR="); fb_put_hex(elr);
	fb_puts("\nFAR="); fb_put_hex(far);
	fb_puts("  LR="); fb_put_hex(lr);
	fb_puts("  SP="); fb_put_hex(sp);
	fb_puts("\nlog_pa="); fb_put_hex(log_pa);
	fb_puts("  log_len="); fb_put_dec(log_len);
	fb_puts("\n--- XNU log tail ---\n");

	if (log_pa != 0 && log_len > 0 && log_len < (2u << 20)) {
		const char *log = (const char *)log_pa;
		uint64_t start = log_len > 2000 ? log_len - 2000 : 0;
		for (uint64_t i = start; i < log_len; i++) {
			fb_putc_color(log[i], 0xd8, 0xe8, 0xd8);
		}
	}
	shim_flush_range(FB_BASE, FB_BASE + FB_SIZE);

	/* Mirror early exception + loader_log into lk2nd ramoops console (MMU is off). */
	struct pram_buf *rb = (struct pram_buf *)RAMOOPS_CON_BASE;
	uint32_t cap = RAMOOPS_CON_SIZE - (uint32_t)sizeof(struct pram_buf);
	uint32_t pos = 0;
	static const char hdr[] = "=== XNU EARLY EXCEPTION ===\n";
	if (reason != 0 || rb->sig != RAMOOPS_SIG || rb->size == 0 || rb->size > cap) {
		rb->sig = RAMOOPS_SIG;
		rb->offt = 0;
		for (uint32_t i = 0; hdr[i] && pos < cap; i++) {
			rb->data[pos++] = (uint8_t)hdr[i];
		}
		static const char hex[] = "0123456789abcdef";
		const char *labels[6] = { "reason=", " esr=", " elr=", " far=", " lr=", " sp=" };
		uint64_t vals[6] = { reason, esr, elr, far, lr, sp };
		for (int k = 0; k < 6; k++) {
			for (int i = 0; labels[k][i] && pos < cap; i++) {
				rb->data[pos++] = (uint8_t)labels[k][i];
			}
			for (int b = 60; b >= 0 && pos < cap; b -= 4) {
				rb->data[pos++] = (uint8_t)hex[(vals[k] >> b) & 0xf];
			}
		}
		if (pos < cap) {
			rb->data[pos++] = '\n';
		}
		if (log_pa != 0 && log_len > 0 && log_len < (2u << 20)) {
			const char *log = (const char *)log_pa;
			uint64_t avail = cap - pos;
			uint64_t start = log_len > avail ? log_len - avail : 0;
			for (uint64_t i = start; i < log_len && pos < cap; i++) {
				rb->data[pos++] = (uint8_t)log[i];
			}
		}
		rb->size = pos;
	}
	shim_flush_range(RAMOOPS_CON_BASE, RAMOOPS_CON_BASE + RAMOOPS_CON_SIZE);

	/* Pause briefly so the screen is visible, then warm-reboot into lk2nd fastboot. */
	uint64_t frq = rd_sysreg_cntfrq();
	if (frq != 0) {
		uint64_t start = rd_sysreg_cntvct();
		while ((rd_sysreg_cntvct() - start) < frq * 3ULL) {
		}
	}
	*(volatile uint32_t *)RESTART_REASON_ADDR = FASTBOOT_MODE;
	__asm__ volatile ("dsb sy" ::: "memory");
	(void)psci_smc(PSCI_SYSTEM_RESET, 0, 0, 0);
}

static int
match_magic8(const uint8_t *p, const char *m)
{
	for (int i = 0; i < 8; i++) {
		if (p[i] != (uint8_t)m[i]) {
			return 0;
		}
	}
	return 1;
}

static void
rb_put_str(struct pram_buf *rb, const char *s)
{
	while (*s && rb->size < RAMOOPS_CON_SIZE - 64u) {
		rb->data[rb->size++] = (uint8_t)*s++;
	}
}

static void
rb_put_hex(struct pram_buf *rb, uint64_t v)
{
	static const char hex[] = "0123456789abcdef";
	rb_put_str(rb, "0x");
	int started = 0;
	for (int s = 60; s >= 0; s -= 4) {
		uint8_t d = (uint8_t)((v >> s) & 0xf);
		if (d || started || s == 0) {
			started = 1;
			if (rb->size < RAMOOPS_CON_SIZE - 64u) {
				rb->data[rb->size++] = (uint8_t)hex[d];
			}
		}
	}
}

void
shim_main(uint64_t fdt_pa, uint64_t shim_pa, uint64_t payload_pa)
{
	fb_clear_all();
	/* Subtle dark-blue header bar (10 rows) + RGB swatch */
	fb_fill_rect(0, 0, FB_WIDTH, 11 * 8 * FB_SCALE, 0x0c, 0x18, 0x30);
	fb_fill_rect(FB_WIDTH - 96, 12, 24, 24, 0xff, 0x00, 0x00);
	fb_fill_rect(FB_WIDTH - 64, 12, 24, 24, 0x00, 0xff, 0x00);
	fb_fill_rect(FB_WIDTH - 32, 12, 24, 24, 0x00, 0x00, 0xff);

	fb_puts_color("hakios XNU on karatep (MSM8937 Cortex-A53)\n", 0xff, 0xff, 0xff);
	fb_puts("EL="); fb_put_dec(rd_sysreg_currentel());
	fb_puts(" MPIDR="); fb_put_hex(rd_sysreg_mpidr());
	fb_puts(" CNTFRQ="); fb_put_dec(rd_sysreg_cntfrq());
	int64_t psci_ver = psci_smc(0x84000000u, 0, 0, 0);
	fb_puts(" PSCI="); fb_put_hex((uint64_t)psci_ver);
	fb_puts("\nshim="); fb_put_hex(shim_pa);
	fb_puts(" payload="); fb_put_hex(payload_pa);
	uint64_t bank_base = 0, bank_size = 0;
	uint64_t mem_bases[8], mem_sizes[8];
	uint32_t mem_count = 0;
	uint64_t win_size = fdt_find_win_size(fdt_pa, &bank_base, &bank_size, mem_bases, mem_sizes, &mem_count);
	fb_puts(" win="); fb_put_dec(win_size >> 20); fb_puts("MB\n");
	log_fdt_info(fdt_pa);
	if (bank_size != 0) {
		fb_puts("RAM bank="); fb_put_hex(bank_base);
		fb_puts(" size="); fb_put_dec(bank_size >> 20); fb_puts("MB\n");
	}

	/* Validate appended XNUIMG01 payload */
	const uint8_t *ph = (const uint8_t *)payload_pa;
	if (!match_magic8(ph, "XNUIMG01")) {
		fb_puts_color("ERROR: missing XNUIMG01 payload magic!\n", 0xff, 0x50, 0x50);
		shim_flush_range(FB_BASE, FB_BASE + FB_SIZE);
		return;
	}
	uint64_t kern_size = *(const uint64_t *)(ph + 8);
	const uint8_t *kernel = ph + 16;
	const struct mach_header_64 *mh = (const struct mach_header_64 *)kernel;
	if (mh->magic != MH_MAGIC_64) {
		fb_puts_color("ERROR: bad MH_MAGIC_64 in payload!\n", 0xff, 0x50, 0x50);
		shim_flush_range(FB_BASE, FB_BASE + FB_SIZE);
		return;
	}
	fb_puts("XNU Mach-O size="); fb_put_dec(kern_size);
	fb_puts(" ncmds="); fb_put_dec(mh->ncmds);
	fb_puts("\n");

	/* Parse segments & entry point */
	uint64_t vm_lo = ~0ULL, vm_hi = 0, entry_va = 0;
	const uint8_t *lc_ptr = kernel + sizeof(*mh);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)lc_ptr;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
			if (sg->vmsize > 0) {
				if (sg->vmaddr < vm_lo) vm_lo = sg->vmaddr;
				if (sg->vmaddr + sg->vmsize > vm_hi) vm_hi = sg->vmaddr + sg->vmsize;
			}
		} else if (lc->cmd == LC_UNIXTHREAD) {
			/* arm_thread_state64: cmd(4) cmdsize(4) flavor(4) count(4) x[29](232) fp(8) lr(8) sp(8) pc(8) */
			entry_va = *(const uint64_t *)(lc_ptr + 16 + 32 * 8);
		}
		lc_ptr += lc->cmdsize;
	}
	if (entry_va == 0 || vm_lo < KERNEL_VIRT_BASE + KERNEL_LINK_OFFSET) {
		fb_puts_color("ERROR: invalid XNU Mach-O layout!\n", 0xff, 0x50, 0x50);
		shim_flush_range(FB_BASE, FB_BASE + FB_SIZE);
		return;
	}

	uint64_t phys_base = XNU_PHYS_BASE;
	uint64_t slide = phys_base - KERNEL_VIRT_BASE;
	uint64_t kern_lo = vm_lo + slide;
	uint64_t kern_hi = (vm_hi + slide + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);

	/* Check for optional appended APFS ramdisk ("XNURD001" + u64 len) aligned to 4K after kernel */
	uint64_t rd_off = (16ULL + kern_size + 4095ULL) & ~4095ULL;
	const uint8_t *rd_hdr = ph + rd_off;
	uint64_t rd_src_len = 0, rd_pa = 0, rd_size = 0;
	if (match_magic8(rd_hdr, "XNURD001")) {
		rd_src_len = *(const uint64_t *)(rd_hdr + 8);
		if (rd_src_len > 0 && rd_src_len < (256ULL << 20)) {
			rd_pa = kern_hi;
			rd_size = (rd_src_len + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
			s_memset((void *)rd_pa, 0, rd_size);
			s_memcpy((void *)rd_pa, rd_hdr + 16, rd_src_len);
			fb_puts("RAMDisk: "); fb_put_hex(rd_pa);
			fb_puts(" size="); fb_put_dec(rd_src_len);
			fb_puts(" ("); fb_put_dec(rd_size); fb_puts(" aligned)\n");
		}
	}

	uint64_t dt_pa = rd_size ? (rd_pa + rd_size) : kern_hi;
	uint64_t dt_max = 0x10000ULL;
	uint64_t ba_pa = dt_pa + dt_max;
	uint64_t top = ba_pa + PAGE_SIZE_MAX;

	/* Load LC_SEGMENT_64 segments */
	lc_ptr = kernel + sizeof(*mh);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)lc_ptr;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
			if (sg->vmsize > 0) {
				uint64_t dst = sg->vmaddr + slide;
				s_memset((void *)dst, 0, sg->vmsize);
				if (sg->filesize > 0) {
					s_memcpy((void *)dst, kernel + sg->fileoff, sg->filesize);
				}
			}
		}
		lc_ptr += lc->cmdsize;
	}

	/* Patch loader_stub_slot ("XNULDRST") so early exceptions jump to shim_early_exception */
	int slot_patched = 0;
	for (uint64_t *q = (uint64_t *)kern_lo; q < (uint64_t *)kern_hi; q++) {
		if (*q == 0x545352444C554E58ULL /* "XNULDRST" */) {
			q[1] = (uint64_t)&shim_early_exception;
			q[2] = 0;
			q[3] = slide;
			slot_patched = 1;
			break;
		}
	}

	fb_puts("VA "); fb_put_hex(vm_lo); fb_puts(".."); fb_put_hex(vm_hi);
	fb_puts(" -> PA "); fb_put_hex(kern_lo); fb_puts("  slot=");
	fb_put_dec((uint64_t)slot_patched);
	fb_puts("\n");

	/* Build minimal Apple-format Device Tree */
	struct dt_writer w = {
		.base = (uint8_t *)dt_pa,
		.cur = (uint8_t *)dt_pa,
		.end = (uint8_t *)dt_pa + dt_max,
		.depth = 0,
		.overflow = 0,
	};
	uint8_t seed[256];
	uint64_t rng = rd_sysreg_cntvct() ^ 0x9e3779b97f4a7c15ULL;
	for (unsigned i = 0; i < sizeof(seed); i++) {
		rng ^= (rng << 13);
		rng ^= (rng >> 7);
		rng ^= (rng << 17);
		seed[i] = (uint8_t)(rng ^ rd_sysreg_cntvct());
	}
	uint8_t *nvram_img = (uint8_t *)NVRAM_ADDR;
	build_nvram_image(nvram_img);

	uint64_t cntfrq = rd_sysreg_cntfrq();
	uint64_t ranges[3] = { 0, GIC_IO_BASE, GIC_IO_SIZE };
	uint64_t gic_reg[4] = { GICD_OFFSET, GICD_SIZE, GICC_OFFSET, GICC_SIZE };
	uint64_t panic_log_base = phys_base + win_size - PANIC_RESERVE;
	uint64_t pram_reg[2] = { panic_log_base, PANIC_LOG_SIZE };
	uint64_t fb24_prop[4] = { FB_BASE, FB_WIDTH, FB_HEIGHT, FB_STRIDE };
	uint64_t ramoops_prop[2] = { RAMOOPS_BASE, RAMOOPS_SIZE };
	uint64_t ramoops_con_prop[2] = { RAMOOPS_CON_BASE, RAMOOPS_CON_SIZE };
	uint32_t disp_size[2] = { FB_WIDTH, FB_HEIGHT };
	uint8_t zero16[16];
	s_memset(zero16, 0, sizeof(zero16));
	s_memset((void *)panic_log_base, 0, PANIC_LOG_SIZE);
	{
		struct pram_buf *rb = (struct pram_buf *)RAMOOPS_CON_BASE;
		static const char boot_hdr[] = "=== hakios XNU boot (karatep) ===\n";
		rb->sig = RAMOOPS_SIG;
		rb->offt = 0;
		uint32_t n = 0;
		while (boot_hdr[n]) {
			rb->data[n] = (uint8_t)boot_hdr[n];
			n++;
		}
		rb->size = n;
		for (uint32_t i = 0; i < mem_count; i++) {
			rb_put_str(rb, "shim: /memory bank ");
			rb_put_hex(rb, mem_bases[i]);
			rb_put_str(rb, " size ");
			rb_put_hex(rb, mem_sizes[i]);
			rb_put_str(rb, "\n");
		}
		shim_flush_range(RAMOOPS_CON_BASE, RAMOOPS_CON_BASE + sizeof(struct pram_buf) + rb->size + 64ULL);
	}

	dt_begin(&w, "device-tree");
	dt_prop_str(&w, "model", "iPhone10,6");
	dt_prop_str(&w, "compatible", "N102AP");
	dt_prop_str(&w, "target-type", "D22");
	dt_prop_str(&w, "platform-name", "t8015");
	dt_prop_padded(&w, "serial-number", "KARATEP00001", 32);
	dt_prop_padded(&w, "mlb-serial-number", "KARATEPMLB0000001", 32);
	dt_prop_padded(&w, "model-number", "MQAC2", 32);
	dt_prop_padded(&w, "region-info", "LL/A", 32);
	dt_prop_padded(&w, "regulatory-model-number", "A1865", 32);
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "chosen");
	dt_prop(&w, "random-seed", seed, sizeof(seed));
	dt_prop_u64(&w, "dram-base", phys_base);
	dt_prop_u64(&w, "dram-size", win_size);
	dt_prop_u32(&w, "debug-enabled", 1);
	dt_prop_u32(&w, "display-scale", 3);
	dt_prop(&w, "display-size", disp_size, sizeof(disp_size));
	dt_prop_u32(&w, "display-rotation", 0);
	dt_prop_str(&w, "psci-method", "smc");
	dt_prop_str(&w, "darwin-board", "karatep");
	dt_prop(&w, "hakios,fb24", fb24_prop, sizeof(fb24_prop));
	if (phys_base <= RAMOOPS_BASE && RAMOOPS_BASE + RAMOOPS_SIZE <= phys_base + win_size - PANIC_RESERVE) {
		dt_prop(&w, "hakios,ramoops", ramoops_prop, sizeof(ramoops_prop));
	}
	dt_prop(&w, "hakios,ramoops-con", ramoops_con_prop, sizeof(ramoops_con_prop));
	dt_prop_u64(&w, "unique-chip-id", 0x004b415241544550ULL);
	dt_prop_u32(&w, "chip-id", 0x8015);
	dt_prop_u32(&w, "board-id", 0x06);
	dt_prop(&w, "software-behavior", zero16, sizeof(zero16));
	dt_prop_str(&w, "firmware-version", "hakios-lk2nd-karatep");
	dt_prop_u32(&w, "certificate-production-status", 0);
	dt_prop_u32(&w, "certificate-security-mode", 1);
	dt_prop_u32(&w, "effective-production-status-ap", 0);
	dt_prop_u32(&w, "effective-security-mode-ap", 1);
	dt_prop_u32(&w, "effective-security-mode-sep", 1);
	dt_prop_u32(&w, "secure-boot", 1);
	dt_prop_str(&w, "crypto-hash-method", "sha2-384");
	dt_prop_u32(&w, "security-domain", 1);
	dt_prop_u32(&w, "production-cert", 1);
	dt_prop_u32(&w, "development-cert", 0);
	dt_prop_u32(&w, "embedded-panic-log-size", PANIC_LOG_SIZE);
	dt_prop_u32(&w, "nvram-bank-size", NVRAM_BANK_SIZE);
	dt_prop_u32(&w, "nvram-bank-count", 1);
	dt_prop_u32(&w, "nvram-current-bank", 0);
	dt_prop(&w, "nvram-proxy-data", nvram_img, NVRAM_BANK_SIZE);
	dt_begin(&w, "manifest-properties");
	dt_end(&w);
	dt_begin(&w, "memory-map");
	if (rd_size != 0) {
		uint64_t rd_prop[2] = { rd_pa, rd_size };
		dt_prop(&w, "RAMDisk", rd_prop, sizeof(rd_prop));
	}
	dt_end(&w);
	dt_end(&w);

	dt_begin(&w, "defaults");
	dt_prop_u32(&w, "kern.vm_compressor", 2);
	/* No effaceable storage: keybagd reads /private/var/keybags/systembag.kb as a plain plist. */
	dt_prop_u32(&w, "no-effaceable-storage", 1);
	dt_end(&w);

	dt_begin(&w, "product");
	/* MobileGestalt expects 8 bytes for /product/display-corner-radius. */
	dt_prop_u64(&w, "display-corner-radius", 0);
	/* Keep display sRGB (matches 8-bit fb24 panel; avoids P3/10-bit surfaces per ios-topaz). */
	dt_prop_str(&w, "artwork-display-gamut", "sRGB");
	dt_begin(&w, "haptics");
	dt_end(&w);
	dt_end(&w);

	dt_begin(&w, "buttons");
	dt_prop_u32(&w, "home-button-type", 2);
	dt_prop_u32(&w, "opposed-power-vol-buttons", 1);
	dt_end(&w);

	dt_begin(&w, "options");
	dt_end(&w);

	dt_begin(&w, "pram");
	dt_prop(&w, "reg", pram_reg, sizeof(pram_reg));
	dt_end(&w);

	/* All 8 Cortex-A53 cores on MSM8937: cluster 1 (0x100..0x103, 1.4 GHz) and cluster 0 (0x000..0x003, 1.1 GHz).
	 * Boot core MUST be listed first as cpu0 ("running"); others are started via PSCI CPU_ON ("waiting"). */
	uint32_t boot_mpidr = (uint32_t)(rd_sysreg_mpidr() & 0xffffffu);
	static const uint32_t all_mpidrs[8] = { 0x100, 0x101, 0x102, 0x103, 0x000, 0x001, 0x002, 0x003 };
	uint32_t ordered[8];
	int ncpus = 0;
	ordered[ncpus++] = boot_mpidr;
	for (int i = 0; i < 8; i++) {
		if (all_mpidrs[i] != boot_mpidr && ncpus < 8) {
			ordered[ncpus++] = all_mpidrs[i];
		}
	}
	fb_puts("SMP: "); fb_put_dec((uint64_t)ncpus);
	fb_puts("x A53  boot="); fb_put_hex(boot_mpidr);
	fb_puts("\n");

	dt_begin(&w, "cpus");
	for (int i = 0; i < ncpus; i++) {
		char cname[5] = { 'c', 'p', 'u', (char)('0' + i), 0 };
		dt_begin(&w, cname);
		dt_prop_str(&w, "device_type", "cpu");
		dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
		dt_prop_u32(&w, "reg", ordered[i]);
		dt_prop_u32(&w, "cpu-id", (uint32_t)i);
		dt_prop_u64(&w, "timebase-frequency", cntfrq);
		dt_prop_u64(&w, "fixed-frequency", cntfrq);
		dt_prop_u64(&w, "clock-frequency", (ordered[i] & 0x100u) ? 1401000000ULL : 1094400000ULL);
		dt_prop_u64(&w, "bus-frequency", 100000000ULL);
		dt_prop_u64(&w, "memory-frequency", 100000000ULL);
		dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
		dt_prop_u32(&w, "cluster-type", (ordered[i] & 0x100u) ? 'P' : 'E');
		dt_end(&w);
	}
	dt_end(&w);

	dt_begin(&w, "arm-io");
	dt_prop_str(&w, "device_type", "karatep");
	dt_prop_str(&w, "soc-generation", "H10");
	dt_prop(&w, "ranges", ranges, sizeof(ranges));
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);
	dt_begin(&w, "gic");
	dt_prop_str(&w, "device_type", "interrupt-controller");
	dt_prop_str(&w, "compatible", "qcom,msm-qgic2");
	dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	dt_prop_u32(&w, "vtimer-intid", 20);
	dt_end(&w);
	/* No PMU hardware watchdog: watchdogd checks /arm-io/wdt/no-pmu or traps (per ios-topaz). */
	dt_begin(&w, "wdt");
	dt_prop_u32(&w, "no-pmu", 1);
	dt_end(&w);
	dt_end(&w);

	dt_end(&w);

	if (w.overflow) {
		fb_puts_color("ERROR: Apple DT overflow!\n", 0xff, 0x50, 0x50);
		shim_flush_range(FB_BASE, FB_BASE + FB_SIZE);
		return;
	}
	uint32_t dt_len = (uint32_t)(w.cur - w.base);

	/* Fill boot_args (leave video.v_baseAddr=0 so video_console ignores RGB24; hakios_fb24 owns it) */
	struct boot_args *ba = (struct boot_args *)ba_pa;
	s_memset(ba, 0, PAGE_SIZE_MAX);
	ba->revision = 2;
	ba->version = 2;
	ba->virtBase = KERNEL_VIRT_BASE;
	ba->physBase = phys_base;
	ba->memSize = win_size - PANIC_RESERVE;
	ba->memSizeActual = win_size - PANIC_RESERVE;
	ba->topOfKernelData = top;
	ba->deviceTreeP = dt_pa - slide;
	ba->deviceTreeLength = dt_len;
	if (rd_size != 0) {
		static const char cmdline_rd[] = "debug=0x8 cpus=8 rd=md0 -v tb24=0 sdhci_msm=1 touchscreen=1 panic_fastboot=1 fbwidth=1242 fbheight=2208 wdt_test=no_user_checkin thid_should_crash=0 launchd_missing_exec_no_panic=1 applog_name=backboardd,SpringBoard";
		s_memcpy(ba->commandLine, cmdline_rd, sizeof(cmdline_rd));
	} else {
		static const char cmdline_no_rd[] = "debug=0x8 cpus=8 -v tb24=0 sdhci_msm=1 panic_fastboot=1";
		s_memcpy(ba->commandLine, cmdline_no_rd, sizeof(cmdline_no_rd));
	}

	fb_puts("DT="); fb_put_dec(dt_len);
	fb_puts(" ba="); fb_put_hex(ba_pa);
	fb_puts(" entry="); fb_put_hex(entry_va + slide);
	fb_puts("\n");

	/* Advance console cursor below header area */
	st_get()->row = 11;
	st_get()->col = 0;

	shim_flush_range(FB_BASE, FB_BASE + FB_SIZE);
	shim_flush_range(phys_base, top);
	shim_flush_range(panic_log_base, panic_log_base + PANIC_LOG_SIZE);
	shim_flush_range(shim_pa, shim_pa + 0x10000ULL);
	shim_jump_xnu(entry_va + slide, ba_pa);
}
