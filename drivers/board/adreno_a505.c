/*
 * Adreno 505 (MSM8937) persistent GPU driver backing HakiosGPU (BoardGPU.cpp).
 *
 * Included from karatep_sdhci.c so it reuses the verified a5xx clock/GDSC,
 * firmware (karatep_a5xx_fw.h), PM4 packet helpers, and register definitions
 * without altering kernel/patches/0001-build.patch.
 *
 * Enabled only when boot-arg adreno_a505=1 is passed (mutually exclusive with
 * the bring-up probe boot-arg a5xx=N). Brings up OXILI/BIMC clocks, Stage-1
 * 3-level 4 KB SMMUv2 context bank 0 (stream 0), permanent kernel VA mappings
 * for the ring buffer / PM4 / PFP / scratch page, runs CP_ME_INIT + non-secure
 * CP_MEM_WRITE self-test, and starts HakiosGPU.
 *
 * Hardware parameters verified from:
 *   - torvalds/linux a5xx_catalog.c: revn=505, chip_id=0x05000500, gmem=0x22000
 *   - mesa freedreno_devices.py: GPUId(505), highest_bank_bit=14
 *   - msm8937.dtsi: max OPP 450 MHz, iommus=<&adreno_smmu 0>
 */

extern boolean_t pmap_valid_page(ppnum_t pn);
extern uint32_t gpu_va;
extern uint32_t gpu_log;
extern void HakiosGPUStart(void);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);

#define A505_GPU_ID                     505u
#define A505_CHIP_ID                    0x05000500ull
#define A505_GMEM_BASE                  0x00100000ull
#define A505_GMEM_SIZE                  0x00022000ull   /* SZ_128K + SZ_8K */
#define A505_MAX_FREQ_HZ                450000000ull
#define A505_HIGHEST_BANK_BIT           14u
#define A505_UCHE_TRAP_BASE             0x0001ffffffff0000ull

#define A505_HLSQ_DBG_ECO_CNTL          (0x0e04u * 4u)
#define A505_RBBM_INT_CLEAR_CMD         (0x0037u * 4u)
#define A505_CP_INTERRUPT_STATUS        (0x0b18u * 4u)
#define A505_CP_IB1_BASE                (0x0b1fu * 4u)
#define A505_CP_IB1_BASE_HI             (0x0b20u * 4u)
#define A505_CP_IB1_BUFSZ               (0x0b21u * 4u)
#define A505_CP_IB2_BASE                (0x0b22u * 4u)
#define A505_CP_IB2_BASE_HI             (0x0b23u * 4u)
#define A505_CP_IB2_BUFSZ               (0x0b24u * 4u)
#define A505_REG_CP_SCRATCH_REG2        0x0b7au         /* CP_SCRATCH(2) */
#define A505_REG_ALWAYSON_LO            0x04d2u         /* RBBM_ALWAYSON_COUNTER_LO */
#define A505_CP_REG_TO_MEM              0x3eu
#define A505_CP_INDIRECT_BUFFER         0x3fu

#define A505_GCC_GPLL0_MODE             0x21000u
#define A505_GCC_GPLL0_ACTIVE           (1u << 30)      /* msm8937_clock_override() */
#define A505_GCC_APCS_GPLL_ENA_VOTE     0x45000u
#define A505_GCC_GFX3D_CFG_RCGR         0x59004u        /* gcc_gfx3d_map: P_XO=0, P_GPLL0=1 */
#define A505_GCC_RCG_UPDATE             (1u << 0)
#define A505_GCC_RCG_SRC_SEL_MASK       (0x7u << 8)
#define A505_GCC_RCG_SRC_DIV_MASK       0x1fu

#define A505_RING_WORDS                 8192u           /* 32 KB: A5XX_CP_RB_CNTL_32K_NO_UPDATE */
#define A505_VA_RB                      0x01000000ull   /* 8 pages = 32 KB */
#define A505_VA_PM4                     0x01008000ull   /* 5 pages = 20 KB (RO) */
#define A505_VA_PFP                     0x01010000ull   /* 4 pages = 16 KB (RO) */
#define A505_VA_SCRATCH                 0x01018000ull   /* 1 page: fence@0, times@0x100 */
#define A505_TIMES_AT                   0x100u
#define A505_TIMES                      128u            /* 128 * 16 = 2048 B, fits in 4 KB page */

#define A505_VA_START                   0x02000000ull
#define A505_VA_SIZE                    0x7e000000ull   /* 0x02000000..0x7fffffff */
#define A505_VA_GRANULE                 0x10000ull
#define A505_SPACE_TABLES               1024u           /* up to ~2 GiB mapped pages */
#define A505_PTE_ADDRESS                0x0000fffffffff000ull

struct a505_space {
	uint32_t table_count;
	uint64_t *root;
	struct {
		uint64_t phys;
		uint64_t *table;
		bool changed;
	} tables[A505_SPACE_TABLES];
	uint64_t *last_entry, *last_table;
	uint32_t last_changed;
};

struct a505_range {
	uint64_t start, size;
};

static bool a505_is_ready;
static vm_offset_t a505_gcc_va;
static vm_offset_t a505_smmu_va;
static vm_offset_t a505_gpu_va;
static uint32_t a505_gr1_off;
static uint32_t a505_cb0_off;

static vm_offset_t a505_rb_va;
static vm_offset_t a505_pm4_va;
static vm_offset_t a505_pfp_va;
static vm_offset_t a505_scratch_va;

static uint32_t a505_ring_at;
static uint32_t a505_fence;
static uint32_t a505_timed;
static uint64_t a505_ticks;
static uint32_t a505_timed_count;
static uint32_t a505_timed_by[7];

static struct a505_space a505_space;
static struct a505_range a505_free[1024];
static unsigned a505_free_count;
static uint64_t a505_va_used;
static uint32_t a505_va_live;
static unsigned a505_va_holes;
static uint64_t a505_va_lost;
static uint32_t a505_va_refused;
static unsigned a505_unmanaged_said;

