/*
 * Lenovo K6 Note (karatep / MSM8937) read-only hardware bring-up probes:
 *   1. sdhc_1 (eMMC @ 0x07824900): PIO CMD17 read of GPT header & partition table
 *      (100% read-only; no write commands are issued, zero risk to Android partitions).
 *      Registers /dev/emmc0 and /dev/remmc0 (read-only) once GPT is verified.
 *   2. sdhc_2 (microSD @ 0x07864900): reports card-detect (tlmm gpio67 active-low)
 *      and controller PRESENT_STATE / HOST_VERSION.
 *   3. ft5x06 (edt,edt-ft5306 @ blsp1_i2c3 0x38): read-only bit-banged I2C probe
 *      on tlmm gpio10 (SDA) / gpio11 (SCL), restoring original pin config afterward.
 *
 * Enabled only when boot-arg sdhci_msm=1 is passed.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/disk.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "cache.h"
#include "karatep_a5xx_fw.h"
#include "kernel.h"
#include "smmu.h"

extern void loader_log_line(const char *line);

/* msm8937.dtsi verified addresses */
#define SDHC1_CORE_BASE         0x07824000ULL
#define SDHC1_CORE_SIZE         0x0100ULL
#define SDHC1_HC_BASE           0x07824900ULL
#define SDHC2_HC_BASE           0x07864900ULL
#define SDHC_HC_SIZE            0x0500ULL
#define TLMM_BASE               0x01000000ULL
#define TLMM_SIZE               0x00100000ULL
#define GCC_BASE                0x01800000ULL
#define GCC_SIZE                0x00080000ULL
#define GCC_SDCC1_APPS_CMD_RCGR 0x42004u
#define GCC_SDCC1_APPS_CFG_RCGR 0x42008u
#define GCC_SDCC1_APPS_CBCR     0x42018u
#define GCC_SDCC1_AHB_CBCR      0x4201cu
#define GCC_SDCC2_AHB_CBCR      0x4301cu
#define GCC_CBCR_ENABLE         (1u << 0)
#define GCC_CBCR_CLK_OFF        (1u << 31)

/* SDHCI core (MCI) registers */
#define SDHC_CORE_POWER         0x00
#define SDHC_CORE_CLOCK         0x04
#define SDHC_CORE_STATUS        0x34
#define SDHC_CORE_HC_MODE       0x78
#define SDHC_CORE_PWRCTL_STATUS 0xdc
#define SDHC_CORE_PWRCTL_MASK   0xe0
#define SDHC_CORE_PWRCTL_CLEAR  0xe4
#define SDHC_CORE_PWRCTL_CTL    0xe8
#define HC_MODE_EN              (1u << 0)

/* SDHCI registers */
#define SDHCI_BLOCK_SIZE        0x04
#define SDHCI_BLOCK_COUNT       0x06
#define SDHCI_ARGUMENT          0x08
#define SDHCI_TRANSFER_MODE     0x0c
#define SDHCI_COMMAND           0x0e
#define SDHCI_RESPONSE          0x10
#define SDHCI_BUFFER            0x20
#define SDHCI_PRESENT_STATE     0x24
#define SDHCI_HOST_CTRL_W       0x28 /* byte0=HOST_CTRL, byte1=PWR_CTRL, byte2=BGAP, byte3=WAKE */
#define SDHCI_CLK_CTRL_W        0x2c /* half0=CLK_CTRL, byte2=TIMEOUT_CTRL, byte3=SW_RESET */
#define SDHCI_INT_STATUS        0x30
#define SDHCI_INT_ENABLE        0x34
#define SDHCI_INT_SIGNAL        0x38
#define SDHCI_HOST_CTRL2_W      0x3c /* half0=ACMD12_ERR, half1=HOST_CTRL2 */
#define SDHCI_HOST_VERSION      0xfe

#define SDHCI_CLK_INT_EN        (1u << 0)
#define SDHCI_CLK_INT_STABLE    (1u << 1)
#define SDHCI_CLK_SD_EN         (1u << 2)
#define SDHCI_SWRST_ALL         (1u << 24)
#define SDHCI_SWRST_CMD         (1u << 25)
#define SDHCI_SWRST_DATA        (1u << 26)
#define SDHCI_HOST_DMA_MASK     (0x18u)
#define SDHCI_PWR_ON            (1u << 0)
#define SDHCI_PWR_180           (5u << 1)
#define SDHCI_VENDOR_SPEC       0x10c
#define SDHCI_VENDOR_SPEC_FUNC2 0x11c

#define SDHCI_CMD_INHIBIT       (1u << 0)
#define SDHCI_DATA_INHIBIT      (1u << 1)
#define SDHCI_TRNS_BLK_CNT_EN   (1u << 1)
#define SDHCI_TRNS_READ         (1u << 4)
#define SDHCI_TRNS_MULTI        (1u << 5)
#define SDHCI_CMD_RESP_NONE     (0u << 0)
#define SDHCI_CMD_RESP_LONG     (1u << 0)
#define SDHCI_CMD_RESP_SHORT    (2u << 0)
#define SDHCI_CMD_RESP_BUSY     (3u << 0)
#define SDHCI_CMD_CRC           (1u << 3)
#define SDHCI_CMD_INDEX         (1u << 4)
#define SDHCI_CMD_DATA          (1u << 5)
#define SDHCI_VSPEC_HS_MASK     0x003c0302u /* HC_SELECT_IN_EN/MASK | HC_MCLK_SEL | CLK_PWRSAVE */
#define SDHCI_VSPEC_IO_18V      0x00018000u /* IO_PAD_PWR_SWITCH_EN | IO_PAD_PWR_SWITCH */

#define SDHCI_INT_RESPONSE      (1u << 0)
#define SDHCI_INT_DATA_END      (1u << 1)
#define SDHCI_INT_DATA_AVAIL    (1u << 5)
#define SDHCI_INT_ERROR         (1u << 15)
#define SDHCI_INT_ENABLE_MASK   0x01ff00ffu

#define SECTOR_SIZE             512u

/* TLMM (MSM8917/MSM8937: 0x1000 stride per GPIO) */
#define TLMM_CFG(g)             ((g) * 0x1000u)
#define TLMM_IO(g)              ((g) * 0x1000u + 4u)
#define TLMM_OE                 (1u << 9)
#define TLMM_IN_BIT             (1u << 0)
#define TLMM_OUT_BIT            (1u << 1)

#define PIN_I2C3_SDA            10u
#define PIN_I2C3_SCL            11u
#define PIN_TSP_RST             64u
#define PIN_TSP_INT             65u
#define PIN_SD2_CD              67u
#define FT5X06_ADDR             0x38u

static vm_offset_t sdhc1_va, sdhc1_core_va, sdhc2_va, tlmm_va;
static LCK_GRP_DECLARE(emmc_lck_grp, "karatep_emmc");
static lck_mtx_t emmc_lock;
static bool emmc_ready;
static uint64_t emmc_sectors;
static int emmc_bmajor = -1, emmc_cmajor = -1;
static bool userdata_ready;
static uint64_t userdata_first_lba, userdata_sectors;
static int userdata_bmajor = -1, userdata_cmajor = -1;

struct sdhci_diag {
	int step;       /* 1=inhibit, 2=resp, 3=data_avail, 4=data_end */
	uint32_t st;
	uint32_t st_end;
	uint32_t ps;
	uint32_t r0;
	uint32_t words;
	uint32_t us;
};

static uint64_t
cntfreq_safe(void)
{
	uint64_t f = __builtin_arm_rsr64("CNTFRQ_EL0");
	return f ? f : 19200000ULL;
}

static uint64_t
cntvct_deadline_ms(uint32_t ms)
{
	return __builtin_arm_rsr64("CNTVCT_EL0") + (cntfreq_safe() * (uint64_t)ms) / 1000ULL;
}

static uint32_t
cntvct_elapsed_us(uint64_t t0)
{
	uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0");
	return (uint32_t)(((now - t0) * 1000000ULL) / cntfreq_safe());
}

static void
spin_ms(uint32_t ms)
{
	uint64_t until = cntvct_deadline_ms(ms);
	while (__builtin_arm_rsr64("CNTVCT_EL0") < until) {
		__asm__ volatile ("yield");
	}
}

static inline uint32_t
mmio_r32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline uint16_t
mmio_r16(vm_offset_t base, uint32_t off)
{
	return *(volatile uint16_t *)(base + off);
}

static inline void
mmio_w32(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}

static inline void
mmio_w16(vm_offset_t base, uint32_t off, uint16_t v)
{
	*(volatile uint16_t *)(base + off) = v;
}

static void
sdhci_swreset_lines(uint32_t mask)
{
	uint32_t clkw = mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W) & 0x00ffffffu;
	mmio_w32(sdhc1_va, SDHCI_CLK_CTRL_W, clkw | mask);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint64_t until = cntvct_deadline_ms(20);
	while (mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W) & mask) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			break;
		}
		__asm__ volatile ("yield");
	}
}

static void
klog_msg(const char *s)
{
	loader_log_line(s);
}

static void
sdhci_ack_pwrctl(void)
{
	uint32_t st = mmio_r32(sdhc1_core_va, SDHC_CORE_PWRCTL_STATUS);
	if ((st & 0x0fu) != 0) {
		uint32_t ack = ((st & 0x03u) ? 0x1u : 0u) | ((st & 0x0cu) ? 0x4u : 0u);
		mmio_w32(sdhc1_core_va, SDHC_CORE_PWRCTL_CLEAR, st & 0x0fu);
		mmio_w32(sdhc1_core_va, SDHC_CORE_PWRCTL_CTL, ack);
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static uint32_t
sdhci_set_clk_div(uint32_t div_n, uint32_t tout)
{
	/* SDHCI v3: divider = 2 * div_n (0 => 1). Bits 15:8 = div[7:0], bits 7:6 = div[9:8]. */
	uint32_t clk = ((div_n & 0xffu) << 8) | (((div_n >> 8) & 0x3u) << 6) | SDHCI_CLK_INT_EN;
	mmio_w32(sdhc1_va, SDHCI_CLK_CTRL_W, (tout << 16) | clk);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint64_t until = cntvct_deadline_ms(50);
	while ((mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W) & SDHCI_CLK_INT_STABLE) == 0) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			break;
		}
		__asm__ volatile ("yield");
	}
	clk = (mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W) & 0xffffu) | SDHCI_CLK_SD_EN;
	mmio_w32(sdhc1_va, SDHCI_CLK_CTRL_W, (tout << 16) | clk);
	__asm__ volatile ("dsb sy" ::: "memory");
	spin_ms(2);
	return mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W) & 0xffffu;
}

/* Send a non-data command (R0/R1/R1b/R2/R3). */
static int
emmc_send_cmd_diag(uint16_t cmd, uint32_t arg, uint16_t cmd_flags, struct sdhci_diag *d)
{
	uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
	uint64_t until;

	d->step = 1;
	d->st = 0;
	d->st_end = 0;
	d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
	d->r0 = 0;
	d->words = 0;
	d->us = 0;

	if (sdhc1_va == 0) {
		return ENXIO;
	}
	until = cntvct_deadline_ms(50);
	while (mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT)) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->st_end = d->st;
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}

	/* Ensure PIO mode (clear DMA bits), clear stale status, mask IRQ signal lines */
	uint32_t hcw = mmio_r32(sdhc1_va, SDHCI_HOST_CTRL_W);
	if (hcw & SDHCI_HOST_DMA_MASK) {
		mmio_w32(sdhc1_va, SDHCI_HOST_CTRL_W, hcw & ~SDHCI_HOST_DMA_MASK);
	}
	mmio_w32(sdhc1_va, SDHCI_INT_SIGNAL, 0);
	mmio_w32(sdhc1_va, SDHCI_INT_STATUS, 0xffffffffu);
	mmio_w32(sdhc1_va, SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);
	mmio_w32(sdhc1_va, SDHCI_ARGUMENT, arg);
	__asm__ volatile ("dsb sy" ::: "memory");
	mmio_w16(sdhc1_va, SDHCI_COMMAND, ((uint16_t)cmd << 8) | cmd_flags);
	__asm__ volatile ("dsb sy" ::: "memory");

	d->step = 2;
	until = cntvct_deadline_ms(100);
	for (;;) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		d->st = st;
		if (st & SDHCI_INT_ERROR) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->r0 = mmio_r32(sdhc1_va, SDHCI_RESPONSE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_RESPONSE) {
			d->r0 = mmio_r32(sdhc1_va, SDHCI_RESPONSE);
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE | SDHCI_INT_DATA_END);
			d->us = cntvct_elapsed_us(t0);
			return 0;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->r0 = mmio_r32(sdhc1_va, SDHCI_RESPONSE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}
}

static int
emmc_send_r1_diag(uint16_t cmd, uint32_t arg, uint16_t resp_flags, struct sdhci_diag *d)
{
	return emmc_send_cmd_diag(cmd, arg, SDHCI_CMD_INDEX | SDHCI_CMD_CRC | resp_flags, d);
}

static int
emmc_reinit_low_speed(void)
{
	char line[160];
	struct sdhci_diag d;
	uint32_t orig_vspec = mmio_r32(sdhc1_va, SDHCI_VENDOR_SPEC);

	klog_msg("sdhc1: trying clean SW_RESET_ALL + 390kHz 1-bit RO init\n");
	sdhci_swreset_lines(SDHCI_SWRST_ALL);
	mmio_w32(sdhc1_core_va, SDHC_CORE_HC_MODE,
	    mmio_r32(sdhc1_core_va, SDHC_CORE_HC_MODE) | HC_MODE_EN);
	__asm__ volatile ("dsb sy" ::: "memory");
	sdhci_ack_pwrctl();

	/* Drop HS200/HS400 select & MCLK_SEL & PWRSAVE, keep 1.8V IO pad switch */
	uint32_t vspec = (orig_vspec & ~SDHCI_VSPEC_HS_MASK) | SDHCI_VSPEC_IO_18V;
	mmio_w32(sdhc1_va, SDHCI_VENDOR_SPEC, vspec);
	mmio_w32(sdhc1_va, SDHCI_HOST_CTRL_W, (SDHCI_PWR_180 | SDHCI_PWR_ON) << 8);
	mmio_w32(sdhc1_va, SDHCI_HOST_CTRL2_W, 0);
	mmio_w32(sdhc1_va, SDHCI_INT_SIGNAL, 0);
	mmio_w32(sdhc1_va, SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);
	__asm__ volatile ("dsb sy" ::: "memory");
	spin_ms(5);
	sdhci_ack_pwrctl();
	uint32_t clk = sdhci_set_clk_div(256u, 0x0eu);
	snprintf(line, sizeof(line), "sdhc1: reset ok vspec=0x%x clk=0x%04x ps=0x%08x\n",
	    mmio_r32(sdhc1_va, SDHCI_VENDOR_SPEC), clk, mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE));
	klog_msg(line);

	/* CMD0: GO_IDLE_STATE */
	int e = emmc_send_cmd_diag(0, 0, SDHCI_CMD_RESP_NONE, &d);
	snprintf(line, sizeof(line), "sdhc1: C0  e=%d st=0x%x ps=0x%08x %uus\n", e, d.st, d.ps, d.us);
	klog_msg(line);
	if (e != 0) {
		return e;
	}
	spin_ms(10);

	/* CMD1: SEND_OP_COND (poll up to ~1s until OCR bit 31 busy=1) */
	uint32_t ocr = 0;
	for (int i = 0; i < 100; i++) {
		e = emmc_send_cmd_diag(1, 0x40ff8080u, SDHCI_CMD_RESP_SHORT, &d);
		if (e != 0) {
			break;
		}
		ocr = d.r0;
		if (ocr & 0x80000000u) {
			break;
		}
		spin_ms(10);
	}
	snprintf(line, sizeof(line), "sdhc1: C1  e=%d ocr=0x%08x st=0x%x %uus\n", e, ocr, d.st, d.us);
	klog_msg(line);
	if (e != 0 || (ocr & 0x80000000u) == 0) {
		return e ? e : ETIMEDOUT;
	}

	/* CMD2: ALL_SEND_CID (R2) */
	e = emmc_send_cmd_diag(2, 0, SDHCI_CMD_CRC | SDHCI_CMD_RESP_LONG, &d);
	if (e != 0) {
		snprintf(line, sizeof(line), "sdhc1: C2  e=%d st=0x%x ps=0x%08x\n", e, d.st, d.ps);
		klog_msg(line);
		return e;
	}
	/* CMD3: SET_RELATIVE_ADDR (RCA=1) */
	e = emmc_send_r1_diag(3, 0x00010000u, SDHCI_CMD_RESP_SHORT, &d);
	if (e != 0) {
		snprintf(line, sizeof(line), "sdhc1: C3  e=%d st=0x%x r0=0x%x\n", e, d.st, d.r0);
		klog_msg(line);
		return e;
	}
	/* CMD7: SELECT_CARD (RCA=1) -> TRAN state */
	e = emmc_send_r1_diag(7, 0x00010000u, SDHCI_CMD_RESP_BUSY, &d);
	if (e != 0) {
		snprintf(line, sizeof(line), "sdhc1: C7  e=%d st=0x%x r0=0x%x\n", e, d.st, d.r0);
		klog_msg(line);
		return e;
	}
	/* CMD16: SET_BLOCKLEN 512 */
	e = emmc_send_r1_diag(16, SECTOR_SIZE, SDHCI_CMD_RESP_SHORT, &d);
	snprintf(line, sizeof(line), "sdhc1: C16 e=%d r0=0x%08x cs=%u (READY!)\n",
	    e, d.r0, (d.r0 >> 9) & 0xfu);
	klog_msg(line);
	return e;
}

