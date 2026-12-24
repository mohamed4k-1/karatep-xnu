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

extern void loader_log_line(const char *line);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

/* msm8937.dtsi verified addresses */
#define SDHC1_HC_BASE           0x07824900ULL
#define SDHC2_HC_BASE           0x07864900ULL
#define SDHC_HC_SIZE            0x0500ULL
#define TLMM_BASE               0x01000000ULL
#define TLMM_SIZE               0x00100000ULL
#define GCC_BASE                0x01800000ULL
#define GCC_SIZE                0x00080000ULL
#define GCC_SDCC1_APPS_CBCR     0x42018u
#define GCC_SDCC1_AHB_CBCR      0x4201cu
#define GCC_SDCC2_AHB_CBCR      0x4301cu
#define GCC_CBCR_ENABLE         (1u << 0)
#define GCC_CBCR_CLK_OFF        (1u << 31)

/* SDHCI registers */
#define SDHCI_BLOCK_SIZE        0x04
#define SDHCI_BLOCK_COUNT       0x06
#define SDHCI_ARGUMENT          0x08
#define SDHCI_TRANSFER_MODE     0x0c
#define SDHCI_COMMAND           0x0e
#define SDHCI_RESPONSE          0x10
#define SDHCI_BUFFER            0x20
#define SDHCI_PRESENT_STATE     0x24
#define SDHCI_INT_STATUS        0x30
#define SDHCI_INT_ENABLE        0x34
#define SDHCI_HOST_VERSION      0xfe

#define SDHCI_CMD_INHIBIT       (1u << 0)
#define SDHCI_DATA_INHIBIT      (1u << 1)
#define SDHCI_TRNS_READ         (1u << 4)
#define SDHCI_CMD_RESP_SHORT    (2u << 0)
#define SDHCI_CMD_CRC           (1u << 3)
#define SDHCI_CMD_INDEX         (1u << 4)
#define SDHCI_CMD_DATA          (1u << 5)

#define SDHCI_INT_RESPONSE      (1u << 0)
#define SDHCI_INT_DATA_END      (1u << 1)
#define SDHCI_INT_DATA_AVAIL    (1u << 5)
#define SDHCI_INT_ERROR         (1u << 15)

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

static vm_offset_t sdhc1_va, sdhc2_va, tlmm_va;
static LCK_GRP_DECLARE(emmc_lck_grp, "karatep_emmc");
static lck_mtx_t emmc_lock;
static bool emmc_ready;
static uint64_t emmc_sectors;
static int emmc_bmajor = -1, emmc_cmajor = -1;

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
klog_msg(const char *s)
{
	loader_log_line(s);
}

/* Read a single 512-byte sector from eMMC via SDHCI PIO CMD17 (read-only). */
static int
emmc_read_sector_locked(uint32_t lba, uint8_t *buf)
{
	uint32_t tries;

	if (sdhc1_va == 0) {
		return ENXIO;
	}
	/* Wait for command & data lines to become idle */
	for (tries = 0; tries < 200000; tries++) {
		if (!(mmio_r32(sdhc1_va, SDHCI_PRESENT_STATE) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT))) {
			break;
		}
		__asm__ volatile ("yield");
	}
	if (tries == 200000) {
		return ETIMEDOUT;
	}

	/* Clear any stale interrupt status bits */
	mmio_w32(sdhc1_va, SDHCI_INT_STATUS, 0xffffffffu);
	/* Ensure status bits are enabled (polled, no IRQ needed) */
	mmio_w32(sdhc1_va, SDHCI_INT_ENABLE, mmio_r32(sdhc1_va, SDHCI_INT_ENABLE) |
	    SDHCI_INT_RESPONSE | SDHCI_INT_DATA_END | SDHCI_INT_DATA_AVAIL | 0xffff0000u);

	mmio_w16(sdhc1_va, SDHCI_BLOCK_SIZE, SECTOR_SIZE);
	mmio_w16(sdhc1_va, SDHCI_BLOCK_COUNT, 1);
	mmio_w32(sdhc1_va, SDHCI_ARGUMENT, lba);
	mmio_w16(sdhc1_va, SDHCI_TRANSFER_MODE, SDHCI_TRNS_READ);
	mmio_w16(sdhc1_va, SDHCI_COMMAND, (17u << 8) | SDHCI_CMD_DATA | SDHCI_CMD_INDEX |
	    SDHCI_CMD_CRC | SDHCI_CMD_RESP_SHORT);

	/* Wait for CMD17 response */
	for (tries = 0; tries < 200000; tries++) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		if (st & SDHCI_INT_ERROR) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_RESPONSE) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE);
			break;
		}
		__asm__ volatile ("yield");
	}
	if (tries == 200000) {
		return ETIMEDOUT;
	}

	/* Wait for PIO buffer ready */
	for (tries = 0; tries < 200000; tries++) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		if (st & SDHCI_INT_ERROR) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_DATA_AVAIL) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_DATA_AVAIL);
			break;
		}
		__asm__ volatile ("yield");
	}
	if (tries == 200000) {
		return ETIMEDOUT;
	}

	/* Drain 512 bytes (128 x 32-bit words) from SDHCI data port */
	for (uint32_t i = 0; i < SECTOR_SIZE / 4u; i++) {
		uint32_t w = mmio_r32(sdhc1_va, SDHCI_BUFFER);
		buf[i * 4u + 0u] = (uint8_t)(w);
		buf[i * 4u + 1u] = (uint8_t)(w >> 8);
		buf[i * 4u + 2u] = (uint8_t)(w >> 16);
		buf[i * 4u + 3u] = (uint8_t)(w >> 24);
	}

	/* Wait for transfer complete */
	for (tries = 0; tries < 200000; tries++) {
		uint32_t st = mmio_r32(sdhc1_va, SDHCI_INT_STATUS);
		if (st & SDHCI_INT_ERROR) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, st);
			return EIO;
		}
		if (st & SDHCI_INT_DATA_END) {
			mmio_w32(sdhc1_va, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
			break;
		}
		__asm__ volatile ("yield");
	}
	return (tries < 200000) ? 0 : ETIMEDOUT;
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
emmc_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = SECTOR_SIZE;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = emmc_sectors;
		return 0;
	default:
		return ENOTTY;
	}
}