static uint64_t *
a505_space_new_table(struct a505_space *space)
{
	static vm_offset_t spare;
	static unsigned spare_left;
	uint64_t *table;

	if (space->table_count == A505_SPACE_TABLES) {
		return NULL;
	}
	if (spare_left == 0) {
		if (kmem_alloc(kernel_map, &spare, PAGE_SIZE,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return NULL;
		}
		spare_left = (unsigned)(PAGE_SIZE / 4096u);
	}
	table = (uint64_t *)(spare + PAGE_SIZE - 4096u * spare_left--);
	space->tables[space->table_count].phys = kvtophys((vm_offset_t)table);
	space->tables[space->table_count].changed = true;
	space->tables[space->table_count++].table = table;
	return table;
}

static void
a505_space_changed(struct a505_space *space, const uint64_t *entry)
{
	if (space->table_count == 0) {
		return;
	}
	if ((uintptr_t)entry - (uintptr_t)space->tables[space->last_changed].table < 4096u) {
		space->tables[space->last_changed].changed = true;
		return;
	}
	for (uint32_t i = space->table_count; i-- > 0;) {
		if ((uintptr_t)entry - (uintptr_t)space->tables[i].table < 4096u) {
			space->tables[i].changed = true;
			space->last_changed = i;
			return;
		}
	}
}

static void
a505_space_commit(struct a505_space *space)
{
	bool any = false;

	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].changed) {
			hakios_cache_flush((uintptr_t)space->tables[i].table,
			    (uintptr_t)space->tables[i].table + 4096u);
			space->tables[i].changed = false;
			any = true;
		}
	}
	if (any) {
		hakios_barrier();
	}
}

static uint64_t *
a505_space_next(struct a505_space *space, uint64_t *entry, bool make)
{
	uint64_t *table;

	if (*entry & 1ull) {
		uint64_t target = *entry & A505_PTE_ADDRESS;
		for (uint32_t i = 0; i < space->table_count; i++) {
			if (space->tables[i].phys == target) {
				return space->tables[i].table;
			}
		}
		return NULL;
	}
	if (!make) {
		return NULL;
	}
	table = a505_space_new_table(space);
	if (table != NULL) {
		*entry = kvtophys((vm_offset_t)table) | A5XX_PTE_TABLE;
		a505_space_changed(space, entry);
	}
	return table;
}

static bool
a505_space_map(struct a505_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	bool unmap = (phys == 0 && attributes == 0);
	uint64_t *level2, *level3;

	if ((address >> 39) != 0) {
		return false;
	}
	if (space->root == NULL && (unmap || (space->root = a505_space_new_table(space)) == NULL)) {
		return unmap;
	}
	level2 = a505_space_next(space, &space->root[(address >> 30) & 0x1ffu], !unmap);
	if (level2 == NULL) {
		return unmap;
	}
	uint64_t *l2_entry = &level2[(address >> 21) & 0x1ffu];
	if (space->last_entry == l2_entry) {
		level3 = space->last_table;
	} else {
		level3 = a505_space_next(space, l2_entry, !unmap);
		space->last_entry = l2_entry;
		space->last_table = level3;
	}
	if (level3 == NULL) {
		space->last_entry = NULL;
		return unmap;
	}
	level3[(address >> 12) & 0x1ffu] = unmap ? 0ull : (phys | attributes | A5XX_PTE_PAGE);
	a505_space_changed(space, level3);
	return true;
}

static uint64_t
a505_address_span(uint64_t size)
{
	uint64_t span = (size + (A505_VA_GRANULE - 1ull)) & ~(A505_VA_GRANULE - 1ull);

	return gpu_va >= 2 ? span + A505_VA_GRANULE : span;
}

static void
a505_ring_put(uint32_t word)
{
	((uint32_t *)a505_rb_va)[a505_ring_at] = word;
	a505_ring_at = (a505_ring_at + 1u) & (A505_RING_WORDS - 1u);
}

static void
a505_ring_flush(uint32_t start)
{
	uint32_t rb_bytes = A505_RING_WORDS * 4u;

	if (a505_ring_at >= start) {
		uint32_t end = a505_ring_at * 4u + 64u;
		if (end > rb_bytes) {
			end = rb_bytes;
		}
		hakios_cache_clean(a505_rb_va + start * 4u, a505_rb_va + end);
	} else {
		hakios_cache_clean(a505_rb_va + start * 4u, a505_rb_va + rb_bytes);
		if (a505_ring_at != 0) {
			uint32_t end = a505_ring_at * 4u + 64u;
			if (end > rb_bytes) {
				end = rb_bytes;
			}
			hakios_cache_clean(a505_rb_va, a505_rb_va + end);
		}
	}
	hakios_barrier();
	mmio_w32(a505_gpu_va, A5XX_CP_RB_WPTR, a505_ring_at);
	hakios_barrier();
}

static void
a505_ring_time(uint32_t fence, uint32_t end)
{
	uint64_t dst = A505_VA_SCRATCH + A505_TIMES_AT + 16ull * (fence % A505_TIMES) + 8ull * end;

	a505_ring_put(a5xx_pkt7(A505_CP_REG_TO_MEM, 3));
	a505_ring_put(A505_REG_ALWAYSON_LO | (2u << 18) | (1u << 30));
	a505_ring_put((uint32_t)(dst & 0xffffffffu));
	a505_ring_put((uint32_t)(dst >> 32));
}

static void
a505_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(a505_scratch_va + A505_TIMES_AT);
	uint32_t done;

	hakios_cache_invalidate(a505_scratch_va, a505_scratch_va + 4096u);
	done = *(volatile uint32_t *)a505_scratch_va;
	if (done - a505_timed > A505_TIMES) {
		a505_timed = done - A505_TIMES;
	}
	while (a505_timed != done) {
		uint32_t slot = ++a505_timed % A505_TIMES;
		uint64_t t0 = times[2 * slot];
		uint64_t t1 = times[2 * slot + 1];

		if (a505_timed != 0 && t1 > t0) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };
			uint64_t ticks = t1 - t0;
			unsigned by = 0;

			if (gpu_log) {
				hakios_tl("tl: q %u took %llu from %llu\n", a505_timed,
				    (unsigned long long)(ticks * 10 / 192), (unsigned long long)(t0 * 10 / 192));
			}
			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			a505_timed_by[by]++;
			a505_ticks += ticks;
			a505_timed_count++;
		}
	}
}