/* Read a single 512-byte sector from eMMC via SDHCI PIO CMD17 (read-only). */
static int
emmc_read_sector_diag(uint32_t lba, uint8_t *buf, struct sdhci_diag *d)
{
	uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
	uint64_t until;
	struct sdhci_diag local;

	if (d == NULL) {
		d = &local;
	}
	d->step = 1;
	d->st = 0;
	d->st_end = 0;
	d->ps = 0;
	d->r0 = 0;
	d->words = 0;
	d->us = 0;

	if (sdhc1_va == 0) {
		return ENXIO;
	}
	/* Wait for command & data lines to become idle */
	until = cntvct_deadline_ms(100);
	while (mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT)) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->st_end = d->st;
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}

	/* Ensure PIO mode (clear SDMA/ADMA select bits in HOST_CTRL byte 0) */
	uint32_t hcw = mmio_r32(sdhc1_va, SDHCI_HOST_CTRL_W);
	if (hcw & SDHCI_HOST_DMA_MASK) {
		mmio_w32(sdhc1_va, SDHCI_HOST_CTRL_W, hcw & ~SDHCI_HOST_DMA_MASK);
	}

	/* Clear any stale interrupt status bits and enable polled status reporting */
	mmio_w32(sdhc1_va, SDHCI_INT_SIGNAL, 0);
	mmio_w32(sdhc1_va, SDHCI_INT_STATUS, 0xffffffffu);
	mmio_w32(sdhc1_va, SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);

	mmio_w16(sdhc1_va, SDHCI_BLOCK_SIZE, SECTOR_SIZE);
	mmio_w16(sdhc1_va, SDHCI_BLOCK_COUNT, 1);
	mmio_w32(sdhc1_va, SDHCI_ARGUMENT, lba);
	mmio_w16(sdhc1_va, SDHCI_TRANSFER_MODE, SDHCI_TRNS_READ);
	__asm__ volatile ("dsb sy" ::: "memory");
	mmio_w16(sdhc1_va, SDHCI_COMMAND, (17u << 8) | SDHCI_CMD_DATA | SDHCI_CMD_INDEX |
	    SDHCI_CMD_CRC | SDHCI_CMD_RESP_SHORT);
	__asm__ volatile ("dsb sy" ::: "memory");

	/* Wait for CMD17 response */
	d->step = 2;
	until = cntvct_deadline_ms(100);
	for (;;) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		d->st = st;
		if (st & SDHCI_INT_ERROR) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->r0 = mmio_r32(sdhc1_va, SDHCI_RESPONSE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_RESPONSE) {
			d->r0 = mmio_r32(sdhc1_va, SDHCI_RESPONSE);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE);
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->r0 = mmio_r32(sdhc1_va, SDHCI_RESPONSE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}

	/* Wait for PIO buffer ready */
	d->step = 3;
	until = cntvct_deadline_ms(200);
	for (;;) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		d->st = st;
		if (st & SDHCI_INT_ERROR) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_DATA_AVAIL) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_DATA_AVAIL);
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}

	/* Drain 512 bytes (128 x 32-bit words) from SDHCI data port */
	for (uint32_t i = 0; i < SECTOR_SIZE / 4u; i++) {
		uint32_t w = mmio_r32(sdhc1_va, SDHCI_BUFFER);
		buf[i * 4u + 0u] = (uint8_t)(w);
		buf[i * 4u + 1u] = (uint8_t)(w >> 8);
		buf[i * 4u + 2u] = (uint8_t)(w >> 16);
		buf[i * 4u + 3u] = (uint8_t)(w >> 24);
		d->words++;
	}

	/* Wait for transfer complete */
	d->step = 4;
	until = cntvct_deadline_ms(100);
	for (;;) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		d->st = st;
		if (st & SDHCI_INT_ERROR) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_DATA_END) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
			d->us = cntvct_elapsed_us(t0);
			return 0;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}
}

static int
emmc_read_sector_locked(uint32_t lba, uint8_t *buf)
{
	return emmc_read_sector_diag(lba, buf, NULL);
}

static bool emmc_cmd18_ok = true;
static int emmc_cmd18_fails;

/* Multi-block PIO read (CMD18 + explicit CMD12 stop) for large APFS/DSC reads; read-only. */
static int
emmc_read_multi_diag(uint32_t lba, uint32_t n_sec, uint8_t *buf, struct sdhci_diag *d)
{
	uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
	uint64_t until;
	struct sdhci_diag local;

	if (d == NULL) {
		d = &local;
	}
	d->step = 1;
	d->st = 0;
	d->st_end = 0;
	d->ps = 0;
	d->r0 = 0;
	d->words = 0;
	d->us = 0;

	if (sdhc1_va == 0) {
		return ENXIO;
	}
	until = cntvct_deadline_ms(100);
	while (mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT)) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->st_end = d->st;
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}
	uint32_t hcw = mmio_r32(sdhc1_va, SDHCI_HOST_CTRL_W);
	if (hcw & SDHCI_HOST_DMA_MASK) {
		mmio_w32(sdhc1_va, SDHCI_HOST_CTRL_W, hcw & ~SDHCI_HOST_DMA_MASK);
	}
	mmio_w32(sdhc1_va, SDHCI_INT_SIGNAL, 0);
	mmio_w32(sdhc1_va, SDHCI_INT_STATUS, 0xffffffffu);
	mmio_w32(sdhc1_va, SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);

	mmio_w16(sdhc1_va, SDHCI_BLOCK_SIZE, SECTOR_SIZE);
	mmio_w16(sdhc1_va, SDHCI_BLOCK_COUNT, (uint16_t)n_sec);
	mmio_w32(sdhc1_va, SDHCI_ARGUMENT, lba);
	mmio_w16(sdhc1_va, SDHCI_TRANSFER_MODE,
	    SDHCI_TRNS_MULTI | SDHCI_TRNS_BLK_CNT_EN | SDHCI_TRNS_READ);
	__asm__ volatile ("dsb sy" ::: "memory");
	mmio_w16(sdhc1_va, SDHCI_COMMAND, (18u << 8) | SDHCI_CMD_DATA | SDHCI_CMD_INDEX |
	    SDHCI_CMD_CRC | SDHCI_CMD_RESP_SHORT);
	__asm__ volatile ("dsb sy" ::: "memory");

	/* Wait for CMD18 response */
	d->step = 2;
	until = cntvct_deadline_ms(100);
	for (;;) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		d->st = st;
		if (st & SDHCI_INT_ERROR) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = st;
			d->us = cntvct_elapsed_us(t0);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_RESPONSE) {
			d->r0 = mmio_r32(sdhc1_va, SDHCI_RESPONSE);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE);
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = st;
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}

	/* Drain n_sec sectors */
	d->step = 3;
	for (uint32_t s = 0; s < n_sec; s++) {
		until = cntvct_deadline_ms(200);
		for (;;) {
			uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
			d->st = st;
			if (st & SDHCI_INT_ERROR) {
				d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
				d->st_end = st;
				d->us = cntvct_elapsed_us(t0);
				mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
				return EIO;
			}
			if (st & SDHCI_INT_DATA_AVAIL) {
				mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_DATA_AVAIL);
				break;
			}
			if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
				d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
				d->st_end = st;
				d->us = cntvct_elapsed_us(t0);
				return ETIMEDOUT;
			}
			__asm__ volatile ("yield");
		}
		uint8_t *dst = buf + s * SECTOR_SIZE;
		for (uint32_t i = 0; i < SECTOR_SIZE / 4u; i++) {
			uint32_t w = mmio_r32(sdhc1_va, SDHCI_BUFFER);
			dst[i * 4u + 0u] = (uint8_t)(w);
			dst[i * 4u + 1u] = (uint8_t)(w >> 8);
			dst[i * 4u + 2u] = (uint8_t)(w >> 16);
			dst[i * 4u + 3u] = (uint8_t)(w >> 24);
			d->words++;
		}
	}

	/* Explicit CMD12 STOP_TRANSMISSION (R1b) */
	d->step = 4;
	mmio_w32(sdhc1_va, SDHCI_ARGUMENT, 0);
	__asm__ volatile ("dsb sy" ::: "memory");
	mmio_w16(sdhc1_va, SDHCI_COMMAND, (12u << 8) | SDHCI_CMD_INDEX |
	    SDHCI_CMD_CRC | SDHCI_CMD_RESP_BUSY);
	__asm__ volatile ("dsb sy" ::: "memory");

	until = cntvct_deadline_ms(200);
	bool got_cmd = false, got_data_end = false;
	for (;;) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		d->st = st;
		if (st & SDHCI_INT_ERROR) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = st;
			d->us = cntvct_elapsed_us(t0);
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_RESPONSE) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE);
			got_cmd = true;
		}
		if (st & SDHCI_INT_DATA_END) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
			got_data_end = true;
		}
		if (got_cmd && got_data_end) {
			d->st_end = st;
			d->us = cntvct_elapsed_us(t0);
			return 0;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			d->ps = mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE);
			d->st_end = st;
			d->us = cntvct_elapsed_us(t0);
			return ETIMEDOUT;
		}
		__asm__ volatile ("yield");
	}
}

static int
emmc_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return emmc_ready ? 0 : ENXIO;
}

static int
emmc_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
emmc_ioctl_range(uint64_t sectors, u_long cmd, caddr_t data)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = SECTOR_SIZE;
		return 0;
	case DKIOCSETBLOCKSIZE:
		/* spec_open() sets 512 and back, and returns ENXIO if refused! */
		return (*(uint32_t *)data == SECTOR_SIZE) ? 0 : EINVAL;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = sectors;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = 256;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
emmc_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	return emmc_ioctl_range(emmc_sectors, cmd, data);
}

static int
userdata_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return userdata_ready ? 0 : ENXIO;
}

static int
userdata_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	return emmc_ioctl_range(userdata_sectors, cmd, data);
}

static void
emmc_strategy_range(struct buf *bp, bool ready, uint64_t base_lba, uint64_t max_sectors)
{
	uint64_t lba = (uint64_t)buf_blkno(bp);
	uint32_t count = buf_count(bp);
	caddr_t addr = (caddr_t)buf_dataptr(bp);
	bool mapped = false;
	int err = 0;

	if (!ready || (buf_flags(bp) & B_READ) == 0) {
		buf_seterror(bp, EROFS);
		buf_biodone(bp);
		return;
	}
	if ((count % SECTOR_SIZE) != 0 || lba + (count / SECTOR_SIZE) > max_sectors) {
		buf_seterror(bp, EINVAL);
		buf_biodone(bp);
		return;
	}
	if (addr == NULL) {
		if (buf_map(bp, &addr) != 0 || addr == NULL) {
			buf_seterror(bp, EIO);
			buf_biodone(bp);
			return;
		}
		mapped = true;
	}
	lck_mtx_lock(&emmc_lock);
	uint32_t total_sec = count / SECTOR_SIZE;
	uint32_t done_sec = 0;
	while (done_sec < total_sec) {
		uint32_t rem = total_sec - done_sec;
		uint32_t sec = (uint32_t)(base_lba + lba + done_sec);
		struct sdhci_diag d;

		if (emmc_cmd18_ok && rem > 1) {
			uint32_t chunk = rem > 128u ? 128u : rem;
			err = emmc_read_multi_diag(sec, chunk, (uint8_t *)addr + done_sec * SECTOR_SIZE, &d);
			if (err == 0) {
				done_sec += chunk;
				continue;
			}
			sdhci_swreset_lines(SDHCI_SWRST_CMD | SDHCI_SWRST_DATA);
			emmc_cmd18_fails++;
			if (emmc_cmd18_fails <= 2) {
				char line[96];
				snprintf(line, sizeof(line),
				    "sdhc1: cmd18 fallback lba=%u n=%u e=%d s=%u st=0x%x\n",
				    sec, chunk, err, d.step, d.st);
				loader_log_line(line);
			}
			if (emmc_cmd18_fails >= 2) {
				emmc_cmd18_ok = false;
			}
			err = 0;
		}
		for (int retry = 0; retry < 3; retry++) {
			err = emmc_read_sector_diag(sec, (uint8_t *)addr + done_sec * SECTOR_SIZE, &d);
			if (err == 0) {
				break;
			}
			sdhci_swreset_lines(SDHCI_SWRST_CMD | SDHCI_SWRST_DATA);
		}
		if (err != 0) {
			static int emmc_err_logs;
			if (emmc_err_logs < 8) {
				char line[96];
				emmc_err_logs++;
				snprintf(line, sizeof(line),
				    "emmc_err: lba=%u e=%d step=%u ps=0x%x st=0x%x\n",
				    sec, err, d.step, d.ps, d.st);
				loader_log_line(line);
			}
			break;
		}
		done_sec++;
	}
	lck_mtx_unlock(&emmc_lock);
	if (mapped) {
		buf_unmap(bp);
	}
	buf_setresid(bp, err ? count : 0);
	if (err) {
		buf_seterror(bp, err);
	}
	buf_biodone(bp);
}

static void
emmc_strategy(struct buf *bp)
{
	emmc_strategy_range(bp, emmc_ready, 0ULL, emmc_sectors);
}

static void
userdata_strategy(struct buf *bp)
{
	emmc_strategy_range(bp, userdata_ready, userdata_first_lba, userdata_sectors);
}

static int
emmc_bsize(__unused dev_t dev)
{
	return SECTOR_SIZE;
}

static int
emmc_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(emmc_strategy, NULL, dev, B_READ, minphys, uio, SECTOR_SIZE);
}

static int
userdata_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(userdata_strategy, NULL, dev, B_READ, minphys, uio, SECTOR_SIZE);
}

static const struct bdevsw emmc_bdevsw = {
	.d_open = emmc_open,
	.d_close = emmc_close,
	.d_strategy = emmc_strategy,
	.d_ioctl = emmc_ioctl,
	.d_dump = eno_dump,
	.d_psize = emmc_bsize,
	.d_type = D_DISK,
};

static const struct cdevsw emmc_cdevsw = {
	.d_open = emmc_open,
	.d_close = emmc_close,
	.d_read = emmc_read,
	.d_write = eno_rdwrt,
	.d_ioctl = emmc_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = NULL,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type = D_DISK,
};

static const struct bdevsw userdata_bdevsw = {
	.d_open = userdata_open,
	.d_close = emmc_close,
	.d_strategy = userdata_strategy,
	.d_ioctl = userdata_ioctl,
	.d_dump = eno_dump,
	.d_psize = emmc_bsize,
	.d_type = D_DISK,
};

static const struct cdevsw userdata_cdevsw = {
	.d_open = userdata_open,
	.d_close = emmc_close,
	.d_read = userdata_read,
	.d_write = eno_rdwrt,
	.d_ioctl = userdata_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = NULL,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type = D_DISK,
};

/* --- Minimal read-only bit-banged I2C for edt,edt-ft5306 (gpio10/11) ----- */
static void
i2c_delay(void)
{
	uint64_t f = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint64_t until = __builtin_arm_rsr64("CNTVCT_EL0") + (f / 200000u); /* ~5 us */
	while (__builtin_arm_rsr64("CNTVCT_EL0") < until) {
		__asm__ volatile ("yield");
	}
}

static void
pin_hi(uint32_t g)
{
	mmio_w32(tlmm_va, TLMM_CFG(g), mmio_r32(tlmm_va, TLMM_CFG(g)) & ~TLMM_OE);
}