static void
emmc_strategy(struct buf *bp)
{
	uint64_t lba = (uint64_t)buf_blkno(bp);
	uint32_t count = buf_count(bp);
	caddr_t addr = NULL;
	int err = 0;

	if (!emmc_ready || (buf_flags(bp) & B_READ) == 0) {
		buf_seterror(bp, EROFS);
		buf_biodone(bp);
		return;
	}
	if ((count % SECTOR_SIZE) != 0 || lba + (count / SECTOR_SIZE) > emmc_sectors) {
		buf_seterror(bp, EINVAL);
		buf_biodone(bp);
		return;
	}
	if (buf_map(bp, &addr) != 0 || addr == NULL) {
		buf_seterror(bp, EIO);
		buf_biodone(bp);
		return;
	}
	lck_mtx_lock(&emmc_lock);
	for (uint32_t i = 0; i < count / SECTOR_SIZE; i++) {
		err = emmc_read_sector_locked((uint32_t)(lba + i), (uint8_t *)addr + i * SECTOR_SIZE);
		if (err != 0) {
			break;
		}
	}
	lck_mtx_unlock(&emmc_lock);
	buf_unmap(bp);
	buf_setresid(bp, err ? count : 0);
	if (err) {
		buf_seterror(bp, err);
	}
	buf_biodone(bp);
}

static int
emmc_bsize(__unused dev_t dev)
{
	return SECTOR_SIZE;
}

static int
emmc_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(emmc_strategy, NULL, dev, B_READ, minphys, uio, SECTOR_SIZE);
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

static void
probe_ft5x06_readonly(void)
{
	char line[160];
	uint32_t old_sda = mmio_r32(tlmm_va, TLMM_CFG(PIN_I2C3_SDA));
	uint32_t old_scl = mmio_r32(tlmm_va, TLMM_CFG(PIN_I2C3_SCL));
	uint8_t mode = 0, chip = 0, fw = 0, vid = 0;

	/* Switch gpio10/11 to GPIO input (func=0, pull-up=3, drv=0) temporarily */
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SDA), 0x3u);
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SCL), 0x3u);
	i2c_delay();

	snprintf(line, sizeof(line), "ft5x06: pins SDA=%d SCL=%d INT(g65)=%d RST(g64)=%d\n",
	    pin_get(PIN_I2C3_SDA), pin_get(PIN_I2C3_SCL), pin_get(PIN_TSP_INT), pin_get(PIN_TSP_RST));
	klog_msg(line);

	if (ft5x06_read_reg(0x00, &mode) == 0 &&
	    ft5x06_read_reg(0xa3, &chip) == 0 &&
	    ft5x06_read_reg(0xa6, &fw) == 0 &&
	    ft5x06_read_reg(0xa8, &vid) == 0) {
		snprintf(line, sizeof(line), "ft5x06: FOUND at 0x38! mode=0x%02x chip=0x%02x fw=0x%02x vendor=0x%02x\n",
		    mode, chip, fw, vid);
	} else {
		snprintf(line, sizeof(line), "ft5x06: no ACK at 0x38 (rail pm8937_l10/l5 likely off in lk2nd)\n");
	}
	klog_msg(line);

	/* Restore original TLMM mux */
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SDA), old_sda);
	mmio_w32(tlmm_va, TLMM_CFG(PIN_I2C3_SCL), old_scl);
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
	sdhc2_va = ml_io_map(SDHC2_HC_BASE, SDHC_HC_SIZE);
	tlmm_va = ml_io_map(TLMM_BASE, TLMM_SIZE);
	vm_offset_t gcc_va = ml_io_map(GCC_BASE, GCC_SIZE);
	if (sdhc1_va == 0 || sdhc2_va == 0 || tlmm_va == 0 || gcc_va == 0) {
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

	int err = emmc_read_sector_locked(1, sec);
	if (err != 0) {
		snprintf(line, sizeof(line), "sdhci-msm: eMMC CMD17(lba=1) failed err=%d\n", err);
		klog_msg(line);
	} else if (memcmp(sec, "EFI PART", 8) != 0) {
		snprintf(line, sizeof(line), "sdhci-msm: eMMC lba=1 sig=%02x%02x%02x%02x (not EFI PART)\n",
		    sec[0], sec[1], sec[2], sec[3]);
		klog_msg(line);
	} else {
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
	}

	probe_ft5x06_readonly();
}