bool hakios_a505_ready(void);
bool hakios_a505_parameter(uint32_t which, uint64_t *value);
uint64_t hakios_a505_address(uint64_t size);
void hakios_a505_address_free(uint64_t address, uint64_t size);
void hakios_a505_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes,
    unsigned *most, uint64_t *lost, uint32_t *refused);
bool hakios_a505_map(uint64_t address, uint64_t phys, bool read_only);
void hakios_a505_mapped(void);
bool hakios_a505_unmap(uint64_t address, uint64_t size);
void hakios_a505_to_memory(void *start, uint64_t size);
bool hakios_a505_done(uint32_t fence);
uint32_t hakios_a505_last(void);
void hakios_a505_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7]);
uint32_t hakios_a505_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count);
void hakios_a505_ib(uint64_t ib[2]);
void hakios_a505_report(const char *why);
bool hakios_a505_recover(void);
void hakios_a505_stop(void);
void hakios_a505_quiesce(void);
void hakios_a505_init(void);

bool
hakios_a505_ready(void)
{
	return a505_is_ready;
}

bool
hakios_a505_parameter(uint32_t which, uint64_t *value)
{
	switch (which) {
	case 0x01:                              /* MSM_PARAM_GPU_ID */
		*value = A505_GPU_ID;
		return true;
	case 0x02:                              /* MSM_PARAM_GMEM_SIZE */
		*value = A505_GMEM_SIZE;
		return true;
	case 0x03:                              /* MSM_PARAM_CHIP_ID */
		*value = A505_CHIP_ID;
		return true;
	case 0x04:                              /* MSM_PARAM_MAX_FREQ */
		*value = A505_MAX_FREQ_HZ;
		return true;
	case 0x05:                              /* MSM_PARAM_TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x06:                              /* MSM_PARAM_GMEM_BASE */
		*value = A505_GMEM_BASE;
		return true;
	case 0x07:                              /* MSM_PARAM_PRIORITIES */
		*value = 1;
		return true;
	case 0x08:                              /* MSM_PARAM_PP_PGTABLE */
	case 0x09:                              /* MSM_PARAM_FAULTS */
	case 0x0a:                              /* MSM_PARAM_SUSPENDS */
	case 0x11:                              /* MSM_PARAM_RAYTRACING */
	case 0x12:                              /* MSM_PARAM_UBWC_SWIZZLE */
	case 0x13:                              /* MSM_PARAM_MACROTILE_MODE */
		*value = 0;
		return true;
	case 0x10:                              /* MSM_PARAM_HIGHEST_BANK_BIT */
		*value = A505_HIGHEST_BANK_BIT;
		return true;
	case 0x14:                              /* MSM_PARAM_UCHE_TRAP_BASE */
		*value = A505_UCHE_TRAP_BASE;
		return true;
	case 0x0e:                              /* MSM_PARAM_VA_START */
	case 0x0f:                              /* MSM_PARAM_VA_SIZE */
		if (gpu_va == 0) {
			return false;
		}
		*value = (which == 0x0e) ? A505_VA_START : A505_VA_SIZE;
		return true;
	default:
		return false;
	}
}

uint64_t
hakios_a505_address(uint64_t size)
{
	if (size == 0 || size > UINT64_MAX - 2 * A505_VA_GRANULE) {
		a505_va_refused++;
		return 0;
	}
	size = a505_address_span(size);
	for (unsigned i = 0; i < a505_free_count; i++) {
		if (a505_free[i].size >= size) {
			uint64_t address = a505_free[i].start;

			a505_free[i].start += size;
			a505_free[i].size -= size;
			if (a505_free[i].size == 0) {
				memmove(&a505_free[i], &a505_free[i + 1],
				    (--a505_free_count - i) * sizeof(a505_free[0]));
			}
			a505_va_used += size;
			a505_va_live++;
			return address;
		}
	}
	a505_va_refused++;
	return 0;
}

void
hakios_a505_address_free(uint64_t address, uint64_t size)
{
	unsigned at;

	size = a505_address_span(size);
	for (at = 0; at < a505_free_count && a505_free[at].start < address; at++) {
	}
	if ((at > 0 && a505_free[at - 1].start + a505_free[at - 1].size > address) ||
	    (at < a505_free_count && address + size > a505_free[at].start)) {
		char line[128];
		snprintf(line, sizeof(line), "a505: VA %#llx (%#llx B) already free\n",
		    (unsigned long long)address, (unsigned long long)size);
		klog_msg(line);
		return;
	}
	a505_va_used -= size;
	a505_va_live--;
	if (at > 0 && a505_free[at - 1].start + a505_free[at - 1].size == address) {
		a505_free[at - 1].size += size;
		if (at < a505_free_count && address + size == a505_free[at].start) {
			a505_free[at - 1].size += a505_free[at].size;
			memmove(&a505_free[at], &a505_free[at + 1],
			    (--a505_free_count - at) * sizeof(a505_free[0]));
		}
	} else if (at < a505_free_count && address + size == a505_free[at].start) {
		a505_free[at].start = address;
		a505_free[at].size += size;
	} else if (a505_free_count < sizeof(a505_free) / sizeof(a505_free[0])) {
		memmove(&a505_free[at + 1], &a505_free[at],
		    (a505_free_count++ - at) * sizeof(a505_free[0]));
		a505_free[at].start = address;
		a505_free[at].size = size;
	} else {
		a505_va_lost += size;
	}
	if (a505_free_count > a505_va_holes) {
		a505_va_holes = a505_free_count;
	}
}