static void
pin_lo(uint32_t g)
{
	mmio_w32(tlmm_va, TLMM_IO(g), mmio_r32(tlmm_va, TLMM_IO(g)) & ~TLMM_OUT_BIT);
	mmio_w32(tlmm_va, TLMM_CFG(g), mmio_r32(tlmm_va, TLMM_CFG(g)) | TLMM_OE);
}

static int
pin_get(uint32_t g)
{
	return (mmio_r32(tlmm_va, TLMM_IO(g)) & TLMM_IN_BIT) ? 1 : 0;
}

static void
i2c_start(void)
{
	pin_hi(PIN_I2C3_SDA);
	pin_hi(PIN_I2C3_SCL);
	i2c_delay();
	pin_lo(PIN_I2C3_SDA);
	i2c_delay();
	pin_lo(PIN_I2C3_SCL);
	i2c_delay();
}

static void
i2c_stop(void)
{
	pin_lo(PIN_I2C3_SDA);
	i2c_delay();
	pin_hi(PIN_I2C3_SCL);
	i2c_delay();
	pin_hi(PIN_I2C3_SDA);
	i2c_delay();
}

static int
i2c_write_byte(uint8_t b)
{
	for (int i = 7; i >= 0; i--) {
		if ((b >> i) & 1) {
			pin_hi(PIN_I2C3_SDA);
		} else {
			pin_lo(PIN_I2C3_SDA);
		}
		i2c_delay();
		pin_hi(PIN_I2C3_SCL);
		i2c_delay();
		pin_lo(PIN_I2C3_SCL);
		i2c_delay();
	}
	pin_hi(PIN_I2C3_SDA);
	i2c_delay();
	pin_hi(PIN_I2C3_SCL);
	i2c_delay();
	int ack = !pin_get(PIN_I2C3_SDA);
	pin_lo(PIN_I2C3_SCL);
	i2c_delay();
	return ack;
}

static uint8_t
i2c_read_byte(int send_ack)
{
	uint8_t b = 0;
	pin_hi(PIN_I2C3_SDA);
	for (int i = 7; i >= 0; i--) {
		i2c_delay();
		pin_hi(PIN_I2C3_SCL);
		i2c_delay();
		if (pin_get(PIN_I2C3_SDA)) {
			b |= (uint8_t)(1u << i);
		}
		pin_lo(PIN_I2C3_SCL);
	}
	if (send_ack) {
		pin_lo(PIN_I2C3_SDA);
	} else {
		pin_hi(PIN_I2C3_SDA);
	}
	i2c_delay();
	pin_hi(PIN_I2C3_SCL);
	i2c_delay();
	pin_lo(PIN_I2C3_SCL);
	pin_hi(PIN_I2C3_SDA);
	i2c_delay();
	return b;
}

static int
ft5x06_read_reg(uint8_t reg, uint8_t *out)
{
	i2c_start();
	if (!i2c_write_byte((FT5X06_ADDR << 1) | 0)) {
		i2c_stop();
		return -1;
	}
	if (!i2c_write_byte(reg)) {
		i2c_stop();
		return -1;
	}
	i2c_start();
	if (!i2c_write_byte((FT5X06_ADDR << 1) | 1)) {
		i2c_stop();
		return -1;
	}
	*out = i2c_read_byte(0);
	i2c_stop();
	return 0;
}

static int
i2c_probe_addr(uint8_t addr7)
{
	i2c_start();
	int ack = i2c_write_byte((uint8_t)(addr7 << 1));
	i2c_stop();
	return ack;
}

static void
probe_ft5x06_readonly(void)
{
	int32_t ts = 0;
	if (PE_parse_boot_argn("touchscreen", &ts, sizeof(ts)) && ts != 0) {
		/* drivers/board/ft5x06.c owns blsp1_i2c3 (0x38) and GPIOs 10/11/64/65. */
		return;
	}
	char line[160];
	uint32_t old_sda = mmio_r32(tlmm_va, TLMM_CFG(PIN_I2C3_SDA));
	uint32_t old_scl = mmio_r32(tlmm_va, TLMM_CFG(PIN_I2C3_SCL));
	uint32_t old_rst_cfg = mmio_r32(tlmm_va, TLMM_CFG(PIN_TSP_RST));
	uint32_t old_rst_io = mmio_r32(tlmm_va, TLMM_IO(PIN_TSP_RST));
	uint32_t old_int_cfg = mmio_r32(tlmm_va, TLMM_CFG(PIN_TSP_INT));
	uint8_t mode = 0, pts = 0, chip = 0, fw = 0, vid = 0;

	/* Switch gpio10/11 to GPIO input (func=0, pull-up=3, drv=0) temporarily */
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SDA), 0x3u);
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SCL), 0x3u);
	i2c_delay();

	snprintf(line, sizeof(line), "ft5x06: pre  SDA=%d SCL=%d INT=%d(cfg=0x%x) RST=%d(cfg=0x%x)\n",
	    pin_get(PIN_I2C3_SDA), pin_get(PIN_I2C3_SCL),
	    pin_get(PIN_TSP_INT), old_int_cfg, pin_get(PIN_TSP_RST), old_rst_cfg);
	klog_msg(line);

	/* M6b showed SDA=1 SCL=1 (pull-ups powered) while RST(g64)=0 (held in reset).
	 * Release active-low reset: drive LOW 15 ms, then HIGH 300 ms. */
	mmio_w32(tlmm_va, TLMM_IO(PIN_TSP_RST), old_rst_io & ~TLMM_OUT_BIT);
	mmio_w32(tlmm_va, TLMM_CFG(PIN_TSP_RST), TLMM_OE | 0x3u);
	spin_ms(15);
	mmio_w32(tlmm_va, TLMM_IO(PIN_TSP_RST), old_rst_io | TLMM_OUT_BIT);
	spin_ms(300);

	snprintf(line, sizeof(line), "ft5x06: post SDA=%d SCL=%d INT=%d RST=%d\n",
	    pin_get(PIN_I2C3_SDA), pin_get(PIN_I2C3_SCL),
	    pin_get(PIN_TSP_INT), pin_get(PIN_TSP_RST));
	klog_msg(line);

	bool found = false;
	if (ft5x06_read_reg(0x00, &mode) == 0 &&
	    ft5x06_read_reg(0xa3, &chip) == 0 &&
	    ft5x06_read_reg(0xa6, &fw) == 0 &&
	    ft5x06_read_reg(0xa8, &vid) == 0) {
		found = true;
		spin_ms(20);
		(void)ft5x06_read_reg(0x02, &pts);
		snprintf(line, sizeof(line), "ft5x06: FOUND 0x38! mode=0x%02x pts=%u chip=0x%02x fw=0x%02x vid=0x%02x\n",
		    mode, (unsigned)(pts & 0x0f), chip, fw, vid);
		klog_msg(line);
	} else {
		static const uint8_t addrs[] = { 0x38, 0x20, 0x5d, 0x14, 0x40, 0x48, 0x24 };
		int hits = 0;
		for (unsigned i = 0; i < sizeof(addrs); i++) {
			if (i2c_probe_addr(addrs[i])) {
				snprintf(line, sizeof(line), "ft5x06: ACK at 0x%02x\n", addrs[i]);
				klog_msg(line);
				hits++;
			}
		}
		if (hits == 0) {
			klog_msg("ft5x06: no ACK after RST=1 (pm8937_l10/l5 likely off in lk2nd)\n");
		}
	}

	/* Restore I2C3 mux; keep RST=1 if ft5x06 responded, else restore original RST state */
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SDA), old_sda);
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SCL), old_scl);
	if (!found) {
		mmio_w32(tlmm_va, TLMM_IO(PIN_TSP_RST), old_rst_io);
		mmio_w32(tlmm_va, TLMM_CFG(PIN_TSP_RST), old_rst_cfg);
	}
}