void
hakios_a505_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes,
    unsigned *most, uint64_t *lost, uint32_t *refused)
{
	*largest = 0;
	for (unsigned i = 0; i < a505_free_count; i++) {
		if (a505_free[i].size > *largest) {
			*largest = a505_free[i].size;
		}
	}
	*used = a505_va_used;
	*live = a505_va_live;
	*holes = a505_free_count;
	*most = a505_va_holes;
	*lost = a505_va_lost;
	*refused = a505_va_refused;
}

bool
hakios_a505_map(uint64_t address, uint64_t phys, bool read_only)
{
	if (a505_unmanaged_said < 8 && !pmap_valid_page((ppnum_t)(phys >> PAGE_SHIFT))) {
		char line[128];
		a505_unmanaged_said++;
		snprintf(line, sizeof(line), "a505: gpu %#llx -> %#llx%s (unmanaged)\n",
		    (unsigned long long)address, (unsigned long long)phys, read_only ? " ro" : "");
		klog_msg(line);
	}
	return a505_space_map(&a505_space, address, phys,
	    read_only ? A5XX_PTE_CORE_RO : A5XX_PTE_CORE);
}

void
hakios_a505_mapped(void)
{
	a505_space_commit(&a505_space);
}

bool
hakios_a505_unmap(uint64_t address, uint64_t size)
{
	for (uint64_t off = 0; off < size; off += 4096u) {
		(void)a505_space_map(&a505_space, address + off, 0, 0);
	}
	a505_space_commit(&a505_space);
	if (!a505_is_ready) {
		return true;
	}
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TLBIASID, 0u);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TLBSYNC, 1u);
	uint64_t until = cntvct_deadline_ms(10u);
	while ((mmio_r32(a505_smmu_va, a505_cb0_off + SMMU_CB_TLBSTATUS) & 1u) != 0u) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			klog_msg("a505: SMMU TLBSYNC timeout on unmap\n");
			return false;
		}
		__asm__ volatile ("yield");
	}
	return true;
}

void
hakios_a505_to_memory(void *start, uint64_t size)
{
	if (start != NULL && size != 0) {
		hakios_cache_flush((uintptr_t)start, (uintptr_t)start + (uintptr_t)size);
	}
	hakios_barrier();
}

bool
hakios_a505_done(uint32_t fence)
{
	volatile uint32_t *word = (volatile uint32_t *)a505_scratch_va;

	if (a505_scratch_va == 0) {
		return false;
	}
	hakios_cache_invalidate((uintptr_t)word, (uintptr_t)word + 64u);
	return (int32_t)(*word - fence) >= 0;
}

uint32_t
hakios_a505_last(void)
{
	return a505_fence;
}

void
hakios_a505_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	a505_times();
	*microseconds = a505_ticks * 10 / 192;
	*submissions = a505_timed_count;
	memcpy(by, a505_timed_by, sizeof(a505_timed_by));
	bzero(a505_timed_by, sizeof(a505_timed_by));
	a505_ticks = 0;
	a505_timed_count = 0;
}

uint32_t
hakios_a505_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted, room = 0, start;

	if (!a505_is_ready || count == 0 || count > A505_RING_WORDS / 4u) {
		return 0;
	}
	wanted = 24u + 4u * count;
	uint64_t until = cntvct_deadline_ms(2000u);
	for (;;) {
		uint32_t rptr = mmio_r32(a505_gpu_va, A5XX_CP_RB_RPTR);
		room = (rptr + A505_RING_WORDS - a505_ring_at - 1u) & (A505_RING_WORDS - 1u);
		if (room >= wanted) {
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			return 0;
		}
		__asm__ volatile ("yield");
	}
	a505_times();
	if (++a505_fence == 0) {
		a505_fence = 1;
	}
	start = a505_ring_at;
	a505_ring_time(a505_fence, 0u);
	for (uint32_t i = 0; i < count; i++) {
		a505_ring_put(a5xx_pkt7(A505_CP_INDIRECT_BUFFER, 3));
		a505_ring_put((uint32_t)(addresses[i] & 0xffffffffu));
		a505_ring_put((uint32_t)(addresses[i] >> 32));
		a505_ring_put(words[i] & 0xfffffu);
	}
	a505_ring_put(a5xx_pkt7(A5XX_CP_SET_RENDER_MODE, 5));
	a505_ring_put(0u);
	a505_ring_put(0u);
	a505_ring_put(0u);
	a505_ring_put(0u);
	a505_ring_put(0u);
	a505_ring_time(a505_fence, 1u);
	a505_ring_put(a5xx_pkt4(A505_REG_CP_SCRATCH_REG2, 1));
	a505_ring_put(a505_fence);
	a505_ring_put(a5xx_pkt7(A5XX_CP_EVENT_WRITE, 4));
	a505_ring_put(A5XX_EVENT_CACHE_FLUSH_TS);
	a505_ring_put((uint32_t)(A505_VA_SCRATCH & 0xffffffffu));
	a505_ring_put((uint32_t)(A505_VA_SCRATCH >> 32));
	a505_ring_put(a505_fence);
	a505_ring_flush(start);
	return a505_fence;
}

void
hakios_a505_ib(uint64_t ib[2])
{
	if (!a505_is_ready) {
		ib[0] = ib[1] = 0;
		return;
	}
	ib[0] = mmio_r32(a505_gpu_va, A505_CP_IB1_BUFSZ) != 0 ?
	    (((uint64_t)mmio_r32(a505_gpu_va, A505_CP_IB1_BASE_HI) << 32) |
	        mmio_r32(a505_gpu_va, A505_CP_IB1_BASE)) : 0;
	ib[1] = mmio_r32(a505_gpu_va, A505_CP_IB2_BUFSZ) != 0 ?
	    (((uint64_t)mmio_r32(a505_gpu_va, A505_CP_IB2_BASE_HI) << 32) |
	        mmio_r32(a505_gpu_va, A505_CP_IB2_BASE)) : 0;
}

void
hakios_a505_report(const char *why)
{
	char line[220];

	if (!a505_is_ready) {
		return;
	}
	uint32_t done = 0;
	if (a505_scratch_va != 0) {
		hakios_cache_invalidate(a505_scratch_va, a505_scratch_va + 64u);
		done = *(volatile uint32_t *)a505_scratch_va;
	}
	snprintf(line, sizeof(line),
	    "a505: gpu: %s: fence=%u done=%u rptr=%u wptr=%u st=0x%08x int0=0x%08x cpint=0x%08x hwf=0x%08x prot=0x%08x\n",
	    why, a505_fence, done,
	    mmio_r32(a505_gpu_va, A5XX_CP_RB_RPTR), a505_ring_at,
	    mmio_r32(a505_gpu_va, A5XX_RBBM_STATUS),
	    mmio_r32(a505_gpu_va, A5XX_RBBM_INT_0_STATUS),
	    mmio_r32(a505_gpu_va, A505_CP_INTERRUPT_STATUS),
	    mmio_r32(a505_gpu_va, A5XX_CP_HW_FAULT),
	    mmio_r32(a505_gpu_va, A5XX_CP_PROTECT_STATUS));
	klog_msg(line);
	uint64_t ib[2];
	hakios_a505_ib(ib);
	snprintf(line, sizeof(line), "a505: gpu:   ib1=%#llx(%u) ib2=%#llx(%u)\n",
	    (unsigned long long)ib[0], mmio_r32(a505_gpu_va, A505_CP_IB1_BUFSZ),
	    (unsigned long long)ib[1], mmio_r32(a505_gpu_va, A505_CP_IB2_BUFSZ));
	klog_msg(line);
	uint32_t sgfsr = mmio_r32(a505_smmu_va, SMMU_SGFSR);
	uint32_t cbfsr = mmio_r32(a505_smmu_va, a505_cb0_off + SMMU_CB_FSR);
	if (sgfsr != 0u || (cbfsr & SMMU_FSR_ALL) != 0u) {
		uint64_t far = ((uint64_t)mmio_r32(a505_smmu_va, a505_cb0_off + SMMU_CB_FAR + 4u) << 32) |
		    mmio_r32(a505_smmu_va, a505_cb0_off + SMMU_CB_FAR);
		snprintf(line, sizeof(line),
		    "a505: gpu:   SMMU FAULT sgfsr=0x%08x fsr=0x%08x fsynr0=0x%08x far=%#llx\n",
		    sgfsr, cbfsr, mmio_r32(a505_smmu_va, a505_cb0_off + SMMU_CB_FSYNR0),
		    (unsigned long long)far);
		klog_msg(line);
		if ((cbfsr & SMMU_FSR_ALL) != 0u) {
			mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_FSR, SMMU_FSR_ALL);
		}
		if (sgfsr != 0u) {
			mmio_w32(a505_smmu_va, SMMU_SGFSR, sgfsr);
		}
	}
}

bool
hakios_a505_recover(void)
{
	return false;
}

void
hakios_a505_quiesce(void)
{
	if (!a505_is_ready) {
		return;
	}
	mmio_w32(a505_gpu_va, A5XX_RBBM_SW_RESET_CMD, 1u);
	mmio_w32(a505_smmu_va, SMMU_SCR0, 1u);
	hakios_barrier();
	a505_is_ready = false;
}

static void
a505_set_gfx3d_clk(uint32_t mhz)
{
	uint32_t src_sel = 0u, pre_div = 0u, actual_mhz = 19u;
	uint32_t pre_cmd, pre_cfg, post_cmd, post_cfg, gpll0_mode;
	char line[160];

	/* ftbl_gfx3d_clk_src_msm8937 (GPLL0 = 800 MHz, pre_div = 2*div - 1). */
	switch (mhz) {
	case 19u:
	case 0u:
		src_sel = 0u;
		pre_div = 0u;
		actual_mhz = 19u;
		break;
	case 266u:
		src_sel = 1u;
		pre_div = 5u;
		actual_mhz = 266u;
		break;
	case 320u:
		src_sel = 1u;
		pre_div = 4u;
		actual_mhz = 320u;
		break;
	case 400u:
		src_sel = 1u;
		pre_div = 3u;
		actual_mhz = 400u;
		break;
	case 200u:
	default:
		/* Below 216 MHz SVS OPP so no VDDCX bump is required. */
		src_sel = 1u;
		pre_div = 7u;
		actual_mhz = 200u;
		break;
	}

	gpll0_mode = mmio_r32(a505_gcc_va, A505_GCC_GPLL0_MODE);
	pre_cmd = mmio_r32(a505_gcc_va, GCC_GFX3D_CMD_RCGR);
	pre_cfg = mmio_r32(a505_gcc_va, A505_GCC_GFX3D_CFG_RCGR);
	if (src_sel == 1u && (gpll0_mode & A505_GCC_GPLL0_ACTIVE) == 0u) {
		uint32_t vote = mmio_r32(a505_gcc_va, A505_GCC_APCS_GPLL_ENA_VOTE);
		mmio_w32(a505_gcc_va, A505_GCC_APCS_GPLL_ENA_VOTE, vote | 1u);
		uint64_t pll_until = cntvct_deadline_ms(5u);
		while ((mmio_r32(a505_gcc_va, A505_GCC_GPLL0_MODE) & A505_GCC_GPLL0_ACTIVE) == 0u &&
		    __builtin_arm_rsr64("CNTVCT_EL0") < pll_until) {
			__asm__ volatile ("yield");
		}
		gpll0_mode = mmio_r32(a505_gcc_va, A505_GCC_GPLL0_MODE);
		if ((gpll0_mode & A505_GCC_GPLL0_ACTIVE) == 0u) {
			snprintf(line, sizeof(line),
			    "a505: GPLL0 not active (mode=0x%08x); leaving gfx3d on XO\n", gpll0_mode);
			klog_msg(line);
			return;
		}
	}

	uint32_t cfg = pre_cfg & ~(A505_GCC_RCG_SRC_SEL_MASK | A505_GCC_RCG_SRC_DIV_MASK);
	cfg |= (src_sel << 8) | (pre_div & A505_GCC_RCG_SRC_DIV_MASK);
	mmio_w32(a505_gcc_va, A505_GCC_GFX3D_CFG_RCGR, cfg);
	mmio_w32(a505_gcc_va, GCC_GFX3D_CMD_RCGR, pre_cmd | A505_GCC_RCG_UPDATE);
	uint64_t until = cntvct_deadline_ms(5u);
	while ((mmio_r32(a505_gcc_va, GCC_GFX3D_CMD_RCGR) & A505_GCC_RCG_UPDATE) != 0u &&
	    __builtin_arm_rsr64("CNTVCT_EL0") < until) {
		__asm__ volatile ("yield");
	}
	post_cmd = mmio_r32(a505_gcc_va, GCC_GFX3D_CMD_RCGR);
	post_cfg = mmio_r32(a505_gcc_va, A505_GCC_GFX3D_CFG_RCGR);
	snprintf(line, sizeof(line),
	    "a505: gfx3d clk -> %u MHz (gpll0=0x%08x cmd=0x%08x->0x%08x cfg=0x%08x->0x%08x)\n",
	    actual_mhz, gpll0_mode, pre_cmd, post_cmd, pre_cfg, post_cfg);
	klog_msg(line);
}