static uint64_t
rd_le64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) {
		v = (v << 8) | p[i];
	}
	return v;
}

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void hakios_karatep_sdhci_init(void);
void
hakios_karatep_sdhci_init(void)
{
	uint32_t enabled = 0;
	uint8_t sec[SECTOR_SIZE];
	char line[180];

	if (!PE_parse_boot_argn("sdhci_msm", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	sdhc1_va = ml_io_map(SDHC1_HC_BASE, SDHC_HC_SIZE);
	sdhc1_core_va = ml_io_map(SDHC1_CORE_BASE, SDHC1_CORE_SIZE);
	sdhc2_va = ml_io_map(SDHC2_HC_BASE, SDHC_HC_SIZE);
	tlmm_va = ml_io_map(TLMM_BASE, TLMM_SIZE);
	vm_offset_t gcc_va = ml_io_map(GCC_BASE, GCC_SIZE);
	if (sdhc1_va == 0 || sdhc1_core_va == 0 || sdhc2_va == 0 || tlmm_va == 0 || gcc_va == 0) {
		klog_msg("sdhci-msm: ml_io_map failed\n");
		return;
	}
	lck_mtx_init(&emmc_lock, &emmc_lck_grp, LCK_ATTR_NULL);

	/* Check GCC clock branch status BEFORE touching sdhc_1/sdhc_2 (reading an unclocked QCOM
	 * peripheral causes an immediate NoC/AXI SError -> TZ reset!). */
	uint32_t c1_ahb = mmio_r32(gcc_va, GCC_SDCC1_AHB_CBCR);
	uint32_t c1_app = mmio_r32(gcc_va, GCC_SDCC1_APPS_CBCR);
	uint32_t c2_ahb = mmio_r32(gcc_va, GCC_SDCC2_AHB_CBCR);
	snprintf(line, sizeof(line), "sdhci-msm: gcc sdcc1_ahb=0x%08x apps=0x%08x sdcc2_ahb=0x%08x\n",
	    c1_ahb, c1_app, c2_ahb);
	klog_msg(line);

	/* Report microSD card-detect status (gpio67 active-low, safe: TLMM is always clocked) */
	uint32_t sd2_cd = pin_get(PIN_SD2_CD);
	snprintf(line, sizeof(line), "sdhci-msm: sdhc2(SD) cd_gpio67=%u (%s)\n",
	    sd2_cd, sd2_cd == 0 ? "CARD INSERTED" : "empty");
	klog_msg(line);
	if ((c2_ahb & GCC_CBCR_CLK_OFF) == 0) {
		snprintf(line, sizeof(line), "sdhci-msm: sdhc2(SD) ver=0x%04x state=0x%08x\n",
		    mmio_r16(sdhc2_va, SDHCI_HOST_VERSION), mmio_r32(sdhc2_va, SDHCI_PRESENT_STATE));
		klog_msg(line);
	} else {
		klog_msg("sdhci-msm: sdhc2(SD) AHB clk OFF (skipped MMIO read safely)\n");
	}

	/* Ensure sdhc_1 AHB clock is ON before touching eMMC registers */
	if (c1_ahb & GCC_CBCR_CLK_OFF) {
		mmio_w32(gcc_va, GCC_SDCC1_AHB_CBCR, c1_ahb | GCC_CBCR_ENABLE);
		for (uint32_t t = 0; t < 100000; t++) {
			c1_ahb = mmio_r32(gcc_va, GCC_SDCC1_AHB_CBCR);
			if ((c1_ahb & GCC_CBCR_CLK_OFF) == 0) {
				break;
			}
			__asm__ volatile ("yield");
		}
	}
	if ((c1_ahb & GCC_CBCR_CLK_OFF) != 0) {
		klog_msg("sdhci-msm: sdhc1(eMMC) AHB clk stayed OFF (skipping CMD17 safely)\n");
		probe_ft5x06_readonly();
		return;
	}

	/* Report eMMC controller state and test read-only PIO CMD17 on sector 1 (GPT header) */
	snprintf(line, sizeof(line), "sdhci-msm: sdhc1(eMMC) ver=0x%04x state=0x%08x\n",
	    mmio_r16(sdhc1_va, SDHCI_HOST_VERSION), mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE));
	klog_msg(line);

	/* Only run PIO CMD17 if apps clock is also running */
	if ((c1_app & GCC_CBCR_CLK_OFF) != 0) {
		klog_msg("sdhci-msm: sdhc1(eMMC) apps clk OFF (skipping CMD17 safely)\n");
		probe_ft5x06_readonly();
		return;
	}

	/* Dump SDHCI HC + core + GCC RCG + PWRCTL state as left by lk2nd */
	uint32_t hcw = mmio_r32(sdhc1_va, SDHCI_HOST_CTRL_W);
	uint32_t clkw = mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W);
	uint32_t ist0 = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
	uint32_t ien0 = mmio_r32(sdhc1_va, SDHCI_INT_ENABLE);
	uint32_t isig0 = mmio_r32(sdhc1_va, SDHCI_INT_SIGNAL);
	uint32_t hctl2 = mmio_r32(sdhc1_va, SDHCI_HOST_CTRL2_W) >> 16;
	uint32_t pwr_st = mmio_r32(sdhc1_core_va, SDHC_CORE_PWRCTL_STATUS);
	uint32_t pwr_msk = mmio_r32(sdhc1_core_va, SDHC_CORE_PWRCTL_MASK);
	uint32_t pwr_ctl = mmio_r32(sdhc1_core_va, SDHC_CORE_PWRCTL_CTL);
	uint32_t hc_mode = mmio_r32(sdhc1_core_va, SDHC_CORE_HC_MODE);
	snprintf(line, sizeof(line), "sdhc1: hc=0x%02x pwr=0x%02x clk=0x%04x tout=0x%02x hc2=0x%04x\n",
	    hcw & 0xffu, (hcw >> 8) & 0xffu, clkw & 0xffffu, (clkw >> 16) & 0xffu, hctl2);
	klog_msg(line);
	snprintf(line, sizeof(line), "sdhc1: ist=0x%08x ien=0x%08x sig=0x%08x rcg=0x%x/0x%x\n",
	    ist0, ien0, isig0,
	    mmio_r32(gcc_va, GCC_SDCC1_APPS_CMD_RCGR),
	    mmio_r32(gcc_va, GCC_SDCC1_APPS_CFG_RCGR));
	klog_msg(line);
	snprintf(line, sizeof(line), "sdhc1-core: pwr=0x%02x clk=0x%02x st=0x%02x hcm=0x%x pctl=0x%x/0x%x/0x%x\n",
	    mmio_r32(sdhc1_core_va, SDHC_CORE_POWER),
	    mmio_r32(sdhc1_core_va, SDHC_CORE_CLOCK),
	    mmio_r32(sdhc1_core_va, SDHC_CORE_STATUS),
	    hc_mode, pwr_st, pwr_msk, pwr_ctl);
	klog_msg(line);
	/* Ack any pending PWRCTL bus/IO transition IRQ (standard sdhci-msm handshake) */
	if ((pwr_st & 0x0fu) != 0) {
		uint32_t ack = ((pwr_st & 0x03u) ? 0x1u : 0u) | ((pwr_st & 0x0cu) ? 0x4u : 0u);
		mmio_w32(sdhc1_core_va, SDHC_CORE_PWRCTL_CLEAR, pwr_st & 0x0fu);
		mmio_w32(sdhc1_core_va, SDHC_CORE_PWRCTL_CTL, ack);
		__asm__ volatile ("dsb sy" ::: "memory");
		snprintf(line, sizeof(line), "sdhc1: acked PWRCTL st=0x%x ack=0x%x -> 0x%x\n",
		    pwr_st, ack, mmio_r32(sdhc1_core_va, SDHC_CORE_PWRCTL_STATUS));
		klog_msg(line);
	}
	/* Ensure Qualcomm SDCC1 is in SDHCI HC mode (HC_MODE_EN = 1) */
	if ((hc_mode & HC_MODE_EN) == 0) {
		mmio_w32(sdhc1_core_va, SDHC_CORE_HC_MODE, hc_mode | HC_MODE_EN);
		__asm__ volatile ("dsb sy" ::: "memory");
		snprintf(line, sizeof(line), "sdhc1: enabled HC_MODE_EN -> 0x%x\n",
		    mmio_r32(sdhc1_core_va, SDHC_CORE_HC_MODE));
		klog_msg(line);
	}

	/* Ensure SDHCI internal clock, SD clock, bus power, and data timeout are enabled
	 * (byte 3 of CLK_CTRL_W is SW_RESET, always written as 0x00 here). */
	uint32_t new_hcw = hcw & ~SDHCI_HOST_DMA_MASK;
	if (((new_hcw >> 8) & SDHCI_PWR_ON) == 0) {
		new_hcw = (new_hcw & ~0xff00u) | ((SDHCI_PWR_180 | SDHCI_PWR_ON) << 8);
		klog_msg("sdhc1: enabled BUS_POWER (1.8V)\n");
	}
	if (new_hcw != hcw) {
		mmio_w32(sdhc1_va, SDHCI_HOST_CTRL_W, new_hcw);
	}
	uint32_t clk = clkw & 0xffffu;
	uint32_t tout = (clkw >> 16) & 0xffu;
	bool clk_changed = false;
	if ((clk & SDHCI_CLK_INT_EN) == 0) {
		clk |= SDHCI_CLK_INT_EN;
		mmio_w32(sdhc1_va, SDHCI_CLK_CTRL_W, (tout << 16) | clk);
		uint64_t until = cntvct_deadline_ms(50);
		while ((mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W) & SDHCI_CLK_INT_STABLE) == 0) {
			if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
				break;
			}
			__asm__ volatile ("yield");
		}
		clk = mmio_r32(sdhc1_va, SDHCI_CLK_CTRL_W) & 0xffffu;
		clk_changed = true;
	}
	if ((clk & SDHCI_CLK_SD_EN) == 0 && (clk & SDHCI_CLK_INT_STABLE) != 0) {
		clk |= SDHCI_CLK_SD_EN;
		clk_changed = true;
	}
	if (tout == 0) {
		tout = 0x0eu;
		clk_changed = true;
	}
	if (clk_changed) {
		mmio_w32(sdhc1_va, SDHCI_CLK_CTRL_W, (tout << 16) | clk);
		snprintf(line, sizeof(line), "sdhc1: updated clk=0x%04x tout=0x%02x\n", clk, tout);
		klog_msg(line);
	}

	snprintf(line, sizeof(line), "sdhc1: vspec=0x%08x func2=0x%08x\n",
	    mmio_r32(sdhc1_va, SDHCI_VENDOR_SPEC),
	    mmio_r32(sdhc1_va, SDHCI_VENDOR_SPEC_FUNC2));
	klog_msg(line);

	/* Clear stuck CMD/DATA inhibit lines safely (preserves power, clock, RCA, bus width) */
	if (mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT)) {
		sdhci_swreset_lines(SDHCI_SWRST_CMD | SDHCI_SWRST_DATA);
	}
	/* Also test reading SDHCI_INT_STATUS via CORE_PWRCTL_STATUS/FF_CLK if needed */
	snprintf(line, sizeof(line), "sdhc1: caps=0x%08x/0x%08x\n",
	    mmio_r32(sdhc1_va, 0x40), mmio_r32(sdhc1_va, 0x44));
	klog_msg(line);

	/* Probe card state with read-only CMD13 (RCA=1) */
	struct sdhci_diag d;
	int c13 = emmc_send_r1_diag(13, 0x00010000u, SDHCI_CMD_RESP_SHORT, &d);
	uint32_t card_state = (d.r0 >> 9) & 0xfu;
	snprintf(line, sizeof(line), "sdhc1: C13(1) e=%d s=%d st=0x%x/0x%x ps=0x%08x r0=0x%08x cs=%u %uus\n",
	    c13, d.step, d.st, d.st_end, d.ps, d.r0, card_state, d.us);
	klog_msg(line);
	if (c13 != 0 && (mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT))) {
		sdhci_swreset_lines(SDHCI_SWRST_CMD | SDHCI_SWRST_DATA);
		snprintf(line, sizeof(line), "sdhc1: after swrst ps=0x%08x ist=0x%08x r0=0x%08x\n",
		    mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE),
		    mmio_r32(sdhc1_va, SDHCI_INT_STATUS),
		    mmio_r32(sdhc1_va, SDHCI_RESPONSE));
		klog_msg(line);
		/* Retry CMD13 after clearing inhibit */
		c13 = emmc_send_r1_diag(13, 0x00010000u, SDHCI_CMD_RESP_SHORT, &d);
		card_state = (d.r0 >> 9) & 0xfu;
		snprintf(line, sizeof(line), "sdhc1: C13r e=%d s=%d st=0x%x/0x%x ps=0x%08x r0=0x%08x cs=%u %uus\n",
		    c13, d.step, d.st, d.st_end, d.ps, d.r0, card_state, d.us);
		klog_msg(line);
	}

	/* M9 showed vspec=0x00358b1c (HS400 SELECT_IN=6, MCLK_SEL=3) + hc2=0x0003 (HS200)
	 * stalls CMD_INHIBIT forever with st=0. Try clean 1-bit 390kHz RO init if C13 fails. */
	if (c13 != 0) {
		(void)emmc_reinit_low_speed();
	}

	if (mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT)) {
		sdhci_swreset_lines(SDHCI_SWRST_CMD | SDHCI_SWRST_DATA);
	}

	int err = emmc_read_sector_diag(1, sec, &d);
	if (err != 0) {
		snprintf(line, sizeof(line), "sdhc1: C17(1) e=%d s=%d st=0x%x/0x%x ps=0x%08x r0=0x%08x w=%u %uus\n",
		    err, d.step, d.st, d.st_end, d.ps, d.r0, d.words, d.us);
		klog_msg(line);
	} else if (memcmp(sec, "EFI PART", 8) != 0) {
		snprintf(line, sizeof(line), "sdhci-msm: eMMC lba=1 sig=%02x%02x%02x%02x (not EFI PART)\n",
		    sec[0], sec[1], sec[2], sec[3]);
		klog_msg(line);
	} else {
		/* Bump eMMC clock from 390kHz init to ~25MHz (div_n=4) for fast GPT/RO reads */
		(void)sdhci_set_clk_div(4u, 0x0eu);
		uint64_t last_usable = rd_le64(sec + 48);
		uint64_t part_lba = rd_le64(sec + 72);
		uint32_t nparts = rd_le32(sec + 80);
		emmc_sectors = last_usable + 34ULL;
		snprintf(line, sizeof(line), "sdhci-msm: eMMC GPT OK! ~%llu MB, %u entries (RO)\n",
		    (unsigned long long)((emmc_sectors * SECTOR_SIZE) >> 20), nparts);
		klog_msg(line);

		/* Print interesting partitions (userdata, cache, system, preload, boot, recovery, custom) */
		uint32_t shown = 0;
		for (uint32_t s = 0; s < 16 && shown < 14 && (s * 4) < nparts; s++) {
			if (emmc_read_sector_locked((uint32_t)(part_lba + s), sec) != 0) {
				break;
			}
			for (uint32_t e = 0; e < 4 && shown < 14; e++) {
				const uint8_t *ent = sec + e * 128u;
				uint64_t first = rd_le64(ent + 32);
				uint64_t last = rd_le64(ent + 40);
				if (first == 0 && last == 0) {
					continue;
				}
				char pname[37];
				for (int c = 0; c < 36; c++) {
					uint16_t ch = (uint16_t)ent[56 + c * 2] | ((uint16_t)ent[57 + c * 2] << 8);
					pname[c] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : 0;
				}
				pname[36] = 0;
				uint64_t mb = ((last - first + 1ULL) * SECTOR_SIZE) >> 20;
				if (strcmp(pname, "userdata") == 0) {
					userdata_first_lba = first;
					userdata_sectors = last - first + 1ULL;
				}
				if (mb >= 64) {
					snprintf(line, sizeof(line), "  GPT %-14s %llu..%llu (%llu MB)\n",
					    pname, (unsigned long long)first, (unsigned long long)last, (unsigned long long)mb);
					klog_msg(line);
					shown++;
				}
			}
		}

		emmc_bmajor = bdevsw_add(-1, &emmc_bdevsw);
		if (emmc_bmajor >= 0) {
			emmc_cmajor = cdevsw_add_with_bdev(-1, &emmc_cdevsw, emmc_bmajor);
		}
		if (emmc_bmajor >= 0 && emmc_cmajor >= 0 &&
		    devfs_make_node(makedev(emmc_bmajor, 0), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0400, "emmc0") != NULL &&
		    devfs_make_node(makedev(emmc_cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0400, "remmc0") != NULL) {
			emmc_ready = true;
			klog_msg("sdhci-msm: /dev/emmc0 + /dev/remmc0 ready (READ-ONLY)\n");
		}
		if (userdata_sectors > 0) {
			userdata_bmajor = bdevsw_add(-1, &userdata_bdevsw);
			if (userdata_bmajor >= 0) {
				userdata_cmajor = cdevsw_add_with_bdev(-1, &userdata_cdevsw, userdata_bmajor);
			}
			if (userdata_bmajor >= 0 && userdata_cmajor >= 0 &&
			    devfs_make_node(makedev(userdata_bmajor, 0), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0444, "userdata") != NULL &&
			    devfs_make_node(makedev(userdata_cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0444, "ruserdata") != NULL) {
				userdata_ready = true;
				if (emmc_read_sector_locked((uint32_t)userdata_first_lba, sec) == 0 &&
				    memcmp(sec + 32, "NXSB", 4) == 0) {
					klog_msg("sdhci-msm: /dev/userdata + /dev/ruserdata ready (APFS NXSB!)\n");
				} else {
					klog_msg("sdhci-msm: /dev/userdata + /dev/ruserdata ready (READ-ONLY)\n");
				}
			}
		}
	}

	probe_ft5x06_readonly();
}

/*
 * P3.6: Adreno 505 (MSM8937) bring-up probe, CP_BLIT & Stage-1 SMMU proof.
 * Boot-arg a5xx=<mode> (default 0 = off):
 *   1: enable OXILI/BIMC clocks (incl. gcc_bimc_gfx_clk 0x59034) and read gpu@1c00000
 *   2: mode 1 + enable smmu_cfg and read smmu@1c40000 (after GPU reads)
 *   3: mode 1 + write RBBM_SECVID_TRUST_CNTL=0 and read back (skips SMMU)
 *   4: both smmu@1c40000 read and RBBM_SECVID_TRUST_CNTL=0 write
 *   5: load a530_{pm4,pfp}.fw, minimal a5xx_hw_init (SMMU bypass PA), submit
 *      CP_ME_INIT + CP_NOP + CP_MEM_WRITE(0xCAFE5050) and poll fence + RPTR
 *   6: mode 5 + 64x64 RB5_R8G8B8A8_UNORM CP_BLIT (BLIT_OP_COPY) + CACHE_FLUSH_TS
 *      and CPU pixel verification (RB/CCU/UCHE/VBIF end-to-end)
 *   7: probe smmu@1c40000 GR0 (SMR0/S2CR0), GR1 (CBAR0/CBA2R0), and CB0
 *      writability reversibly (keeps sCR0.CLIENTPD=1 bypass enabled)
 *   8: Stage-1 3-level 4 KB SMMU CB0 translation proof (reversed dst pages)
 *      with CP_ME_INIT + CP_MEM_WRITE + 64x32 CP_BLIT + CACHE_FLUSH_TS
 * Verified offsets from msm8937.dtsi, gcc-msm8917.c, a5xx_gpu.c, smmu.h,
 * adreno.c, torvalds/linux a5xx.xml, adreno_pm4.xml, and mesa-22.3.0 fd5_blitter.c.
 */
#define A5XX_GPU_BASE                   0x01c00000ULL
#define A5XX_GPU_SIZE                   0x00040000ULL
#define A5XX_SMMU_BASE                  0x01c40000ULL
#define A5XX_SMMU_SIZE                  0x00010000ULL

#define GCC_GFX3D_CMD_RCGR              0x59000u
#define GCC_OXILI_GX_GDSCR              0x5901cu
#define GCC_OXILI_GFX3D_CBCR            0x59020u
#define GCC_OXILI_AHB_CBCR              0x59028u
#define GCC_BIMC_GPU_CBCR               0x59030u
#define GCC_BIMC_GFX_CBCR               0x59034u
#define GCC_OXILI_TIMER_CBCR            0x59040u
#define GCC_OXILI_CX_GDSCR              0x59044u
#define GCC_OXILI_AON_CBCR              0x5904cu
#define GCC_SMMU_CFG_EN_REG             0x4500cu
#define GCC_SMMU_CFG_EN_BIT             (1u << 12)
#define GCC_SMMU_CFG_HALT_REG           0x12038u

#define GDSC_SW_COLLAPSE                (1u << 0)
#define GDSC_PWR_ON                     (1u << 31)

/* Adreno SMMUv2 IDR7 offset (other GR0/GR1/CB offsets come from smmu.h) */
#define A5XX_SMMU_IDR7                  0x003cu

/* A5xx registers (byte offsets = torvalds/linux a5xx.xml word offset * 4) */
#define A5XX_RBBM_INTERFACE_HANG_INT_CNTL (0x002fu * 4u)
#define A5XX_RBBM_INT_0_MASK            (0x0038u * 4u)
#define A5XX_RBBM_SW_RESET_CMD          (0x0043u * 4u)
#define A5XX_RBBM_AHB_CNTL0             (0x0093u * 4u)
#define A5XX_RBBM_AHB_CNTL1             (0x0094u * 4u)
#define A5XX_RBBM_AHB_CNTL2             (0x0095u * 4u)
#define A5XX_RBBM_PERFCTR_CNTL          (0x0464u * 4u)
#define A5XX_RBBM_PERFCTR_RBBM_SEL_0    (0x046bu * 4u)
#define A5XX_RBBM_PERFCTR_GPU_BUSY_MASKED (0x046fu * 4u)
#define A5XX_RBBM_ALWAYSON_COUNTER_LO   (0x04d2u * 4u)
#define A5XX_RBBM_ALWAYSON_COUNTER_HI   (0x04d3u * 4u)
#define A5XX_RBBM_INT_0_STATUS          (0x04e1u * 4u)
#define A5XX_RBBM_STATUS                (0x04f5u * 4u)
#define A5XX_RBBM_STATUS3               (0x0530u * 4u)
#define A5XX_CP_RB_BASE                 (0x0800u * 4u)
#define A5XX_CP_RB_BASE_HI              (0x0801u * 4u)
#define A5XX_CP_RB_CNTL                 (0x0802u * 4u)
#define A5XX_CP_RB_RPTR                 (0x0806u * 4u)
#define A5XX_CP_RB_WPTR                 (0x0807u * 4u)
#define A5XX_CP_ROQ_THRESHOLDS_1        (0x081fu * 4u)
#define A5XX_CP_ROQ_THRESHOLDS_2        (0x0820u * 4u)
#define A5XX_CP_MEQ_THRESHOLDS          (0x0825u * 4u)
#define A5XX_CP_MERCIU_SIZE             (0x0826u * 4u)
#define A5XX_CP_PFP_ME_CNTL             (0x0832u * 4u)
#define A5XX_CP_CHICKEN_DBG             (0x0833u * 4u)
#define A5XX_CP_PFP_INSTR_BASE_LO       (0x0835u * 4u)
#define A5XX_CP_PFP_INSTR_BASE_HI       (0x0836u * 4u)
#define A5XX_CP_ME_INSTR_BASE_LO        (0x0838u * 4u)
#define A5XX_CP_ME_INSTR_BASE_HI        (0x0839u * 4u)
#define A5XX_CP_ADDR_MODE_CNTL          (0x0860u * 4u)
#define A5XX_CP_PROTECT(i)              ((0x0880u + (uint32_t)(i)) * 4u)
#define A5XX_CP_PROTECT_CNTL            (0x08a0u * 4u)
#define A5XX_CP_HW_FAULT                (0x0b1au * 4u)
#define A5XX_CP_PROTECT_STATUS          (0x0b1cu * 4u)
#define A5XX_CP_PERFCTR_CP_SEL_0        (0x0bb0u * 4u)
#define A5XX_VSC_ADDR_MODE_CNTL         (0x0bc1u * 4u)
#define A5XX_GRAS_ADDR_MODE_CNTL        (0x0c81u * 4u)
#define A5XX_RB_DBG_ECO_CNTL            (0x0cc4u * 4u)
#define A5XX_RB_ADDR_MODE_CNTL          (0x0cc5u * 4u)
#define A5XX_PC_DBG_ECO_CNTL            (0x0d00u * 4u)
#define A5XX_PC_ADDR_MODE_CNTL          (0x0d01u * 4u)
#define A5XX_HLSQ_ADDR_MODE_CNTL        (0x0e05u * 4u)
#define A5XX_VFD_ADDR_MODE_CNTL         (0x0e41u * 4u)
#define A5XX_VPC_DBG_ECO_CNTL           (0x0e60u * 4u)
#define A5XX_VPC_ADDR_MODE_CNTL         (0x0e61u * 4u)
#define A5XX_UCHE_ADDR_MODE_CNTL        (0x0e80u * 4u)
#define A5XX_UCHE_MODE_CNTL             (0x0e81u * 4u)
#define A5XX_UCHE_WRITE_THRU_BASE_LO    (0x0e87u * 4u)
#define A5XX_UCHE_WRITE_THRU_BASE_HI    (0x0e88u * 4u)
#define A5XX_UCHE_TRAP_BASE_LO          (0x0e89u * 4u)
#define A5XX_UCHE_TRAP_BASE_HI          (0x0e8au * 4u)
#define A5XX_UCHE_GMEM_RANGE_MIN_LO     (0x0e8bu * 4u)
#define A5XX_UCHE_GMEM_RANGE_MIN_HI     (0x0e8cu * 4u)
#define A5XX_UCHE_GMEM_RANGE_MAX_LO     (0x0e8du * 4u)
#define A5XX_UCHE_GMEM_RANGE_MAX_HI     (0x0e8eu * 4u)
#define A5XX_UCHE_CACHE_WAYS            (0x0e96u * 4u)
#define A5XX_SP_ADDR_MODE_CNTL          (0x0ec1u * 4u)
#define A5XX_TPL1_ADDR_MODE_CNTL        (0x0f01u * 4u)
#define A5XX_VBIF_ROUND_ROBIN_QOS_ARB   (0x3049u * 4u)
#define A5XX_RBBM_SECVID_TRUST_CONFIG   (0xf000u * 4u)
#define A5XX_RBBM_SECVID_TRUST_CNTL     (0xf400u * 4u)
#define A5XX_RBBM_SECVID_TSB_TRUSTED_BASE_LO (0xf800u * 4u)
#define A5XX_RBBM_SECVID_TSB_TRUSTED_BASE_HI (0xf801u * 4u)
#define A5XX_RBBM_SECVID_TSB_TRUSTED_SIZE    (0xf802u * 4u)
#define A5XX_RBBM_SECVID_TSB_CNTL            (0xf803u * 4u)
#define A5XX_RBBM_SECVID_TSB_ADDR_MODE_CNTL  (0xf810u * 4u)

/* 2D blit registers (torvalds/linux a5xx.xml word offsets, mesa-22.3.0 fd5_blitter.c) */
#define A5XX_REG_RB_MODE_CNTL           0x0cc6u
#define A5XX_REG_HLSQ_MODE_CNTL         0x0e06u
#define A5XX_REG_SP_MODE_CNTL           0x0ec2u
#define A5XX_REG_TPL1_MODE_CNTL         0x0f02u
#define A5XX_REG_RB_2D_BLIT_CNTL        0x2100u
#define A5XX_REG_RB_2D_SRC_INFO         0x2107u
#define A5XX_REG_RB_2D_DST_INFO         0x2110u
#define A5XX_REG_GRAS_2D_BLIT_CNTL      0x2180u
#define A5XX_REG_GRAS_2D_SRC_INFO       0x2181u
#define A5XX_REG_GRAS_2D_DST_INFO       0x2182u
#define A5XX_REG_UNKNOWN_2184           0x2184u
#define A5XX_REG_GRAS_CL_CNTL           0xe000u
#define A5XX_REG_RB_CNTL                0xe140u
#define A5XX_REG_RB_RENDER_CNTL         0xe141u

#define A5XX_PROTECT_RW_L2(_reg, _log2) \
	((1u << 30) | (1u << 29) | (((uint32_t)(_log2) & 0x1fu) << 24) | (((uint32_t)(_reg) << 2) & 0xfffffu))

/* PM4 Type-4 / Type-7 packets (torvalds/linux adreno_pm4.xml & adreno_gpu.h) */
#define A5XX_CP_TYPE4_PKT               0x40000000u
#define A5XX_CP_TYPE7_PKT               0x70000000u
#define A5XX_CP_NOP                     0x10u
#define A5XX_CP_WAIT_FOR_IDLE           0x26u
#define A5XX_CP_BLIT                    0x2cu
#define A5XX_CP_MEM_WRITE               0x3du
#define A5XX_CP_EVENT_WRITE             0x46u
#define A5XX_CP_ME_INIT                 0x48u
#define A5XX_CP_SET_RENDER_MODE         0x6cu
#define A5XX_EVENT_CACHE_FLUSH_TS       0x04u
#define A5XX_BLIT_OP_COPY               0x01u
#define A5XX_RENDER_MODE_BLIT2D         0x05u
#define A5XX_RENDER_MODE_END2D          0x08u
#define A5XX_RB5_R8G8B8A8_UNORM         0x30u
#define A5XX_CP_RB_CNTL_32K_NO_UPDATE   (12u | (2u << 8) | (1u << 27))
#define A5XX_FENCE_INIT                 0xDEADBEEFu
#define A5XX_FENCE_MAGIC                0xCAFE5050u
#define A5XX_BLIT_FENCE_MAGIC           0xBEEF5050u
#define A5XX_BLIT_W                     64u
#define A5XX_BLIT_H                     64u
#define A5XX_BLIT_PITCH                 (A5XX_BLIT_W * 4u)
#define A5XX_BLIT_BYTES                 (A5XX_BLIT_PITCH * A5XX_BLIT_H)

static inline uint32_t
a5xx_pm4_parity(uint32_t val)
{
	return (0x9669u >> (0xfu & (val ^ (val >> 4) ^ (val >> 8) ^ (val >> 12) ^
	    (val >> 16) ^ (val >> 20) ^ (val >> 24) ^ (val >> 28)))) & 1u;
}

static inline uint32_t
a5xx_pkt4(uint32_t reg_word, uint32_t cnt)
{
	return A5XX_CP_TYPE4_PKT | (cnt & 0x7fu) | (a5xx_pm4_parity(cnt) << 7) |
	    ((reg_word & 0x3ffffu) << 8) | (a5xx_pm4_parity(reg_word) << 27);
}

static inline uint32_t
a5xx_pkt7(uint32_t opcode, uint32_t cnt)
{
	return A5XX_CP_TYPE7_PKT | (cnt & 0x7fffu) | (a5xx_pm4_parity(cnt) << 15) |
	    ((opcode & 0x7fu) << 16) | (a5xx_pm4_parity(opcode) << 23);
}

static inline void
a5xx_w64(vm_offset_t gpu_va, uint32_t lo_off, uint64_t val)
{
	mmio_w32(gpu_va, lo_off, (uint32_t)(val & 0xffffffffu));
	mmio_w32(gpu_va, lo_off + 4u, (uint32_t)(val >> 32));
}

static bool
a5xx_gdsc_on(vm_offset_t gcc_va, uint32_t off, const char *name)
{
	uint32_t v = mmio_r32(gcc_va, off);
	char line[160];

	if ((v & GDSC_PWR_ON) == 0) {
		mmio_w32(gcc_va, off, v & ~GDSC_SW_COLLAPSE);
		__asm__ volatile ("dsb sy" ::: "memory");
		uint64_t until = cntvct_deadline_ms(10);
		while ((v = mmio_r32(gcc_va, off)), (v & GDSC_PWR_ON) == 0) {
			if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
				break;
			}
			__asm__ volatile ("yield");
		}
	}
	snprintf(line, sizeof(line), "a5xx: gdsc %s (gcc+0x%x) = 0x%08x (%s)\n",
	    name, off, v, (v & GDSC_PWR_ON) ? "ON" : "OFF");
	klog_msg(line);
	return (v & GDSC_PWR_ON) != 0;
}