void
hakios_a505_stop(void)
{
	if (!a505_is_ready) {
		return;
	}
	a505_is_ready = false;
	uint64_t until = cntvct_deadline_ms(500u);
	while (!hakios_a505_done(a505_fence) && __builtin_arm_rsr64("CNTVCT_EL0") < until) {
		__asm__ volatile ("yield");
	}
	mmio_w32(a505_gpu_va, A5XX_RBBM_SW_RESET_CMD, 1u);
	(void)mmio_r32(a505_gpu_va, A5XX_RBBM_SW_RESET_CMD);
	mmio_w32(a505_gpu_va, A5XX_RBBM_SW_RESET_CMD, 0u);
	mmio_w32(a505_smmu_va, SMMU_SCR0, 1u);
	mmio_w32(a505_smmu_va, SMMU_SMR(0), 0u);
	mmio_w32(a505_smmu_va, SMMU_S2CR(0), 0u);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_SCTLR, 0u);
	if (a505_gcc_va != 0) {
		a505_set_gfx3d_clk(19u);
	}
	hakios_barrier();
	klog_msg("a505: stopped cleanly (SMMU bypass restored)\n");
}

void
hakios_a505_init(void)
{
	uint32_t enable = 0, probe_mode = 0, target_mhz = 200u;
	char line[200];

	if (!PE_parse_boot_argn("adreno_a505", &enable, sizeof(enable)) || enable == 0) {
		return;
	}
	(void)PE_parse_boot_argn("gpu_va", &gpu_va, sizeof(gpu_va));
	(void)PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
	(void)PE_parse_boot_argn("gpu_clk", &target_mhz, sizeof(target_mhz));
	if (PE_parse_boot_argn("a5xx", &probe_mode, sizeof(probe_mode)) && probe_mode != 0) {
		klog_msg("a505: adreno_a505=1 skipped because a5xx probe mode is active\n");
		return;
	}

	klog_msg("a505: initializing Adreno 505 for HakiosGPU (Stage-1 SMMU CB0)\n");
	a505_gcc_va = ml_io_map(GCC_BASE, GCC_SIZE);
	a505_smmu_va = ml_io_map(A5XX_SMMU_BASE, A5XX_SMMU_SIZE);
	a505_gpu_va = ml_io_map(A5XX_GPU_BASE, A5XX_GPU_SIZE);
	if (a505_gcc_va == 0 || a505_smmu_va == 0 || a505_gpu_va == 0) {
		klog_msg("a505: ml_io_map failed\n");
		return;
	}

	bool cx_on = a5xx_gdsc_on(a505_gcc_va, GCC_OXILI_CX_GDSCR, "oxili_cx");
	if (cx_on) {
		a505_set_gfx3d_clk(target_mhz);
	}
	bool bgfx_on = cx_on && a5xx_cbcr_on(a505_gcc_va, GCC_BIMC_GFX_CBCR, GCC_CBCR_ENABLE,
	    GCC_BIMC_GFX_CBCR, "bimc_gfx");
	bool bgpu_on = cx_on && a5xx_cbcr_on(a505_gcc_va, GCC_BIMC_GPU_CBCR, GCC_CBCR_ENABLE,
	    GCC_BIMC_GPU_CBCR, "bimc_gpu");
	bool ahb_on = cx_on && a5xx_cbcr_on(a505_gcc_va, GCC_OXILI_AHB_CBCR, GCC_CBCR_ENABLE,
	    GCC_OXILI_AHB_CBCR, "oxili_ahb");
	if (cx_on) {
		(void)a5xx_cbcr_on(a505_gcc_va, GCC_OXILI_TIMER_CBCR, GCC_CBCR_ENABLE,
		    GCC_OXILI_TIMER_CBCR, "oxili_timer");
		(void)a5xx_cbcr_on(a505_gcc_va, GCC_OXILI_AON_CBCR, GCC_CBCR_ENABLE,
		    GCC_OXILI_AON_CBCR, "oxili_aon");
	}
	bool gx_on = cx_on && a5xx_gdsc_on(a505_gcc_va, GCC_OXILI_GX_GDSCR, "oxili_gx");
	bool gfx3d_on = cx_on && a5xx_cbcr_on(a505_gcc_va, GCC_OXILI_GFX3D_CBCR, GCC_CBCR_ENABLE,
	    GCC_OXILI_GFX3D_CBCR, "oxili_gfx3d");
	bool smmu_on = bgfx_on && a5xx_cbcr_on(a505_gcc_va, GCC_SMMU_CFG_EN_REG, GCC_SMMU_CFG_EN_BIT,
	    GCC_SMMU_CFG_HALT_REG, "smmu_cfg");
	if (!cx_on || !bgfx_on || !bgpu_on || !ahb_on || !gx_on || !gfx3d_on || !smmu_on) {
		klog_msg("a505: clocks/GDSCs incomplete; aborting safely\n");
		return;
	}

	uint32_t idr1 = mmio_r32(a505_smmu_va, SMMU_IDR1);
	uint32_t pg = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t npg = 1u << (((idr1 >> 28) & 7u) + 1u);
	a505_gr1_off = pg;
	a505_cb0_off = pg * npg;
	if (a505_cb0_off + 0x800u > A5XX_SMMU_SIZE || a505_gr1_off + 0x810u > a505_cb0_off) {
		klog_msg("a505: SMMU layout out of range\n");
		return;
	}

	if (!a5xx_alloc_page(&a505_rb_va, A505_RING_WORDS * 4u) ||
	    !a5xx_alloc_page(&a505_pm4_va, 0x5000u) ||
	    !a5xx_alloc_page(&a505_pfp_va, 0x4000u) ||
	    !a5xx_alloc_page(&a505_scratch_va, 4096u)) {
		klog_msg("a505: failed to allocate GPU control buffers\n");
		return;
	}
	memcpy((void *)a505_pm4_va, a530_pm4_fw, sizeof(a530_pm4_fw));
	memcpy((void *)a505_pfp_va, a530_pfp_fw, sizeof(a530_pfp_fw));
	*(volatile uint32_t *)a505_scratch_va = A5XX_FENCE_INIT;
	hakios_cache_flush(a505_rb_va, a505_rb_va + A505_RING_WORDS * 4u);
	hakios_cache_flush(a505_pm4_va, a505_pm4_va + 0x5000u);
	hakios_cache_flush(a505_pfp_va, a505_pfp_va + 0x4000u);
	hakios_cache_flush(a505_scratch_va, a505_scratch_va + 4096u);

	bzero(&a505_space, sizeof(a505_space));
	bool ok = true;
	for (uint32_t i = 0; i < 8u && ok; i++) {
		ok = a505_space_map(&a505_space, A505_VA_RB + i * 4096u,
		    kvtophys(a505_rb_va + i * 4096u), A5XX_PTE_CORE);
	}
	for (uint32_t i = 0; i < 5u && ok; i++) {
		ok = a505_space_map(&a505_space, A505_VA_PM4 + i * 4096u,
		    kvtophys(a505_pm4_va + i * 4096u), A5XX_PTE_CORE_RO);
	}
	for (uint32_t i = 0; i < 4u && ok; i++) {
		ok = a505_space_map(&a505_space, A505_VA_PFP + i * 4096u,
		    kvtophys(a505_pfp_va + i * 4096u), A5XX_PTE_CORE_RO);
	}
	if (ok) {
		ok = a505_space_map(&a505_space, A505_VA_SCRATCH,
		    kvtophys(a505_scratch_va), A5XX_PTE_CORE);
	}
	if (!ok || a505_space.root == NULL) {
		klog_msg("a505: failed to build initial SMMU page tables\n");
		return;
	}
	a505_space_commit(&a505_space);

	uint64_t l1_pa = a505_space.tables[0].phys;
	uint64_t rb_pa = kvtophys(a505_rb_va);
	uint64_t pm4_pa = kvtophys(a505_pm4_va);
	uint64_t pfp_pa = kvtophys(a505_pfp_va);
	uint64_t scratch_pa = kvtophys(a505_scratch_va);
	snprintf(line, sizeof(line),
	    "a505: pt l1=%#llx rb=%#llx pm4=%#llx pfp=%#llx scratch=%#llx\n",
	    (unsigned long long)l1_pa, (unsigned long long)rb_pa,
	    (unsigned long long)pm4_pa, (unsigned long long)pfp_pa,
	    (unsigned long long)scratch_pa);
	klog_msg(line);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_SCTLR, 0u);
	mmio_w32(a505_smmu_va, a505_gr1_off + SMMU_CBA2R(0), SMMU_CBA2R_64_BIT);
	mmio_w32(a505_smmu_va, a505_gr1_off + SMMU_CBAR(0), SMMU_CBAR_STAGE_1);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TCR2, SMMU_TCR2);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TTBR0, (uint32_t)(l1_pa & 0xffffffffu));
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TTBR0 + 4u, (uint32_t)(l1_pa >> 32));
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TTBR1, 0u);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TTBR1 + 4u, 0u);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_MAIR0, SMMU_MAIR0);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_MAIR1, 0u);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_FSR, SMMU_FSR_ALL);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TLBIASID, 0u);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_TLBSYNC, 1u);
	uint64_t tlb_until = cntvct_deadline_ms(100u);
	while ((mmio_r32(a505_smmu_va, a505_cb0_off + SMMU_CB_TLBSTATUS) & 1u) != 0u) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= tlb_until) {
			klog_msg("a505: initial SMMU TLBSYNC timeout\n");
			return;
		}
		__asm__ volatile ("yield");
	}
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_SCTLR, A5XX_SMMU_SCTLR_ON);
	mmio_w32(a505_smmu_va, SMMU_S2CR(0), 0u);
	mmio_w32(a505_smmu_va, SMMU_SMR(0), A5XX_SMMU_SMR_VALID | 0u);
	mmio_w32(a505_smmu_va, SMMU_SGFSR, 0xffffffffu);
	mmio_w32(a505_smmu_va, SMMU_SCR0, A5XX_SMMU_SCR0_USFCFG);
	hakios_barrier();

	a5xx_hw_init_regs(a505_gpu_va, A505_VA_RB, A505_VA_PM4, A505_VA_PFP);

	a505_ring_at = 0;
	a505_ring_put(a5xx_pkt7(A5XX_CP_ME_INIT, 8));
	a505_ring_put(0x0000002fu);
	a505_ring_put(0x00000003u);
	a505_ring_put(0x20000000u);
	a505_ring_put(0x00000000u);
	a505_ring_put(0x00000000u);
	a505_ring_put(0x0000000bu);
	a505_ring_put(0x00000000u);
	a505_ring_put(0x00000000u);
	mmio_w32(a505_gpu_va, A5XX_CP_PFP_ME_CNTL, 0u);
	hakios_barrier();
	a505_ring_flush(0u);
	if (!a5xx_wait_cp_idle(a505_gpu_va, a505_ring_at, 50u)) {
		klog_msg("a505: CP_ME_INIT timed out\n");
		a5xx_dump_cp_state(a505_gpu_va, "a505-me-timeout");
		a5xx_dump_smmu_faults(a505_smmu_va, a505_cb0_off, "a505-me-smmu");
		goto fail_restore;
	}

	/* Drop secure mode and verify CP_MEM_WRITE self-test matching a5xx=8. */
	mmio_w32(a505_gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL, 0u);
	hakios_barrier();
	uint32_t trust_after = mmio_r32(a505_gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL);
	uint32_t st_start = a505_ring_at;
	a505_ring_put(a5xx_pkt7(A5XX_CP_NOP, 1));
	a505_ring_put(0x00000000u);
	a505_ring_put(a5xx_pkt7(A5XX_CP_MEM_WRITE, 3));
	a505_ring_put((uint32_t)(A505_VA_SCRATCH & 0xffffffffu));
	a505_ring_put((uint32_t)(A505_VA_SCRATCH >> 32));
	a505_ring_put(A5XX_FENCE_MAGIC);
	a505_ring_put(a5xx_pkt7(A5XX_CP_WAIT_FOR_IDLE, 0));
	hakios_cache_flush(a505_scratch_va, a505_scratch_va + 64u);
	a505_ring_flush(st_start);

	bool ok_fence = false;
	uint32_t fval = A5XX_FENCE_INIT;
	uint64_t until = cntvct_deadline_ms(50u);
	while (__builtin_arm_rsr64("CNTVCT_EL0") < until) {
		hakios_cache_invalidate(a505_scratch_va, a505_scratch_va + 64u);
		fval = *(volatile uint32_t *)a505_scratch_va;
		if (fval == A5XX_FENCE_MAGIC) {
			ok_fence = true;
			break;
		}
		__asm__ volatile ("yield");
	}
	bool idle_ok = a5xx_wait_cp_idle(a505_gpu_va, a505_ring_at, 20u);
	uint32_t cbfsr = mmio_r32(a505_smmu_va, a505_cb0_off + SMMU_CB_FSR);
	if (!ok_fence || !idle_ok || (cbfsr & SMMU_FSR_ALL) != 0u) {
		snprintf(line, sizeof(line),
		    "a505: self-test failed ok=%d fval=0x%08x idle=%d trust=0x%08x cbfsr=0x%08x\n",
		    ok_fence ? 1 : 0, fval, idle_ok ? 1 : 0, trust_after, cbfsr);
		klog_msg(line);
		a5xx_dump_cp_state(a505_gpu_va, "a505-selftest-fail");
		a5xx_dump_smmu_faults(a505_smmu_va, a505_cb0_off, "a505-selftest-smmu");
		goto fail_restore;
	}

	/* Apply A505 3D catalog quirks (a5xx_gpu.c:813,853-856,934-936) after CP self-test. */
	mmio_w32(a505_gpu_va, A5XX_PC_DBG_ECO_CNTL,
	    mmio_r32(a505_gpu_va, A5XX_PC_DBG_ECO_CNTL) | (1u << 8));
	mmio_w32(a505_gpu_va, A5XX_VPC_DBG_ECO_CNTL,
	    mmio_r32(a505_gpu_va, A5XX_VPC_DBG_ECO_CNTL) | (1u << 23));
	mmio_w32(a505_gpu_va, A505_HLSQ_DBG_ECO_CNTL,
	    mmio_r32(a505_gpu_va, A505_HLSQ_DBG_ECO_CNTL) & ~(1u << 18));
	mmio_w32(a505_gpu_va, A5XX_REG_TPL1_MODE_CNTL * 4u, (A505_HIGHEST_BANK_BIT - 13u) << 7);
	mmio_w32(a505_gpu_va, A5XX_REG_RB_MODE_CNTL * 4u, (A505_HIGHEST_BANK_BIT - 13u) << 1);
	hakios_barrier();

	*(volatile uint32_t *)a505_scratch_va = 0u;
	hakios_cache_flush(a505_scratch_va, a505_scratch_va + 64u);
	hakios_barrier();
	mmio_w32(a505_gpu_va, A505_RBBM_INT_CLEAR_CMD,
	    mmio_r32(a505_gpu_va, A5XX_RBBM_INT_0_STATUS));

	a505_free[0].start = A505_VA_START;
	a505_free[0].size = A505_VA_SIZE;
	a505_free_count = 1;
	a505_va_used = 0;
	a505_va_live = 0;
	a505_va_holes = 1;
	a505_va_lost = 0;
	a505_va_refused = 0;
	a505_fence = 0;
	a505_timed = 0;
	a505_ticks = 0;
	a505_timed_count = 0;
	bzero(a505_timed_by, sizeof(a505_timed_by));

	a505_is_ready = true;
	snprintf(line, sizeof(line),
	    "a505: READY (Stage-1 SMMU CB0 l1=%#llx va=%#llx..%#llx gmem=%#llx hbb=%u cbfsr=0x%08x)\n",
	    (unsigned long long)l1_pa, (unsigned long long)A505_VA_START,
	    (unsigned long long)(A505_VA_START + A505_VA_SIZE - 1ull),
	    (unsigned long long)A505_GMEM_SIZE, A505_HIGHEST_BANK_BIT, cbfsr);
	klog_msg(line);
	HakiosGPUStart();
	return;

fail_restore:
	mmio_w32(a505_gpu_va, A5XX_RBBM_SW_RESET_CMD, 1u);
	(void)mmio_r32(a505_gpu_va, A5XX_RBBM_SW_RESET_CMD);
	mmio_w32(a505_gpu_va, A5XX_RBBM_SW_RESET_CMD, 0u);
	mmio_w32(a505_smmu_va, SMMU_SCR0, 1u);
	mmio_w32(a505_smmu_va, SMMU_SMR(0), 0u);
	mmio_w32(a505_smmu_va, SMMU_S2CR(0), 0u);
	mmio_w32(a505_smmu_va, a505_cb0_off + SMMU_CB_SCTLR, 0u);
	hakios_barrier();
}