static bool
a5xx_cbcr_on(vm_offset_t gcc_va, uint32_t en_off, uint32_t en_bit, uint32_t halt_off, const char *name)
{
	uint32_t ev = mmio_r32(gcc_va, en_off);
	uint32_t hv = mmio_r32(gcc_va, halt_off);
	char line[160];

	if ((hv & GCC_CBCR_CLK_OFF) != 0) {
		mmio_w32(gcc_va, en_off, ev | en_bit);
		__asm__ volatile ("dsb sy" ::: "memory");
		uint64_t until = cntvct_deadline_ms(10);
		while ((hv = mmio_r32(gcc_va, halt_off)), (hv & GCC_CBCR_CLK_OFF) != 0) {
			if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
				break;
			}
			__asm__ volatile ("yield");
		}
	}
	snprintf(line, sizeof(line), "a5xx: clk %s en(0x%x)=0x%08x halt(0x%x)=0x%08x (%s)\n",
	    name, en_off, mmio_r32(gcc_va, en_off), halt_off, hv,
	    (hv & GCC_CBCR_CLK_OFF) == 0 ? "ON" : "OFF");
	klog_msg(line);
	return (hv & GCC_CBCR_CLK_OFF) == 0;
}

static uint32_t
a5xx_log_r32(vm_offset_t base, uint32_t off, const char *label)
{
	char line[128];

	snprintf(line, sizeof(line), "a5xx: read %s (0x%x)\n", label, off);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t v = mmio_r32(base, off);
	__asm__ volatile ("dsb sy" ::: "memory");
	snprintf(line, sizeof(line), "a5xx: %s (0x%x) = 0x%08x\n", label, off, v);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}

static void
a5xx_dump_cp_state(vm_offset_t gpu_va, const char *tag)
{
	char line[220];

	__asm__ volatile ("dsb sy" ::: "memory");
	snprintf(line, sizeof(line),
	    "a5xx: [%s] st=0x%08x st3=0x%08x int0=0x%08x rptr=%u wptr=%u hwf=0x%08x prot=0x%08x trust=0x%08x\n",
	    tag,
	    mmio_r32(gpu_va, A5XX_RBBM_STATUS),
	    mmio_r32(gpu_va, A5XX_RBBM_STATUS3),
	    mmio_r32(gpu_va, A5XX_RBBM_INT_0_STATUS),
	    mmio_r32(gpu_va, A5XX_CP_RB_RPTR),
	    mmio_r32(gpu_va, A5XX_CP_RB_WPTR),
	    mmio_r32(gpu_va, A5XX_CP_HW_FAULT),
	    mmio_r32(gpu_va, A5XX_CP_PROTECT_STATUS),
	    mmio_r32(gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL));
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
a5xx_wait_cp_idle(vm_offset_t gpu_va, uint32_t wptr, uint32_t timeout_ms)
{
	uint64_t until = cntvct_deadline_ms(timeout_ms);

	for (;;) {
		uint32_t rptr = mmio_r32(gpu_va, A5XX_CP_RB_RPTR);
		uint32_t st = mmio_r32(gpu_va, A5XX_RBBM_STATUS);
		if (rptr == wptr && (st & ~1u) == 0u) {
			return true;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			return false;
		}
		__asm__ volatile ("yield");
	}
}

static void
a5xx_hw_init_regs(vm_offset_t gpu_va, uint64_t rb_addr, uint64_t pm4_addr, uint64_t pfp_addr)
{
	/* Minimal a5xx_hw_init (matching karatep-mainline/linux a5xx_gpu.c:709-971) */
	mmio_w32(gpu_va, A5XX_RBBM_SW_RESET_CMD, 1u);
	(void)mmio_r32(gpu_va, A5XX_RBBM_SW_RESET_CMD);
	mmio_w32(gpu_va, A5XX_RBBM_SW_RESET_CMD, 0u);
	hakios_barrier();

	mmio_w32(gpu_va, A5XX_VBIF_ROUND_ROBIN_QOS_ARB, 0x3u);
	mmio_w32(gpu_va, A5XX_RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffffu);
	mmio_w32(gpu_va, A5XX_RBBM_AHB_CNTL0, 0x1u);
	mmio_w32(gpu_va, A5XX_RBBM_INTERFACE_HANG_INT_CNTL, (1u << 30) | 0xffffu);
	mmio_w32(gpu_va, A5XX_RBBM_PERFCTR_CNTL, 0x1u);
	mmio_w32(gpu_va, A5XX_CP_PERFCTR_CP_SEL_0, 0u);
	mmio_w32(gpu_va, A5XX_RBBM_PERFCTR_RBBM_SEL_0, 6u);
	mmio_w32(gpu_va, A5XX_UCHE_CACHE_WAYS, 0x2u);

	const uint64_t uche_trap = 0x0001ffffffff0000ull;
	a5xx_w64(gpu_va, A5XX_UCHE_TRAP_BASE_LO, uche_trap);
	a5xx_w64(gpu_va, A5XX_UCHE_WRITE_THRU_BASE_LO, uche_trap);
	a5xx_w64(gpu_va, A5XX_UCHE_GMEM_RANGE_MIN_LO, 0x00100000ull);
	a5xx_w64(gpu_va, A5XX_UCHE_GMEM_RANGE_MAX_LO, 0x00121fffull);

	/* A505 CP queue thresholds and ECO controls */
	mmio_w32(gpu_va, A5XX_CP_MEQ_THRESHOLDS, 0x20u);
	mmio_w32(gpu_va, A5XX_CP_MERCIU_SIZE, 0x400u);
	mmio_w32(gpu_va, A5XX_CP_ROQ_THRESHOLDS_2, 0x40000030u);
	mmio_w32(gpu_va, A5XX_CP_ROQ_THRESHOLDS_1, 0x20100d0au);
	mmio_w32(gpu_va, A5XX_PC_DBG_ECO_CNTL, (0x100u << 11) | (0x100u << 22));
	mmio_w32(gpu_va, A5XX_RB_DBG_ECO_CNTL, mmio_r32(gpu_va, A5XX_RB_DBG_ECO_CNTL) | (1u << 9));
	mmio_w32(gpu_va, A5XX_UCHE_MODE_CNTL, (1u << 29));
	mmio_w32(gpu_va, A5XX_CP_CHICKEN_DBG, 0x02000000u);
	mmio_w32(gpu_va, A5XX_RBBM_AHB_CNTL1, 0xa6ffffffu);
	mmio_w32(gpu_va, A5XX_RBBM_AHB_CNTL2, 0x0000003fu);
	mmio_w32(gpu_va, A5XX_VPC_DBG_ECO_CNTL, mmio_r32(gpu_va, A5XX_VPC_DBG_ECO_CNTL) | (1u << 10));

	/* Register protection table matching a5xx_gpu.c:866-907 */
	mmio_w32(gpu_va, A5XX_CP_PROTECT_CNTL, 0x7u);
	mmio_w32(gpu_va, A5XX_CP_PROTECT(0), A5XX_PROTECT_RW_L2(0x04, 2));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(1), A5XX_PROTECT_RW_L2(0x08, 3));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(2), A5XX_PROTECT_RW_L2(0x10, 4));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(3), A5XX_PROTECT_RW_L2(0x20, 5));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(4), A5XX_PROTECT_RW_L2(0x40, 6));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(5), A5XX_PROTECT_RW_L2(0x80, 6));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(6), A5XX_PROTECT_RW_L2(0xf800, 4));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(7), A5XX_PROTECT_RW_L2(0xf400, 1));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(8), A5XX_PROTECT_RW_L2(0x800, 6));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(9), A5XX_PROTECT_RW_L2(0x840, 3));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(10), A5XX_PROTECT_RW_L2(0x880, 5));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(11), A5XX_PROTECT_RW_L2(0xaa0, 0));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(12), A5XX_PROTECT_RW_L2(0xcc0, 0));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(13), A5XX_PROTECT_RW_L2(0xcf0, 1));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(14), A5XX_PROTECT_RW_L2(0xe68, 3));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(15), A5XX_PROTECT_RW_L2(0xe70, 4));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(16), A5XX_PROTECT_RW_L2(0xe80, 4));
	mmio_w32(gpu_va, A5XX_CP_PROTECT(17), A5XX_PROTECT_RW_L2(0x10000, 15));

	mmio_w32(gpu_va, A5XX_RBBM_SECVID_TSB_CNTL, 0u);
	a5xx_w64(gpu_va, A5XX_RBBM_SECVID_TSB_TRUSTED_BASE_LO, 0u);
	mmio_w32(gpu_va, A5XX_RBBM_SECVID_TSB_TRUSTED_SIZE, 0u);

	/* 64-bit addressing mode across all GPU blocks */
	mmio_w32(gpu_va, A5XX_CP_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_VSC_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_GRAS_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_RB_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_PC_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_HLSQ_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_VFD_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_VPC_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_UCHE_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_SP_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_TPL1_ADDR_MODE_CNTL, 1u);
	mmio_w32(gpu_va, A5XX_RBBM_SECVID_TSB_ADDR_MODE_CNTL, 1u);

	a5xx_w64(gpu_va, A5XX_CP_ME_INSTR_BASE_LO, pm4_addr);
	a5xx_w64(gpu_va, A5XX_CP_PFP_INSTR_BASE_LO, pfp_addr);
	a5xx_w64(gpu_va, A5XX_CP_RB_BASE, rb_addr);
	mmio_w32(gpu_va, A5XX_CP_RB_CNTL, A5XX_CP_RB_CNTL_32K_NO_UPDATE);
	mmio_w32(gpu_va, A5XX_CP_RB_WPTR, 0u);
	mmio_w32(gpu_va, A5XX_RBBM_INT_0_MASK, 0u);
	hakios_barrier();
}

static void
a5xx_p33_fence_test(vm_offset_t gpu_va, bool run_blit)
{
	const vm_size_t dma_bytes = 0x38000u; /* 224 KB: 32 KB-aligned RB + fw + fence + src + dst */
	vm_offset_t dma_va = 0;
	char line[200];

	klog_msg("a5xx: P3.3 starting minimal a5xx_hw_init + CP_ME_INIT + CP_NOP + CP_MEM_WRITE\n");
	if (kmem_alloc_contig(kernel_map, &dma_va, dma_bytes, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS || dma_va == 0) {
		klog_msg("a5xx: P3.3 kmem_alloc_contig failed\n");
		return;
	}
	uint64_t dma_pa = kvtophys(dma_va);
	if (dma_pa == 0) {
		klog_msg("a5xx: P3.3 kvtophys returned 0\n");
		kmem_free(kernel_map, dma_va, dma_bytes);
		return;
	}
	for (vm_size_t off = PAGE_SIZE; off < dma_bytes; off += PAGE_SIZE) {
		uint64_t p = kvtophys(dma_va + off);
		if (p != dma_pa + off) {
			snprintf(line, sizeof(line), "a5xx: P3.3 DMA non-contiguous at +0x%lx (%#llx != %#llx)\n",
			    (unsigned long)off, (unsigned long long)p, (unsigned long long)(dma_pa + off));
			klog_msg(line);
			kmem_free(kernel_map, dma_va, dma_bytes);
			return;
		}
	}

	uint64_t rb_off = (0x8000ull - (dma_pa & 0x7fffull)) & 0x7fffull;
	vm_offset_t rb_va = dma_va + (vm_offset_t)rb_off;
	uint64_t rb_pa = dma_pa + rb_off;
	vm_offset_t pm4_va = rb_va + 0x8000u;
	uint64_t pm4_pa = rb_pa + 0x8000u;
	vm_offset_t pfp_va = rb_va + 0x10000u;
	uint64_t pfp_pa = rb_pa + 0x10000u;
	volatile uint32_t *fence = (volatile uint32_t *)(rb_va + 0x18000u);
	uint64_t fence_pa = rb_pa + 0x18000u;
	uint32_t *src_px = (uint32_t *)(rb_va + 0x19000u);
	uint64_t src_pa = rb_pa + 0x19000u;
	uint32_t *dst_px = (uint32_t *)(rb_va + 0x1d000u);
	uint64_t dst_pa = rb_pa + 0x1d000u;
	uint32_t *rb = (uint32_t *)rb_va;

	memcpy((void *)pm4_va, a530_pm4_fw, sizeof(a530_pm4_fw));
	memcpy((void *)pfp_va, a530_pfp_fw, sizeof(a530_pfp_fw));
	*fence = A5XX_FENCE_INIT;
	for (uint32_t y = 0; y < A5XX_BLIT_H; y++) {
		for (uint32_t x = 0; x < A5XX_BLIT_W; x++) {
			uint32_t idx = y * A5XX_BLIT_W + x;
			src_px[idx] = 0xa5000000u ^ (y << 16) ^ (x << 8) ^ (x + y);
			dst_px[idx] = 0x55aa55aau;
		}
	}
	hakios_cache_flush(dma_va, dma_va + dma_bytes);

	snprintf(line, sizeof(line),
	    "a5xx: P3.3 dma rb=%#llx pm4=%#llx(%luB) pfp=%#llx(%luB) fence=%#llx(init=0x%08x)\n",
	    (unsigned long long)rb_pa,
	    (unsigned long long)pm4_pa, (unsigned long)sizeof(a530_pm4_fw),
	    (unsigned long long)pfp_pa, (unsigned long)sizeof(a530_pfp_fw),
	    (unsigned long long)fence_pa, *fence);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	a5xx_hw_init_regs(gpu_va, rb_pa, pm4_pa, pfp_pa);

	a5xx_dump_cp_state(gpu_va, "pre-me-init");

	/* Stage A: release PFP/ME and submit CP_ME_INIT (A505 workaround 0x0b) */
	uint32_t wptr = 0;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_ME_INIT, 8);
	rb[wptr++] = 0x0000002fu;
	rb[wptr++] = 0x00000003u;
	rb[wptr++] = 0x20000000u;
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = 0x0000000bu;
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = 0x00000000u;
	hakios_cache_clean(rb_va, rb_va + 0x100u);

	klog_msg("a5xx: P3.3 releasing CP_PFP_ME_CNTL=0 and submitting CP_ME_INIT\n");
	hakios_barrier();
	mmio_w32(gpu_va, A5XX_CP_PFP_ME_CNTL, 0u);
	hakios_barrier();
	mmio_w32(gpu_va, A5XX_CP_RB_WPTR, wptr);
	hakios_barrier();

	bool me_ok = a5xx_wait_cp_idle(gpu_va, wptr, 50u);
	a5xx_dump_cp_state(gpu_va, me_ok ? "post-me-init-ok" : "post-me-init-timeout");
	if (!me_ok) {
		klog_msg("a5xx: P3.3 CP_ME_INIT timed out; stopping before CP_MEM_WRITE\n");
		return;
	}

	/* Stage B: drop secure mode (proven writable on A505) and submit CP_NOP + CP_MEM_WRITE */
	mmio_w32(gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL, 0u);
	hakios_barrier();

	uint32_t w_start = wptr;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_NOP, 1);
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_MEM_WRITE, 3);
	rb[wptr++] = (uint32_t)(fence_pa & 0xffffffffu);
	rb[wptr++] = (uint32_t)(fence_pa >> 32);
	rb[wptr++] = A5XX_FENCE_MAGIC;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_WAIT_FOR_IDLE, 0);
	hakios_cache_clean(rb_va + w_start * 4u, rb_va + wptr * 4u + 64u);
	hakios_cache_flush((uintptr_t)fence, (uintptr_t)fence + 64u);

	klog_msg("a5xx: P3.3 submitting CP_NOP + CP_MEM_WRITE(0xCAFE5050) + CP_WAIT_FOR_IDLE\n");
	mmio_w32(gpu_va, A5XX_CP_RB_WPTR, wptr);
	hakios_barrier();

	bool fence_ok = false;
	uint32_t fval = A5XX_FENCE_INIT;
	uint64_t until = cntvct_deadline_ms(50u);
	for (;;) {
		hakios_cache_invalidate((uintptr_t)fence, (uintptr_t)fence + 64u);
		fval = *fence;
		if (fval == A5XX_FENCE_MAGIC) {
			fence_ok = true;
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			break;
		}
		__asm__ volatile ("yield");
	}
	bool idle_ok = a5xx_wait_cp_idle(gpu_va, wptr, 20u);
	a5xx_dump_cp_state(gpu_va, fence_ok ? "post-fence-ok" : "post-fence-timeout");
	snprintf(line, sizeof(line),
	    "a5xx: P3.3 FENCE %s: fence=0x%08x (expect 0x%08x) idle=%d rptr=%u wptr=%u\n",
	    fence_ok ? "PASS" : "TIMEOUT", fval, A5XX_FENCE_MAGIC, idle_ok ? 1 : 0,
	    mmio_r32(gpu_va, A5XX_CP_RB_RPTR), wptr);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	if (!run_blit || !fence_ok || !idle_ok) {
		return;
	}

	/* Stage C: 64x64 linear RB5_R8G8B8A8_UNORM CP_BLIT copy (mesa-22.3.0 fd5_blitter.c) */
	const uint32_t surf_info = A5XX_RB5_R8G8B8A8_UNORM; /* TILE5_LINEAR=0, WZYX=0 */
	const uint32_t surf_size = (A5XX_BLIT_PITCH >> 6) | ((A5XX_BLIT_BYTES >> 6) << 16);
	const uint32_t xy2 = (A5XX_BLIT_W - 1u) | ((A5XX_BLIT_H - 1u) << 16);

	snprintf(line, sizeof(line),
	    "a5xx: P3.4 CP_BLIT 64x64 src=%#llx dst=%#llx size=0x%08x\n",
	    (unsigned long long)src_pa, (unsigned long long)dst_pa, surf_size);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	w_start = wptr;
	/* emit_setup() from mesa-22.3.0/src/gallium/drivers/freedreno/a5xx/fd5_blitter.c */
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_RENDER_CNTL, 1);    rb[wptr++] = 0x00000008u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_2D_BLIT_CNTL, 1);   rb[wptr++] = 0x86000000u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_2D_BLIT_CNTL, 1); rb[wptr++] = 0x86000000u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_UNKNOWN_2184, 1);      rb[wptr++] = 0x00000009u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_CNTL, 1);           rb[wptr++] = (1u << 17);
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_MODE_CNTL, 1);      rb[wptr++] = 0x00000004u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_SP_MODE_CNTL, 1);      rb[wptr++] = 0x0000000cu;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_TPL1_MODE_CNTL, 1);    rb[wptr++] = 0x00000344u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_HLSQ_MODE_CNTL, 1);    rb[wptr++] = 0x00000002u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_CL_CNTL, 1);      rb[wptr++] = 0x00000181u;

	/* emit_blit() from fd5_blitter.c */
	rb[wptr++] = a5xx_pkt7(A5XX_CP_SET_RENDER_MODE, 1);    rb[wptr++] = A5XX_RENDER_MODE_BLIT2D;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_2D_SRC_INFO, 9);
	rb[wptr++] = surf_info;
	rb[wptr++] = (uint32_t)(src_pa & 0xffffffffu);
	rb[wptr++] = (uint32_t)(src_pa >> 32);
	rb[wptr++] = surf_size;
	rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_2D_SRC_INFO, 1);  rb[wptr++] = surf_info;

	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_2D_DST_INFO, 9);
	rb[wptr++] = surf_info;
	rb[wptr++] = (uint32_t)(dst_pa & 0xffffffffu);
	rb[wptr++] = (uint32_t)(dst_pa >> 32);
	rb[wptr++] = surf_size;
	rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_2D_DST_INFO, 1);  rb[wptr++] = surf_info;

	rb[wptr++] = a5xx_pkt7(A5XX_CP_BLIT, 5);
	rb[wptr++] = A5XX_BLIT_OP_COPY;
	rb[wptr++] = 0u;
	rb[wptr++] = xy2;
	rb[wptr++] = 0u;
	rb[wptr++] = xy2;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_SET_RENDER_MODE, 1);    rb[wptr++] = A5XX_RENDER_MODE_END2D;

	/* Flush CCU/RB caches to DRAM and signal completion via CACHE_FLUSH_TS (no IRQ bit). */
	rb[wptr++] = a5xx_pkt7(A5XX_CP_EVENT_WRITE, 4);
	rb[wptr++] = A5XX_EVENT_CACHE_FLUSH_TS;
	rb[wptr++] = (uint32_t)(fence_pa & 0xffffffffu);
	rb[wptr++] = (uint32_t)(fence_pa >> 32);
	rb[wptr++] = A5XX_BLIT_FENCE_MAGIC;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_WAIT_FOR_IDLE, 0);

	hakios_cache_clean(rb_va + w_start * 4u, rb_va + wptr * 4u + 64u);
	hakios_cache_flush((uintptr_t)fence, (uintptr_t)fence + 64u);
	hakios_cache_flush((uintptr_t)dst_px, (uintptr_t)dst_px + A5XX_BLIT_BYTES);
	hakios_barrier();

	mmio_w32(gpu_va, A5XX_CP_RB_WPTR, wptr);
	hakios_barrier();

	bool blit_ok = false;
	uint32_t bfval = 0;
	until = cntvct_deadline_ms(100u);
	for (;;) {
		hakios_cache_invalidate((uintptr_t)fence, (uintptr_t)fence + 64u);
		bfval = *fence;
		if (bfval == A5XX_BLIT_FENCE_MAGIC) {
			blit_ok = true;
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			break;
		}
		__asm__ volatile ("yield");
	}
	bool blit_idle = a5xx_wait_cp_idle(gpu_va, wptr, 20u);
	hakios_cache_invalidate((uintptr_t)dst_px, (uintptr_t)dst_px + A5XX_BLIT_BYTES);

	uint32_t total_px = A5XX_BLIT_W * A5XX_BLIT_H;
	uint32_t matched = 0;
	int first_bad = -1;
	for (uint32_t i = 0; i < total_px; i++) {
		if (dst_px[i] == src_px[i]) {
			matched++;
		} else if (first_bad < 0) {
			first_bad = (int)i;
		}
	}
	a5xx_dump_cp_state(gpu_va, blit_ok ? "post-blit-ok" : "post-blit-timeout");
	snprintf(line, sizeof(line),
	    "a5xx: P3.4 BLIT %s: fence=0x%08x idle=%d match=%u/%u dst0=0x%08x dst1=0x%08x src0=0x%08x src1=0x%08x bad=%d\n",
	    (blit_ok && matched == total_px) ? "PASS" : "FAIL",
	    bfval, blit_idle ? 1 : 0, matched, total_px,
	    dst_px[0], dst_px[1], src_px[0], src_px[1], first_bad);
	klog_msg(line);
	if (first_bad >= 0) {
		snprintf(line, sizeof(line),
		    "a5xx: P3.4 first mismatch idx=%d got=0x%08x want=0x%08x\n",
		    first_bad, dst_px[first_bad], src_px[first_bad]);
		klog_msg(line);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
a5xx_smmu_rw_test(vm_offset_t smmu_va, uint32_t off, uint32_t test_val, const char *label)
{
	char line[160];
	uint32_t orig = a5xx_log_r32(smmu_va, off, label);

	snprintf(line, sizeof(line), "a5xx: write %s (0x%x) 0x%08x -> 0x%08x\n",
	    label, off, orig, test_val);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");
	mmio_w32(smmu_va, off, test_val);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t got = mmio_r32(smmu_va, off);
	__asm__ volatile ("dsb sy" ::: "memory");
	snprintf(line, sizeof(line), "a5xx: verify %s (0x%x) got=0x%08x want=0x%08x (%s)\n",
	    label, off, got, test_val, (got == test_val) ? "WRITABLE" : "MASKED/RO");
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");
	mmio_w32(smmu_va, off, orig);
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
a5xx_p35_smmu_cb0_probe(vm_offset_t gcc_va, vm_offset_t smmu_va)
{
	char line[160];

	klog_msg("a5xx: P3.5 SMMU GR0/GR1/CB0 reversible writability probe (CLIENTPD stays 1)\n");
	if (!a5xx_cbcr_on(gcc_va, GCC_SMMU_CFG_EN_REG, GCC_SMMU_CFG_EN_BIT,
	    GCC_SMMU_CFG_HALT_REG, "smmu_cfg")) {
		klog_msg("a5xx: P3.5 smmu_cfg clk OFF; stopping safely\n");
		return;
	}
	uint32_t scr0 = a5xx_log_r32(smmu_va, SMMU_SCR0, "smmu.sCR0");
	(void)a5xx_log_r32(smmu_va, SMMU_IDR0, "smmu.IDR0");
	uint32_t idr1 = a5xx_log_r32(smmu_va, SMMU_IDR1, "smmu.IDR1");
	(void)a5xx_log_r32(smmu_va, A5XX_SMMU_IDR7, "smmu.IDR7");
	(void)a5xx_log_r32(smmu_va, SMMU_SGFSR, "smmu.SGFSR");
	(void)a5xx_log_r32(smmu_va, SMMU_SGFSYNR1, "smmu.SGFSYNR1");

	uint32_t pg = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t npg = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t gr1_off = pg;
	uint32_t cb0_off = pg * npg;
	snprintf(line, sizeof(line),
	    "a5xx: P3.5 layout pg=0x%x npg=%u gr1=0x%x cb0=0x%x numcb=%u scr0=0x%08x\n",
	    pg, npg, gr1_off, cb0_off, idr1 & 0xffu, scr0);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	if (cb0_off + 0x100u > A5XX_SMMU_SIZE || gr1_off + 0x810u > cb0_off) {
		klog_msg("a5xx: P3.5 computed SMMU layout out of range; stopping safely\n");
		return;
	}

	/* Snapshot all 4 SMR/S2CR/CBAR/CBA2R slots as firmware left them. */
	for (uint32_t i = 0; i < 4u; i++) {
		snprintf(line, sizeof(line),
		    "a5xx: P3.5 slot%u smr=0x%08x s2cr=0x%08x cbar=0x%08x cba2r=0x%08x\n",
		    i,
		    mmio_r32(smmu_va, SMMU_SMR(i)),
		    mmio_r32(smmu_va, SMMU_S2CR(i)),
		    mmio_r32(smmu_va, gr1_off + SMMU_CBAR(i)),
		    mmio_r32(smmu_va, gr1_off + SMMU_CBA2R(i)));
		klog_msg(line);
		__asm__ volatile ("dsb sy" ::: "memory");
	}

	/* Reversible global register write tests (S2CR uses BYPASS type=1 for safety). */
	a5xx_smmu_rw_test(smmu_va, SMMU_SMR(0), 0x80000000u, "smmu.SMR0");
	a5xx_smmu_rw_test(smmu_va, SMMU_S2CR(0), (1u << 16), "smmu.S2CR0");
	a5xx_smmu_rw_test(smmu_va, gr1_off + SMMU_CBAR(0), SMMU_CBAR_STAGE_1, "smmu.CBAR0");
	a5xx_smmu_rw_test(smmu_va, gr1_off + SMMU_CBA2R(0), SMMU_CBA2R_64_BIT, "smmu.CBA2R0");

	/* Snapshot CB0 and test MAIR0/TCR/TCR2 writability (SCTLR stays untouched/off). */
	(void)a5xx_log_r32(smmu_va, cb0_off + SMMU_CB_SCTLR, "cb0.SCTLR");
	(void)a5xx_log_r32(smmu_va, cb0_off + SMMU_CB_TTBR0, "cb0.TTBR0_LO");
	(void)a5xx_log_r32(smmu_va, cb0_off + SMMU_CB_TTBR0 + 4u, "cb0.TTBR0_HI");
	(void)a5xx_log_r32(smmu_va, cb0_off + SMMU_CB_FSR, "cb0.FSR");
	(void)a5xx_log_r32(smmu_va, cb0_off + SMMU_CB_FSYNR0, "cb0.FSYNR0");

	a5xx_smmu_rw_test(smmu_va, cb0_off + SMMU_CB_MAIR0, SMMU_MAIR0, "cb0.MAIR0");
	a5xx_smmu_rw_test(smmu_va, cb0_off + SMMU_CB_TCR, SMMU_TCR_39_BITS, "cb0.TCR");
	a5xx_smmu_rw_test(smmu_va, cb0_off + SMMU_CB_TCR2, SMMU_TCR2, "cb0.TCR2");
	klog_msg("a5xx: P3.5 SMMU CB0 probe complete\n");
}

/*
 * P3.6: Stage-1 3-level 4 KB SMMUv2 live translation proof (matching adreno.c).
 * Maps rb/pm4/pfp/fence/src + two separate destination pages (reversed order in
 * GPU VA so a bypass could never pass) into GPU VA 0x01000000..0x0101cfff.
 */
#define A5XX_PTE_TABLE                  3ull
#define A5XX_PTE_PAGE                   3ull
#define A5XX_PTE_CORE                   ((1ull << 6) | (2ull << 8) | (1ull << 10) | (1ull << 11))
#define A5XX_PTE_CORE_RO                (A5XX_PTE_CORE | (1ull << 7))
#define A5XX_SMMU_SCTLR_ON              ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12))
#define A5XX_SMMU_SCR0_USFCFG           (1u << 10)
#define A5XX_SMMU_SMR_VALID             (1u << 31)

#define A5XX_VA_RB                      0x01000000ull /* 8 pages = 32 KB */
#define A5XX_VA_PM4                     0x01008000ull /* 5 pages = 20 KB */
#define A5XX_VA_PFP                     0x01010000ull /* 4 pages = 16 KB */
#define A5XX_VA_FENCE                   0x01018000ull /* 1 page  =  4 KB */
#define A5XX_VA_SRC                     0x01019000ull /* 2 pages =  8 KB (64x32 RGBA) */
#define A5XX_VA_DST                     0x0101b000ull /* 2 pages =  8 KB (dst_p1 then dst_p0) */

static void
a5xx_dump_smmu_faults(vm_offset_t smmu_va, uint32_t cb0_off, const char *tag)
{
	char line[180];

	__asm__ volatile ("dsb sy" ::: "memory");
	snprintf(line, sizeof(line),
	    "a5xx: [%s] smmu scr0=0x%08x sgfsr=0x%08x sgfsynr1=0x%08x cb0(fsr=0x%08x fsynr0=0x%08x far=%#llx)\n",
	    tag,
	    mmio_r32(smmu_va, SMMU_SCR0),
	    mmio_r32(smmu_va, SMMU_SGFSR),
	    mmio_r32(smmu_va, SMMU_SGFSYNR1),
	    mmio_r32(smmu_va, cb0_off + SMMU_CB_FSR),
	    mmio_r32(smmu_va, cb0_off + SMMU_CB_FSYNR0),
	    (unsigned long long)(((uint64_t)mmio_r32(smmu_va, cb0_off + SMMU_CB_FAR + 4u) << 32) |
	        mmio_r32(smmu_va, cb0_off + SMMU_CB_FAR)));
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
a5xx_alloc_page(vm_offset_t *va, uint32_t bytes)
{
	*va = 0;
	return kmem_alloc(kernel_map, va, round_page(bytes),
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS && *va != 0;
}

static void
a5xx_p36_smmu_translate_test(vm_offset_t gcc_va, vm_offset_t smmu_va, vm_offset_t gpu_va)
{
	char line[200];

	klog_msg("a5xx: P3.6 Stage-1 SMMU CB0 live translation proof (a5xx=8)\n");
	if (!a5xx_cbcr_on(gcc_va, GCC_SMMU_CFG_EN_REG, GCC_SMMU_CFG_EN_BIT,
	    GCC_SMMU_CFG_HALT_REG, "smmu_cfg")) {
		klog_msg("a5xx: P3.6 smmu_cfg clk OFF; stopping safely\n");
		return;
	}
	uint32_t idr1 = mmio_r32(smmu_va, SMMU_IDR1);
	uint32_t pg = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t npg = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t gr1_off = pg;
	uint32_t cb0_off = pg * npg;
	if (cb0_off + 0x800u > A5XX_SMMU_SIZE || gr1_off + 0x810u > cb0_off) {
		klog_msg("a5xx: P3.6 SMMU layout out of range; stopping safely\n");
		return;
	}

	vm_offset_t l1_va = 0, l2_va = 0, l3_va = 0;
	vm_offset_t rb_va = 0, pm4_va = 0, pfp_va = 0, fence_va = 0;
	vm_offset_t src_va = 0, dst_p0_va = 0, dst_p1_va = 0;
	if (!a5xx_alloc_page(&l1_va, 4096u) || !a5xx_alloc_page(&l2_va, 4096u) ||
	    !a5xx_alloc_page(&l3_va, 4096u) || !a5xx_alloc_page(&rb_va, 0x8000u) ||
	    !a5xx_alloc_page(&pm4_va, 0x5000u) || !a5xx_alloc_page(&pfp_va, 0x4000u) ||
	    !a5xx_alloc_page(&fence_va, 4096u) || !a5xx_alloc_page(&src_va, 0x2000u) ||
	    !a5xx_alloc_page(&dst_p0_va, 4096u) || !a5xx_alloc_page(&dst_p1_va, 4096u)) {
		klog_msg("a5xx: P3.6 kmem_alloc failed\n");
		return;
	}

	/* Populate firmware, src (64x32 RGBA8888 = 8 KB), dst sentinels, and fence. */
	memcpy((void *)pm4_va, a530_pm4_fw, sizeof(a530_pm4_fw));
	memcpy((void *)pfp_va, a530_pfp_fw, sizeof(a530_pfp_fw));
	volatile uint32_t *fence = (volatile uint32_t *)fence_va;
	*fence = A5XX_FENCE_INIT;
	const uint32_t h = 32u, w = 64u, pitch = w * 4u, total_bytes = pitch * h;
	uint32_t *src_px = (uint32_t *)src_va;
	uint32_t *dst_p0 = (uint32_t *)dst_p0_va;
	uint32_t *dst_p1 = (uint32_t *)dst_p1_va;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			src_px[y * w + x] = 0x5a000000u ^ (y << 16) ^ (x << 8) ^ (x + y);
		}
	}
	for (uint32_t i = 0; i < 1024u; i++) {
		dst_p0[i] = 0x11111111u;
		dst_p1[i] = 0x22222222u;
	}

	/* Build 3-level 4 KB tables covering GPU VA 0x01000000..0x0101cfff (L1[0] -> L2[8] -> L3[0..28]). */
	uint64_t *l1 = (uint64_t *)l1_va;
	uint64_t *l2 = (uint64_t *)l2_va;
	uint64_t *l3 = (uint64_t *)l3_va;
	uint64_t l1_pa = kvtophys(l1_va);
	uint64_t l2_pa = kvtophys(l2_va);
	uint64_t l3_pa = kvtophys(l3_va);
	l1[(A5XX_VA_RB >> 30) & 0x1ffu] = l2_pa | A5XX_PTE_TABLE;
	l2[(A5XX_VA_RB >> 21) & 0x1ffu] = l3_pa | A5XX_PTE_TABLE;

	for (uint32_t i = 0; i < 8u; i++) {
		l3[i] = kvtophys(rb_va + i * 4096u) | A5XX_PTE_CORE | A5XX_PTE_PAGE;
	}
	for (uint32_t i = 0; i < 5u; i++) {
		l3[8u + i] = kvtophys(pm4_va + i * 4096u) | A5XX_PTE_CORE_RO | A5XX_PTE_PAGE;
	}
	for (uint32_t i = 0; i < 4u; i++) {
		l3[16u + i] = kvtophys(pfp_va + i * 4096u) | A5XX_PTE_CORE_RO | A5XX_PTE_PAGE;
	}
	l3[24u] = kvtophys(fence_va) | A5XX_PTE_CORE | A5XX_PTE_PAGE;
	l3[25u] = kvtophys(src_va) | A5XX_PTE_CORE | A5XX_PTE_PAGE;
	l3[26u] = kvtophys(src_va + 4096u) | A5XX_PTE_CORE | A5XX_PTE_PAGE;
	/* Deliberately reverse dst pages: VA_DST+0 -> dst_p1, VA_DST+4K -> dst_p0. */
	uint64_t dst_p0_pa = kvtophys(dst_p0_va);
	uint64_t dst_p1_pa = kvtophys(dst_p1_va);
	l3[27u] = dst_p1_pa | A5XX_PTE_CORE | A5XX_PTE_PAGE;
	l3[28u] = dst_p0_pa | A5XX_PTE_CORE | A5XX_PTE_PAGE;

	hakios_cache_flush(l1_va, l1_va + 4096u);
	hakios_cache_flush(l2_va, l2_va + 4096u);
	hakios_cache_flush(l3_va, l3_va + 4096u);
	hakios_cache_flush(rb_va, rb_va + 0x8000u);
	hakios_cache_flush(pm4_va, pm4_va + 0x5000u);
	hakios_cache_flush(pfp_va, pfp_va + 0x4000u);
	hakios_cache_flush(fence_va, fence_va + 4096u);
	hakios_cache_flush(src_va, src_va + 0x2000u);
	hakios_cache_flush(dst_p0_va, dst_p0_va + 4096u);
	hakios_cache_flush(dst_p1_va, dst_p1_va + 4096u);

	snprintf(line, sizeof(line),
	    "a5xx: P3.6 pt l1=%#llx dst_va0->p1=%#llx dst_va4k->p0=%#llx\n",
	    (unsigned long long)l1_pa, (unsigned long long)dst_p1_pa, (unsigned long long)dst_p0_pa);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	/* Program SMMU CB0 and route stream 0 through CB0 (exact adreno.c:1445-1470 order). */
	mmio_w32(smmu_va, cb0_off + SMMU_CB_SCTLR, 0u);
	mmio_w32(smmu_va, gr1_off + SMMU_CBA2R(0), SMMU_CBA2R_64_BIT);
	mmio_w32(smmu_va, gr1_off + SMMU_CBAR(0), SMMU_CBAR_STAGE_1);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TCR2, SMMU_TCR2);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TTBR0, (uint32_t)(l1_pa & 0xffffffffu));
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TTBR0 + 4u, (uint32_t)(l1_pa >> 32));
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TTBR1, 0u);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TTBR1 + 4u, 0u);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_MAIR0, SMMU_MAIR0);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_MAIR1, 0u);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_FSR, SMMU_FSR_ALL);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TLBIASID, 0u);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_TLBSYNC, 1u);
	uint64_t tlb_until = cntvct_deadline_ms(100u);
	while ((mmio_r32(smmu_va, cb0_off + SMMU_CB_TLBSTATUS) & 1u) != 0u) {
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= tlb_until) {
			klog_msg("a5xx: P3.6 TLBSYNC timeout; aborting cleanly\n");
			goto restore_bypass;
		}
		__asm__ volatile ("yield");
	}
	mmio_w32(smmu_va, cb0_off + SMMU_CB_SCTLR, A5XX_SMMU_SCTLR_ON);
	mmio_w32(smmu_va, SMMU_S2CR(0), 0u); /* translate via CB0 */
	mmio_w32(smmu_va, SMMU_SMR(0), A5XX_SMMU_SMR_VALID | 0u); /* exact stream 0 */
	mmio_w32(smmu_va, SMMU_SGFSR, 0xffffffffu);
	mmio_w32(smmu_va, SMMU_SCR0, A5XX_SMMU_SCR0_USFCFG); /* CLIENTPD=0, unmatched faults */
	hakios_barrier();
	a5xx_dump_smmu_faults(smmu_va, cb0_off, "smmu-on");

	/* Run GPU entirely through Stage-1 translated GPU VAs. */
	a5xx_hw_init_regs(gpu_va, A5XX_VA_RB, A5XX_VA_PM4, A5XX_VA_PFP);
	uint32_t *rb = (uint32_t *)rb_va;
	uint32_t wptr = 0;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_ME_INIT, 8);
	rb[wptr++] = 0x0000002fu;
	rb[wptr++] = 0x00000003u;
	rb[wptr++] = 0x20000000u;
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = 0x0000000bu;
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = 0x00000000u;
	hakios_cache_clean(rb_va, rb_va + 0x100u);
	hakios_barrier();
	mmio_w32(gpu_va, A5XX_CP_PFP_ME_CNTL, 0u);
	hakios_barrier();
	mmio_w32(gpu_va, A5XX_CP_RB_WPTR, wptr);
	hakios_barrier();

	bool me_ok = a5xx_wait_cp_idle(gpu_va, wptr, 50u);
	a5xx_dump_cp_state(gpu_va, me_ok ? "p36-me-ok" : "p36-me-timeout");
	a5xx_dump_smmu_faults(smmu_va, cb0_off, "p36-me-smmu");
	if (!me_ok) {
		goto restore_bypass;
	}

	/* Drop secure mode and run CP_NOP + CP_MEM_WRITE(VA_FENCE) + 64x32 CP_BLIT + CACHE_FLUSH_TS. */
	mmio_w32(gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL, 0u);
	hakios_barrier();

	uint32_t w_start = wptr;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_NOP, 1);
	rb[wptr++] = 0x00000000u;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_MEM_WRITE, 3);
	rb[wptr++] = (uint32_t)(A5XX_VA_FENCE & 0xffffffffu);
	rb[wptr++] = (uint32_t)(A5XX_VA_FENCE >> 32);
	rb[wptr++] = A5XX_FENCE_MAGIC;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_WAIT_FOR_IDLE, 0);
	hakios_cache_clean(rb_va + w_start * 4u, rb_va + wptr * 4u + 64u);
	hakios_cache_flush(fence_va, fence_va + 64u);
	mmio_w32(gpu_va, A5XX_CP_RB_WPTR, wptr);
	hakios_barrier();

	bool fence_ok = false;
	uint32_t fval = A5XX_FENCE_INIT;
	uint64_t until = cntvct_deadline_ms(50u);
	for (;;) {
		hakios_cache_invalidate(fence_va, fence_va + 64u);
		fval = *fence;
		if (fval == A5XX_FENCE_MAGIC) {
			fence_ok = true;
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			break;
		}
		__asm__ volatile ("yield");
	}
	bool fence_idle = a5xx_wait_cp_idle(gpu_va, wptr, 20u);
	snprintf(line, sizeof(line), "a5xx: P3.6 VA FENCE %s: fence=0x%08x idle=%d rptr=%u wptr=%u\n",
	    fence_ok ? "PASS" : "TIMEOUT", fval, fence_idle ? 1 : 0,
	    mmio_r32(gpu_va, A5XX_CP_RB_RPTR), wptr);
	klog_msg(line);
	a5xx_dump_smmu_faults(smmu_va, cb0_off, "p36-fence-smmu");
	if (!fence_ok || !fence_idle) {
		goto restore_bypass;
	}

	const uint32_t surf_info = A5XX_RB5_R8G8B8A8_UNORM;
	const uint32_t surf_size = (pitch >> 6) | ((total_bytes >> 6) << 16);
	const uint32_t xy2 = (w - 1u) | ((h - 1u) << 16);
	w_start = wptr;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_RENDER_CNTL, 1);    rb[wptr++] = 0x00000008u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_2D_BLIT_CNTL, 1);   rb[wptr++] = 0x86000000u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_2D_BLIT_CNTL, 1); rb[wptr++] = 0x86000000u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_UNKNOWN_2184, 1);      rb[wptr++] = 0x00000009u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_CNTL, 1);           rb[wptr++] = (1u << 17);
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_MODE_CNTL, 1);      rb[wptr++] = 0x00000004u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_SP_MODE_CNTL, 1);      rb[wptr++] = 0x0000000cu;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_TPL1_MODE_CNTL, 1);    rb[wptr++] = 0x00000344u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_HLSQ_MODE_CNTL, 1);    rb[wptr++] = 0x00000002u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_CL_CNTL, 1);      rb[wptr++] = 0x00000181u;

	rb[wptr++] = a5xx_pkt7(A5XX_CP_SET_RENDER_MODE, 1);    rb[wptr++] = A5XX_RENDER_MODE_BLIT2D;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_2D_SRC_INFO, 9);
	rb[wptr++] = surf_info;
	rb[wptr++] = (uint32_t)(A5XX_VA_SRC & 0xffffffffu);
	rb[wptr++] = (uint32_t)(A5XX_VA_SRC >> 32);
	rb[wptr++] = surf_size;
	rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_2D_SRC_INFO, 1);  rb[wptr++] = surf_info;

	rb[wptr++] = a5xx_pkt4(A5XX_REG_RB_2D_DST_INFO, 9);
	rb[wptr++] = surf_info;
	rb[wptr++] = (uint32_t)(A5XX_VA_DST & 0xffffffffu);
	rb[wptr++] = (uint32_t)(A5XX_VA_DST >> 32);
	rb[wptr++] = surf_size;
	rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u; rb[wptr++] = 0u;
	rb[wptr++] = a5xx_pkt4(A5XX_REG_GRAS_2D_DST_INFO, 1);  rb[wptr++] = surf_info;

	rb[wptr++] = a5xx_pkt7(A5XX_CP_BLIT, 5);
	rb[wptr++] = A5XX_BLIT_OP_COPY;
	rb[wptr++] = 0u; rb[wptr++] = xy2; rb[wptr++] = 0u; rb[wptr++] = xy2;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_SET_RENDER_MODE, 1);    rb[wptr++] = A5XX_RENDER_MODE_END2D;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_EVENT_WRITE, 4);
	rb[wptr++] = A5XX_EVENT_CACHE_FLUSH_TS;
	rb[wptr++] = (uint32_t)(A5XX_VA_FENCE & 0xffffffffu);
	rb[wptr++] = (uint32_t)(A5XX_VA_FENCE >> 32);
	rb[wptr++] = A5XX_BLIT_FENCE_MAGIC;
	rb[wptr++] = a5xx_pkt7(A5XX_CP_WAIT_FOR_IDLE, 0);

	hakios_cache_clean(rb_va + w_start * 4u, rb_va + wptr * 4u + 64u);
	hakios_cache_flush(fence_va, fence_va + 64u);
	hakios_barrier();
	mmio_w32(gpu_va, A5XX_CP_RB_WPTR, wptr);
	hakios_barrier();

	bool blit_ok = false;
	uint32_t bfval = 0;
	until = cntvct_deadline_ms(100u);
	for (;;) {
		hakios_cache_invalidate(fence_va, fence_va + 64u);
		bfval = *fence;
		if (bfval == A5XX_BLIT_FENCE_MAGIC) {
			blit_ok = true;
			break;
		}
		if (__builtin_arm_rsr64("CNTVCT_EL0") >= until) {
			break;
		}
		__asm__ volatile ("yield");
	}
	bool blit_idle = a5xx_wait_cp_idle(gpu_va, wptr, 20u);
	hakios_cache_invalidate(dst_p0_va, dst_p0_va + 4096u);
	hakios_cache_invalidate(dst_p1_va, dst_p1_va + 4096u);

	/* Reversed mapping: rows 0..15 (words 0..1023) -> dst_p1; rows 16..31 (1024..2047) -> dst_p0. */
	uint32_t match_p1 = 0, match_p0 = 0;
	for (uint32_t i = 0; i < 1024u; i++) {
		if (dst_p1[i] == src_px[i]) { match_p1++; }
		if (dst_p0[i] == src_px[1024u + i]) { match_p0++; }
	}
	uint32_t sgfsr = mmio_r32(smmu_va, SMMU_SGFSR);
	uint32_t cbfsr = mmio_r32(smmu_va, cb0_off + SMMU_CB_FSR);
	a5xx_dump_cp_state(gpu_va, blit_ok ? "p36-blit-ok" : "p36-blit-timeout");
	a5xx_dump_smmu_faults(smmu_va, cb0_off, "p36-blit-smmu");
	snprintf(line, sizeof(line),
	    "a5xx: P3.6 SMMU-BLIT %s: fence=0x%08x idle=%d p1=%u/1024 p0=%u/1024 sgfsr=0x%08x cbfsr=0x%08x\n",
	    (blit_ok && match_p1 == 1024u && match_p0 == 1024u && sgfsr == 0u &&
	        (cbfsr & SMMU_FSR_ALL) == 0u) ? "PASS" : "FAIL",
	    bfval, blit_idle ? 1 : 0, match_p1, match_p0, sgfsr, cbfsr);
	klog_msg(line);

restore_bypass:
	/* Halt CP cleanly via SW reset and restore SMMU bypass so nothing references test tables. */
	mmio_w32(gpu_va, A5XX_RBBM_SW_RESET_CMD, 1u);
	(void)mmio_r32(gpu_va, A5XX_RBBM_SW_RESET_CMD);
	mmio_w32(gpu_va, A5XX_RBBM_SW_RESET_CMD, 0u);
	mmio_w32(smmu_va, SMMU_SCR0, 1u);
	mmio_w32(smmu_va, SMMU_SMR(0), 0u);
	mmio_w32(smmu_va, SMMU_S2CR(0), 0u);
	mmio_w32(smmu_va, cb0_off + SMMU_CB_SCTLR, 0u);
	hakios_barrier();
	klog_msg("a5xx: P3.6 SMMU translation proof complete (bypass restored)\n");
}

void hakios_karatep_a5xx_init(void);
void
hakios_karatep_a5xx_init(void)
{
	uint32_t mode = 0;
	char line[200];

	if (!PE_parse_boot_argn("a5xx", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	bool probe_smmu = (mode == 2 || mode == 4 || mode == 7 || mode == 8);
	bool test_untrust = (mode == 3 || mode == 4);
	snprintf(line, sizeof(line),
	    "a5xx: P3.6 Adreno 505 probe (a5xx=%u smmu=%d untrust=%d fence=%d blit=%d cb0=%d s1=%d)\n",
	    mode, probe_smmu ? 1 : 0, test_untrust ? 1 : 0,
	    (mode == 5 || mode == 6) ? 1 : 0, mode == 6 ? 1 : 0, mode == 7 ? 1 : 0, mode == 8 ? 1 : 0);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	vm_offset_t gcc_va = ml_io_map(GCC_BASE, GCC_SIZE);
	vm_offset_t smmu_va = probe_smmu ? ml_io_map(A5XX_SMMU_BASE, A5XX_SMMU_SIZE) : 0;
	vm_offset_t gpu_va = ml_io_map(A5XX_GPU_BASE, A5XX_GPU_SIZE);
	if (gcc_va == 0 || gpu_va == 0 || (probe_smmu && smmu_va == 0)) {
		snprintf(line, sizeof(line), "a5xx: ml_io_map failed (gcc=%#lx smmu=%#lx gpu=%#lx)\n",
		    (unsigned long)gcc_va, (unsigned long)smmu_va, (unsigned long)gpu_va);
		klog_msg(line);
		return;
	}

	snprintf(line, sizeof(line),
	    "a5xx: pre cx=0x%08x gx=0x%08x rcg=0x%08x gfx3d=0x%08x ahb=0x%08x bgpu=0x%08x bgfx=0x%08x tmr=0x%08x aon=0x%08x smmu_h=0x%08x\n",
	    mmio_r32(gcc_va, GCC_OXILI_CX_GDSCR),
	    mmio_r32(gcc_va, GCC_OXILI_GX_GDSCR),
	    mmio_r32(gcc_va, GCC_GFX3D_CMD_RCGR),
	    mmio_r32(gcc_va, GCC_OXILI_GFX3D_CBCR),
	    mmio_r32(gcc_va, GCC_OXILI_AHB_CBCR),
	    mmio_r32(gcc_va, GCC_BIMC_GPU_CBCR),
	    mmio_r32(gcc_va, GCC_BIMC_GFX_CBCR),
	    mmio_r32(gcc_va, GCC_OXILI_TIMER_CBCR),
	    mmio_r32(gcc_va, GCC_OXILI_AON_CBCR),
	    mmio_r32(gcc_va, GCC_SMMU_CFG_HALT_REG));
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	bool cx_on = a5xx_gdsc_on(gcc_va, GCC_OXILI_CX_GDSCR, "oxili_cx");
	if (!cx_on) {
		klog_msg("a5xx: oxili_cx_gdsc stayed OFF; stopping safely before MMIO reads\n");
		return;
	}
	bool bimc_gfx_clk = a5xx_cbcr_on(gcc_va, GCC_BIMC_GFX_CBCR, GCC_CBCR_ENABLE,
	    GCC_BIMC_GFX_CBCR, "bimc_gfx");
	bool bimc_clk = a5xx_cbcr_on(gcc_va, GCC_BIMC_GPU_CBCR, GCC_CBCR_ENABLE,
	    GCC_BIMC_GPU_CBCR, "bimc_gpu");
	bool ahb_clk = a5xx_cbcr_on(gcc_va, GCC_OXILI_AHB_CBCR, GCC_CBCR_ENABLE,
	    GCC_OXILI_AHB_CBCR, "oxili_ahb");
	(void)a5xx_cbcr_on(gcc_va, GCC_OXILI_TIMER_CBCR, GCC_CBCR_ENABLE,
	    GCC_OXILI_TIMER_CBCR, "oxili_timer");
	(void)a5xx_cbcr_on(gcc_va, GCC_OXILI_AON_CBCR, GCC_CBCR_ENABLE,
	    GCC_OXILI_AON_CBCR, "oxili_aon");

	bool gx_on = a5xx_gdsc_on(gcc_va, GCC_OXILI_GX_GDSCR, "oxili_gx");
	bool gfx3d_clk = a5xx_cbcr_on(gcc_va, GCC_OXILI_GFX3D_CBCR, GCC_CBCR_ENABLE,
	    GCC_OXILI_GFX3D_CBCR, "oxili_gfx3d");
	if (!gx_on || !ahb_clk || !bimc_clk || !gfx3d_clk) {
		klog_msg("a5xx: GPU power/clocks incomplete; skipping gpu@1c00000 reads safely\n");
		return;
	}

	if (mode == 5 || mode == 6) {
		a5xx_p33_fence_test(gpu_va, mode == 6);
		klog_msg(mode == 6 ? "a5xx: P3.4 probe complete\n" : "a5xx: P3.3 probe complete\n");
		return;
	}
	if (mode == 7) {
		if (!bimc_gfx_clk) {
			klog_msg("a5xx: P3.5 bimc_gfx clk OFF; skipping SMMU CB0 probe safely\n");
		} else {
			a5xx_p35_smmu_cb0_probe(gcc_va, smmu_va);
		}
		return;
	}
	if (mode == 8) {
		if (!bimc_gfx_clk) {
			klog_msg("a5xx: P3.6 bimc_gfx clk OFF; skipping Stage-1 SMMU test safely\n");
		} else {
			a5xx_p36_smmu_translate_test(gcc_va, smmu_va, gpu_va);
		}
		return;
	}

	/* Note: a5xx.xml has no RBBM_CHIP_ID register; A505 identity comes from DT/fuses. */
	uint32_t ao_lo1 = a5xx_log_r32(gpu_va, A5XX_RBBM_ALWAYSON_COUNTER_LO, "gpu.alwayson_lo1");
	for (volatile uint32_t i = 0; i < 2000; i++) {
		__asm__ volatile ("yield");
	}
	uint32_t ao_lo2 = a5xx_log_r32(gpu_va, A5XX_RBBM_ALWAYSON_COUNTER_LO, "gpu.alwayson_lo2");
	(void)a5xx_log_r32(gpu_va, A5XX_RBBM_ALWAYSON_COUNTER_HI, "gpu.alwayson_hi");
	snprintf(line, sizeof(line), "a5xx: alwayson delta=0x%08x\n", ao_lo2 - ao_lo1);
	klog_msg(line);
	__asm__ volatile ("dsb sy" ::: "memory");

	(void)a5xx_log_r32(gpu_va, A5XX_RBBM_STATUS, "gpu.rbbm_status");
	(void)a5xx_log_r32(gpu_va, A5XX_RBBM_STATUS3, "gpu.rbbm_status3");
	(void)a5xx_log_r32(gpu_va, A5XX_RBBM_INT_0_STATUS, "gpu.rbbm_int0_status");
	(void)a5xx_log_r32(gpu_va, A5XX_CP_RB_BASE, "gpu.cp_rb_base");
	(void)a5xx_log_r32(gpu_va, A5XX_CP_RB_RPTR, "gpu.cp_rb_rptr");
	(void)a5xx_log_r32(gpu_va, A5XX_CP_RB_WPTR, "gpu.cp_rb_wptr");

	/* Read SECVID trust registers last so all prior status survives in ramoops if TZ faults. */
	(void)a5xx_log_r32(gpu_va, A5XX_RBBM_SECVID_TRUST_CONFIG, "gpu.secvid_trust_cfg");
	(void)a5xx_log_r32(gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL, "gpu.secvid_trust_cntl");

	if (test_untrust) {
		klog_msg("a5xx: writing gpu.secvid_trust_cntl (0x3d000) = 0x00000000\n");
		__asm__ volatile ("dsb sy" ::: "memory");
		mmio_w32(gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL, 0x0u);
		__asm__ volatile ("dsb sy" ::: "memory");
		(void)a5xx_log_r32(gpu_va, A5XX_RBBM_SECVID_TRUST_CNTL, "gpu.secvid_trust_cntl_after");
	}

	if (probe_smmu) {
		if (!bimc_gfx_clk) {
			klog_msg("a5xx: bimc_gfx clk OFF; skipping smmu@1c40000 reads safely\n");
		} else {
			bool smmu_clk = a5xx_cbcr_on(gcc_va, GCC_SMMU_CFG_EN_REG, GCC_SMMU_CFG_EN_BIT,
			    GCC_SMMU_CFG_HALT_REG, "smmu_cfg");
			if (smmu_clk) {
				(void)a5xx_log_r32(smmu_va, SMMU_SCR0, "smmu.sCR0");
				(void)a5xx_log_r32(smmu_va, SMMU_IDR0, "smmu.IDR0");
				(void)a5xx_log_r32(smmu_va, SMMU_IDR1, "smmu.IDR1");
				(void)a5xx_log_r32(smmu_va, A5XX_SMMU_IDR7, "smmu.IDR7");
			} else {
				klog_msg("a5xx: smmu_cfg clk OFF; skipping SMMU reads\n");
			}
		}
	} else {
		klog_msg("a5xx: skipping smmu@1c40000 (use a5xx=2 or 4 to probe SMMU)\n");
	}

	klog_msg("a5xx: P3.2 probe complete\n");
}

#include "adreno_a505.c"
