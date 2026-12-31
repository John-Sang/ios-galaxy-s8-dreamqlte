/*
 * Galaxy S8 SD835 (dreamqlte) touch input.
 *
 * Samsung S6SY761 (Y761) at I2C 0x48 on BLSP2 QUP2 (0x0c1b6000, i2c-8),
 * pins GPIO6 (SCL) / GPIO7 (SDA), attention on GPIO121 (active low).
 * The QUP is driven in polled FIFO mode with QUP-v2 I2C tags; no GIC
 * interrupt routing is needed.  Protocol matches mainline s6sy761.c and
 * the working Exynos dreamlte path in a5xelte_touch.c.
 */
#if defined(ARM64_BOARD_CONFIG_DREAMQLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void sweet_hid_touch(int finger, int down, int x, int y);
void dreamqlte_touch_init(void);

#define DT_TOUCH_QUP_PA       0x0c1b6000u
#define DT_TOUCH_GCC_PA       0x00100000u
#define DT_TOUCH_I2C_PINS_PA  0x03506000u   /* TLMM WEST gpio6 @ +0, gpio7 @ +0x1000 */
#define DT_TOUCH_IRQ_PIN_PA   0x03d79000u   /* TLMM EAST gpio121 */
#define DT_TOUCH_ADDR8        (0x48u << 1)

/* GCC msm8998 offsets. */
#define GCC_BLSP2_AHB_VOTE    0x52004u
#define GCC_QUP2_I2C_CBCR     0x28008u
#define GCC_QUP2_I2C_CMD      0x28020u
#define GCC_QUP2_I2C_CFG      0x28024u

/* QUP registers (drivers/i2c/busses/i2c-qup.c). */
#define QUP_CONFIG            0x000u
#define QUP_STATE             0x004u
#define QUP_IO_MODE           0x008u
#define QUP_SW_RESET          0x00cu
#define QUP_OPERATIONAL       0x018u
#define QUP_ERROR_FLAGS       0x01cu
#define QUP_OPERATIONAL_MASK  0x028u
#define QUP_MX_OUTPUT_CNT     0x100u
#define QUP_OUT_FIFO_BASE     0x110u
#define QUP_MX_WRITE_CNT      0x150u
#define QUP_MX_INPUT_CNT      0x200u
#define QUP_MX_READ_CNT       0x208u
#define QUP_IN_FIFO_BASE      0x218u
#define QUP_I2C_CLK_CTL       0x400u
#define QUP_I2C_STATUS        0x404u
#define QUP_I2C_MASTER_GEN    0x408u

#define QUP_STATE_MASK        3u
#define QUP_STATE_VALID       (1u << 2)
#define QUP_I2C_MAST_GEN      (1u << 4)
#define QUP_RESET_STATE       0u
#define QUP_RUN_STATE         1u
#define QUP_PAUSE_STATE       3u

#define QUP_OUT_SVC_FLAG      (1u << 8)
#define QUP_IN_SVC_FLAG       (1u << 9)
#define QUP_MX_OUTPUT_DONE    (1u << 10)
#define QUP_MX_INPUT_DONE     (1u << 11)
#define QUP_I2C_NACK_FLAG     (1u << 3)
#define I2C_STATUS_BUS_ACTIVE (1u << 8)
#define I2C_STATUS_ERROR_MASK 0x38000fcu
#define QUP_ERROR_MASK        0x7cu

#define I2C_MINI_CORE         (2u << 8)
#define I2C_N_VAL_V2          7u
#define QUP_NO_INPUT          (1u << 7)
#define QUP_REPACK_EN         0xc000u
#define QUP_V2_TAGS_EN        1u
#define QUP_CONFIG_DURING_RUN (1u << 31)
#define QUP_TAG_V2_START      0x81u
#define QUP_TAG_V2_DATAWR     0x82u
#define QUP_TAG_V2_DATAWR_STOP 0x83u
#define QUP_TAG_V2_DATARD_STOP 0x87u

#define DT_TOUCH_MAX          10u
#define DT_TS_MAX_LOGICAL     1125
#define DT_TS_MAX_LOGICAL_Y   2436

static vm_offset_t dt_qup, dt_gcc, dt_i2c_pins, dt_irq_pin;
static int dt_sleep_chan;
static bool dt_down[DT_TOUCH_MAX];
static uint16_t dt_x[DT_TOUCH_MAX], dt_y[DT_TOUCH_MAX];

static uint32_t
dt_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
dt_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
dt_wait(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&dt_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static uint32_t
dt_irq_level(void)
{
	return dt_rd(dt_irq_pin, 4) & 1u;
}

static void
dt_pin_set(vm_offset_t pin_page, unsigned pin_index, uint32_t func,
    uint32_t pull, uint32_t drive, bool out)
{
	uint32_t off = pin_index * 0x1000u;
	uint32_t cfg = dt_rd(pin_page, off);
	cfg &= ~0x3ffu;
	cfg |= (pull & 3u) | ((func & 15u) << 2) | ((drive & 7u) << 6) |
	    (out ? (1u << 9) : 0u);
	dt_wr(pin_page, off, cfg);
}

static void
dt_touch_clocks(void)
{
	uint32_t v;
	bool ok;

	/* Vote BLSP2 AHB interface clock on. */
	v = dt_rd(dt_gcc, GCC_BLSP2_AHB_VOTE);
	dt_wr(dt_gcc, GCC_BLSP2_AHB_VOTE, v | (1u << 15));

	/* RCG source = XO, divider 1 (19.2 MHz). */
	dt_wr(dt_gcc, GCC_QUP2_I2C_CFG, 0);
	dt_wr(dt_gcc, GCC_QUP2_I2C_CMD, dt_rd(dt_gcc, GCC_QUP2_I2C_CMD) | 1u);
	for (unsigned i = 0; i < 1000; ++i) {
		if (!(dt_rd(dt_gcc, GCC_QUP2_I2C_CMD) & 1u)) {
			break;
		}
		delay(1);
	}
	v = dt_rd(dt_gcc, GCC_QUP2_I2C_CBCR);
	dt_wr(dt_gcc, GCC_QUP2_I2C_CBCR, v | 1u);
	ok = false;
	for (unsigned i = 0; i < 2000; ++i) {
		v = dt_rd(dt_gcc, GCC_QUP2_I2C_CBCR);
		if (!(v & (1u << 31))) {
			ok = true;
			break;
		}
		delay(1);
	}
	printf("SWEET TOUCH: gcc ahb-vote=%#x rcg cmd=%#x cfg=%#x cbcr=%#x on=%d\n",
	    dt_rd(dt_gcc, GCC_BLSP2_AHB_VOTE),
	    dt_rd(dt_gcc, GCC_QUP2_I2C_CMD), dt_rd(dt_gcc, GCC_QUP2_I2C_CFG),
	    dt_rd(dt_gcc, GCC_QUP2_I2C_CBCR), ok);
}

static bool
dt_qup_wait_state(uint32_t state)
{
	for (unsigned i = 0; i < 5000; ++i) {
		uint32_t v = dt_rd(dt_qup, QUP_STATE);
		if ((v & QUP_STATE_VALID) && ((v & QUP_STATE_MASK) == state)) {
			return true;
		}
		delay(1);
	}
	return false;
}

static bool
dt_qup_set_state(uint32_t state)
{
	if (!(dt_rd(dt_qup, QUP_STATE) & QUP_STATE_VALID)) {
		return false;
	}
	dt_wr(dt_qup, QUP_STATE, state);
	return dt_qup_wait_state(state);
}

static bool
dt_qup_reset(void)
{
	dt_wr(dt_qup, QUP_SW_RESET, 1);
	bool ok = false;
	for (unsigned i = 0; i < 2000; ++i) {
		uint32_t v = dt_rd(dt_qup, QUP_STATE);
		if ((v & QUP_STATE_VALID) && !(v & QUP_STATE_MASK)) {
			ok = true;
			break;
		}
		delay(1);
	}
	if (!ok) {
		printf("SWEET TOUCH: QUP reset state=%#x\n", dt_rd(dt_qup, QUP_STATE));
		return false;
	}
	dt_wr(dt_qup, QUP_CONFIG, I2C_MINI_CORE | I2C_N_VAL_V2);
	dt_wr(dt_qup, QUP_I2C_MASTER_GEN, QUP_V2_TAGS_EN);
	ok = false;
	for (unsigned i = 0; i < 2000; ++i) {
		uint32_t v = dt_rd(dt_qup, QUP_STATE);
		if ((v & QUP_STATE_VALID) && (v & QUP_I2C_MAST_GEN)) {
			ok = true;
			break;
		}
		delay(1);
	}
	if (!ok) {
		printf("SWEET TOUCH: QUP master-gen state=%#x\n", dt_rd(dt_qup, QUP_STATE));
		return false;
	}
	dt_wr(dt_qup, QUP_IO_MODE, QUP_REPACK_EN);
	dt_wr(dt_qup, QUP_OPERATIONAL_MASK, 0);
	dt_wr(dt_qup, QUP_OPERATIONAL, 0xfff0u);
	dt_wr(dt_qup, QUP_ERROR_FLAGS, dt_rd(dt_qup, QUP_ERROR_FLAGS) & QUP_ERROR_MASK);
	dt_wr(dt_qup, QUP_I2C_STATUS,
	    dt_rd(dt_qup, QUP_I2C_STATUS) & I2C_STATUS_ERROR_MASK);
	return true;
}

static void
dt_qup_fifo_write(const uint8_t *bytes, unsigned len)
{
	unsigned i = 0;
	while (i < len) {
		uint32_t word = 0;
		for (unsigned j = 0; j < 4 && i < len; ++j, ++i) {
			word |= (uint32_t)bytes[i] << (j * 8);
		}
		dt_wr(dt_qup, QUP_OUT_FIFO_BASE, word);
	}
}

static bool
dt_qup_error(void)
{
	uint32_t err = dt_rd(dt_qup, QUP_ERROR_FLAGS) & QUP_ERROR_MASK;
	uint32_t st = dt_rd(dt_qup, QUP_I2C_STATUS);
	if (err || (st & I2C_STATUS_ERROR_MASK)) {
		printf("SWEET TOUCH: QUP err=%#x status=%#x op=%#x state=%#x\n",
		    err, st, dt_rd(dt_qup, QUP_OPERATIONAL), dt_rd(dt_qup, QUP_STATE));
		dt_wr(dt_qup, QUP_ERROR_FLAGS, err);
		dt_wr(dt_qup, QUP_I2C_STATUS, st & I2C_STATUS_ERROR_MASK);
		return true;
	}
	return false;
}

static bool
dt_qup_wait_bus_idle(void)
{
	for (unsigned i = 0; i < 20000; ++i) {
		if (!(dt_rd(dt_qup, QUP_I2C_STATUS) & I2C_STATUS_BUS_ACTIVE)) {
			return true;
		}
		delay(1);
	}
	printf("SWEET TOUCH: bus active timeout status=%#x\n",
	    dt_rd(dt_qup, QUP_I2C_STATUS));
	return false;
}

/* Fast-mode 400 kHz from the 19.2 MHz XO source (i2c-qup.c formula). */
static const uint32_t dt_qup_clk_ctl = (14u << 16) | (3u << 8) | 28u;

static bool
dt_i2c_write(const uint8_t *data, unsigned len)
{
	uint8_t buf[16];
	if (len == 0 || len > 11) {
		return false;
	}
	buf[0] = QUP_TAG_V2_START;
	buf[1] = DT_TOUCH_ADDR8;
	buf[2] = QUP_TAG_V2_DATAWR_STOP;
	buf[3] = (uint8_t)len;
	for (unsigned i = 0; i < len; ++i) {
		buf[4 + i] = data[i];
	}
	unsigned total = len + 4;
	if (!dt_qup_reset()) {
		return false;
	}
	dt_wr(dt_qup, QUP_MX_OUTPUT_CNT, 0);
	dt_wr(dt_qup, QUP_MX_INPUT_CNT, 0);
	dt_wr(dt_qup, QUP_MX_READ_CNT, 0);
	dt_wr(dt_qup, QUP_MX_WRITE_CNT, total);
	dt_wr(dt_qup, QUP_CONFIG, I2C_MINI_CORE | I2C_N_VAL_V2 | QUP_NO_INPUT);
	if (!dt_qup_set_state(QUP_RUN_STATE)) {
		printf("SWEET TOUCH: write run state failed\n");
		return false;
	}
	dt_wr(dt_qup, QUP_I2C_CLK_CTL, dt_qup_clk_ctl);
	if (!dt_qup_set_state(QUP_PAUSE_STATE)) {
		printf("SWEET TOUCH: write pause state failed\n");
		return false;
	}
	dt_qup_fifo_write(buf, total);
	if (!dt_qup_set_state(QUP_RUN_STATE)) {
		printf("SWEET TOUCH: write start failed\n");
		return false;
	}
	bool seen = false;
	for (unsigned i = 0; i < 20000; ++i) {
		uint32_t op = dt_rd(dt_qup, QUP_OPERATIONAL);
		if (dt_qup_error()) {
			return false;
		}
		if (op & (QUP_OUT_SVC_FLAG | QUP_MX_OUTPUT_DONE)) {
			dt_wr(dt_qup, QUP_OPERATIONAL, op & (QUP_OUT_SVC_FLAG | QUP_MX_OUTPUT_DONE));
			seen = true;
			break;
		}
		delay(1);
	}
	if (!seen) {
		printf("SWEET TOUCH: write busy op=%#x status=%#x\n",
		    dt_rd(dt_qup, QUP_OPERATIONAL), dt_rd(dt_qup, QUP_I2C_STATUS));
		return false;
	}
	bool idle = dt_qup_wait_bus_idle();
	dt_qup_set_state(QUP_RESET_STATE);
	return idle;
}

/* Combined write command + repeated-start read (the S6SY761 register read). */
static bool
dt_i2c_read(uint8_t cmd, uint8_t *rx, unsigned rlen)
{
	uint8_t tx0[5];
	uint8_t tags1[4];
	uint32_t words[20];
	if (rlen == 0 || rlen > 64) {
		return false;
	}
	tx0[0] = QUP_TAG_V2_START;
	tx0[1] = DT_TOUCH_ADDR8;
	tx0[2] = QUP_TAG_V2_DATAWR;
	tx0[3] = 1;
	tx0[4] = cmd;
	if (!dt_qup_reset()) {
		return false;
	}
	/* Message 0: one-byte command write, no STOP. */
	dt_wr(dt_qup, QUP_MX_OUTPUT_CNT, 0);
	dt_wr(dt_qup, QUP_MX_INPUT_CNT, 0);
	dt_wr(dt_qup, QUP_MX_READ_CNT, 0);
	dt_wr(dt_qup, QUP_MX_WRITE_CNT, sizeof(tx0));
	dt_wr(dt_qup, QUP_CONFIG, I2C_MINI_CORE | I2C_N_VAL_V2 | QUP_NO_INPUT);
	if (!dt_qup_set_state(QUP_RUN_STATE)) {
		return false;
	}
	dt_wr(dt_qup, QUP_I2C_CLK_CTL, dt_qup_clk_ctl);
	if (!dt_qup_set_state(QUP_PAUSE_STATE)) {
		return false;
	}
	dt_qup_fifo_write(tx0, sizeof(tx0));
	if (!dt_qup_set_state(QUP_RUN_STATE)) {
		return false;
	}
	bool seen = false;
	for (unsigned i = 0; i < 20000; ++i) {
		uint32_t op = dt_rd(dt_qup, QUP_OPERATIONAL);
		if (dt_qup_error()) {
			return false;
		}
		if (op & (QUP_OUT_SVC_FLAG | QUP_MX_OUTPUT_DONE)) {
			dt_wr(dt_qup, QUP_OPERATIONAL, op & (QUP_OUT_SVC_FLAG | QUP_MX_OUTPUT_DONE));
			seen = true;
			break;
		}
		delay(1);
	}
	if (!seen) {
		printf("SWEET TOUCH: cmd busy op=%#x status=%#x\n",
		    dt_rd(dt_qup, QUP_OPERATIONAL), dt_rd(dt_qup, QUP_I2C_STATUS));
		return false;
	}
	/* Pause keeps the bus held for the repeated START of the read. */
	if (!dt_qup_set_state(QUP_PAUSE_STATE)) {
		printf("SWEET TOUCH: cmd pause failed state=%#x\n", dt_rd(dt_qup, QUP_STATE));
		return false;
	}

	/* Message 1: read tag + rlen bytes. */
	tags1[0] = QUP_TAG_V2_START;
	tags1[1] = DT_TOUCH_ADDR8 | 1u;
	tags1[2] = QUP_TAG_V2_DATARD_STOP;
	tags1[3] = (uint8_t)rlen;
	dt_wr(dt_qup, QUP_MX_WRITE_CNT, QUP_CONFIG_DURING_RUN | sizeof(tags1));
	dt_wr(dt_qup, QUP_MX_READ_CNT, QUP_CONFIG_DURING_RUN | (rlen + 2));
	dt_wr(dt_qup, QUP_CONFIG, I2C_MINI_CORE | I2C_N_VAL_V2);
	dt_qup_fifo_write(tags1, sizeof(tags1));
	if (!dt_qup_set_state(QUP_RUN_STATE)) {
		printf("SWEET TOUCH: read run failed state=%#x\n", dt_rd(dt_qup, QUP_STATE));
		return false;
	}
	bool got = false;
	for (unsigned i = 0; i < 50000; ++i) {
		uint32_t op = dt_rd(dt_qup, QUP_OPERATIONAL);
		if (dt_qup_error()) {
			return false;
		}
		if (op & (QUP_IN_SVC_FLAG | QUP_MX_INPUT_DONE)) {
			dt_wr(dt_qup, QUP_OPERATIONAL, op & (QUP_IN_SVC_FLAG | QUP_MX_INPUT_DONE));
			got = true;
			break;
		}
		delay(1);
	}
	if (!got) {
		printf("SWEET TOUCH: read timeout op=%#x status=%#x\n",
		    dt_rd(dt_qup, QUP_OPERATIONAL), dt_rd(dt_qup, QUP_I2C_STATUS));
		return false;
	}
	unsigned total = rlen + 2;
	unsigned nwords = (total + 3) / 4;
	if (nwords > sizeof(words) / sizeof(words[0])) {
		return false;
	}
	for (unsigned i = 0; i < nwords; ++i) {
		words[i] = dt_rd(dt_qup, QUP_IN_FIFO_BASE);
	}
	for (unsigned i = 0; i < rlen; ++i) {
		unsigned pos = i + 2; /* skip two read-tag bytes */
		rx[i] = (uint8_t)(words[pos / 4] >> ((pos % 4) * 8));
	}
	bool idle = dt_qup_wait_bus_idle();
	dt_qup_set_state(QUP_RESET_STATE);
	return idle;
}


/* --- SPMI PMIC arbiter (v2, msm8998) diagnostic / regulator helpers --- */
#define DT_SPMI_CORE_PA    0x0800f000u
#define DT_SPMI_CNFG_PA    0x0800a000u
#define DT_SPMI_CHNLS_PA   0x08400000u
#define DT_SPMI_OBSRV_PA   0x09400000u
#define DT_SPMI_MAX_APID   512u

static vm_offset_t dt_spmi_core, dt_spmi_cnfg;
static vm_offset_t dt_spmi_chnls[16], dt_spmi_obsv[16];
static unsigned dt_spmi_apids[16], dt_spmi_nmap;

static int
dt_spmi_map_apid(unsigned apid)
{
	for (unsigned i = 0; i < dt_spmi_nmap; ++i) {
		if (dt_spmi_apids[i] == apid) {
			return (int)i;
		}
	}
	if (dt_spmi_nmap >= 16 || apid >= DT_SPMI_MAX_APID) {
		return -1;
	}
	vm_offset_t w = ml_io_map(DT_SPMI_CHNLS_PA + apid * 0x8000u, 0x2000u);
	vm_offset_t r = ml_io_map(DT_SPMI_OBSRV_PA + apid * 0x8000u, 0x2000u);
	if (!w || !r) {
		return -1;
	}
	unsigned i = dt_spmi_nmap++;
	dt_spmi_apids[i] = apid;
	dt_spmi_chnls[i] = w;
	dt_spmi_obsv[i] = r;
	return (int)i;
}

static unsigned
dt_spmi_find_apid(unsigned sid, unsigned addr, unsigned *owner)
{
	unsigned ppid = (sid << 8) | ((addr >> 8) & 0xffu);
	for (unsigned apid = 0; apid < DT_SPMI_MAX_APID; ++apid) {
		uint32_t v = dt_rd(dt_spmi_core, 0x800u + 4u * apid);
		if (v && ((v >> 8) & 0xfffu) == ppid) {
			*owner = dt_spmi_cnfg ? (dt_rd(dt_spmi_cnfg, 0x700u + 4u * apid) & 7u) : 0xffu;
			return apid;
		}
	}
	return 0xffffffffu;
}

static bool
dt_spmi_read(unsigned sid, unsigned addr, unsigned len, uint8_t *out)
{
	if (!dt_spmi_core || !dt_spmi_cnfg || len < 1 || len > 8) {
		return false;
	}
	unsigned owner = 0;
	unsigned apid = dt_spmi_find_apid(sid, addr, &owner);
	if (apid == 0xffffffffu) {
		printf("SWEET SPMI: no APID sid=%u addr=%#x\n", sid, addr);
		return false;
	}
	int idx = dt_spmi_map_apid(apid);
	if (idx < 0) {
		printf("SWEET SPMI: map failed apid=%u\n", apid);
		return false;
	}
	vm_offset_t ob = dt_spmi_obsv[idx]; /* EE0 page */
	uint8_t bc = (uint8_t)(len - 1u);
	uint32_t cmd = (1u << 27) | ((addr & 0xffu) << 4) | bc; /* EXT_READL */
	__asm__ volatile("dmb oshst" ::: "memory");
	dt_wr(ob, 0x00u, cmd);
	__asm__ volatile("dsb osh" ::: "memory");
	uint32_t status = 0;
	for (unsigned i = 0; i < 1000; ++i) {
		status = dt_rd(ob, 0x08u);
		if (status & 1u) {
			break;
		}
		delay(1);
	}
	if (!(status & 1u) || (status & 0x0eu)) {
		printf("SWEET SPMI: xfer fail sid=%u addr=%#x apid=%u own=%u st=%#x\n",
		    sid, addr, apid, owner, status);
		return false;
	}
	uint32_t d0 = dt_rd(ob, 0x18u);
	uint32_t d1 = dt_rd(ob, 0x1cu);
	for (unsigned i = 0; i < len && i < 4; ++i) {
		out[i] = (uint8_t)(d0 >> (8u * i));
	}
	for (unsigned i = 4; i < len; ++i) {
		out[i] = (uint8_t)(d1 >> (8u * (i - 4u)));
	}
	return true;
}

static bool
dt_spmi_write(unsigned sid, unsigned addr, unsigned len, const uint8_t *in)
{
	if (!dt_spmi_core || !dt_spmi_cnfg || len < 1 || len > 8) {
		return false;
	}
	unsigned owner = 0;
	unsigned apid = dt_spmi_find_apid(sid, addr, &owner);
	printf("SWEET SPMI: W1 apid=%u own=%u\n", apid, owner);
	if (apid == 0xffffffffu) {
		printf("SWEET SPMI: write no APID sid=%u addr=%#x\n", sid, addr);
		return false;
	}
	int idx = dt_spmi_map_apid(apid);
	printf("SWEET SPMI: W2 idx=%d\n", idx);
	if (idx < 0) {
		return false;
	}
	vm_offset_t ch = dt_spmi_chnls[idx];
	uint32_t d0 = 0, d1 = 0;
	for (unsigned i = 0; i < len && i < 4; ++i) {
		d0 |= (uint32_t)in[i] << (8u * i);
	}
	for (unsigned i = 4; i < len; ++i) {
		d1 |= (uint32_t)in[i] << (8u * (i - 4u));
	}
	printf("SWEET SPMI: W3 ch=%#lx d0=%#x\n", (unsigned long)ch, d0);
	*(volatile uint32_t *)(ch + 0x10u) = d0;
	__asm__ volatile("dmb oshst" ::: "memory");
	printf("SWEET SPMI: W3a wdata0 done\n");
	if (len > 4) {
		*(volatile uint32_t *)(ch + 0x14u) = d1;
		__asm__ volatile("dmb oshst" ::: "memory");
	}
	printf("SWEET SPMI: W3b st=%#x\n", *(volatile uint32_t *)(ch + 0x08u));
	uint8_t bc = (uint8_t)(len - 1u);
	uint32_t cmd = ((addr & 0xffu) << 4) | bc; /* EXT_WRITEL */
	printf("SWEET SPMI: W3c cmd=%#x\n", cmd);
	*(volatile uint32_t *)(ch + 0x00u) = cmd;
	printf("SWEET SPMI: W4 cmd written\n");
	__asm__ volatile("dsb osh" ::: "memory");
	printf("SWEET SPMI: W4a dsb done st=%#x\n", *(volatile uint32_t *)(ch + 0x08u));
	uint32_t status = 0;
	for (unsigned i = 0; i < 100; ++i) {
		status = dt_rd(ch, 0x08u);
		if (status & 1u) {
			break;
		}
		delay(1);
	}
	printf("SWEET SPMI: W5 st=%#x\n", status);
	if (!(status & 1u) || (status & 0x0eu)) {
		printf("SWEET SPMI: write fail sid=%u addr=%#x apid=%u own=%u st=%#x\n",
		    sid, addr, apid, owner, status);
		return false;
	}
	return true;
}


/* --- RPM GLINK minimal client (qcom,glink-rpm-native-xprt, msm8998) --- */
#define DT_RPM_MSGRAM_PA     0x00778000u
#define DT_RPM_MSGRAM_SIZE   0x7000u
#define DT_RPM_TOC_SIZE      256u
#define DT_RPM_IRQ_PA        0x17911008u
#define DT_RPM_TOC_ID        0x67727430u
#define DT_RPM_TX_FIFO_ID    0x61703272u
#define DT_RPM_RX_FIFO_ID    0x72326170u

#define GLINK_CMD_VERSION          0u
#define GLINK_CMD_VERSION_ACK      1u
#define GLINK_CMD_OPEN             2u
#define GLINK_CMD_CLOSE            3u
#define GLINK_CMD_OPEN_ACK         4u
#define GLINK_CMD_RX_INTENT        5u
#define GLINK_CMD_RX_DONE          6u
#define GLINK_CMD_RX_INTENT_REQ    7u
#define GLINK_CMD_RX_INTENT_REQ_ACK 8u
#define GLINK_CMD_TX_DATA          9u
#define GLINK_CMD_ZERO_COPY_TX_DATA 10u
#define GLINK_CMD_CLOSE_ACK        11u
#define GLINK_CMD_TX_DATA_CONT     12u
#define GLINK_CMD_READ_NOTIF       13u
#define GLINK_CMD_RX_DONE_W_REUSE  14u
#define GLINK_CMD_SIGNALS          15u
#define GLINK_CMD_TRACER_PKT       16u
#define GLINK_CMD_TRACER_PKT_CONT  17u

#define DT_RPM_LCID                1u
#define DT_RPM_FEATURES            4u  /* TRACER_PKT_FEATURE */

static vm_offset_t dt_rpm_msg, dt_rpm_irqreg;
static vm_offset_t dt_rpm_tx_fifo, dt_rpm_rx_fifo;
static volatile uint32_t *dt_rpm_tx_desc, *dt_rpm_rx_desc;
static uint32_t dt_rpm_tx_size, dt_rpm_rx_size;
static uint32_t dt_rpm_rx_payload[128];
static bool dt_rpm_local_ver, dt_rpm_remote_ver, dt_rpm_open_ack;
static uint32_t dt_rpm_ack_count, dt_rpm_last_ack;

static void
dt_rpm_ring_irq(void)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(dt_rpm_irqreg + (DT_RPM_IRQ_PA & 0xfffu)) = 1u;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
dt_rpm_tx_words(const uint32_t *w, unsigned nwords)
{
	if (!dt_rpm_tx_desc || !dt_rpm_tx_fifo || !dt_rpm_tx_size || !nwords) {
		return false;
	}
	uint32_t wi = dt_rpm_tx_desc[1];
	uint32_t ri = dt_rpm_tx_desc[0];
	if (wi >= dt_rpm_tx_size || ri >= dt_rpm_tx_size) {
		printf("SWEET RPM: bad tx idx r=%u w=%u size=%u\n", ri, wi, dt_rpm_tx_size);
		return false;
	}
	uint32_t avail = (ri <= wi) ? (ri + dt_rpm_tx_size - wi) : (ri - wi);
	if (avail <= 16u) {
		avail = 0;
	} else {
		avail -= 16u;
	}
	if (nwords * 4u > avail) {
		printf("SWEET RPM: tx full need=%u avail=%u r=%u w=%u\n",
		    nwords * 4u, avail, ri, wi);
		return false;
	}
	for (unsigned i = 0; i < nwords; ++i) {
		*(volatile uint32_t *)(dt_rpm_tx_fifo + wi) = w[i];
		wi += 4u;
		if (wi >= dt_rpm_tx_size) {
			wi -= dt_rpm_tx_size;
		}
	}
	dt_rpm_tx_desc[1] = wi;
	dt_rpm_ring_irq();
	return true;
}

static void
dt_rpm_send_cmd(uint32_t w0, uint32_t w1)
{
	uint32_t w[2];
	w[0] = w0;
	w[1] = w1;
	if (!dt_rpm_tx_words(w, 2)) {
		printf("SWEET RPM: send cmd %u failed\n", w0 & 0xffffu);
	}
}

static void
dt_rpm_send_data(const uint32_t *payload, uint32_t nbytes)
{
	if (nbytes & 3u) {
		printf("SWEET RPM: unaligned data len=%u\n", nbytes);
		return;
	}
	uint32_t frame[64];
	unsigned n = 0;
	unsigned pwords = nbytes / 4u;
	unsigned pad = (((nbytes + 7u) & ~7u) - nbytes) / 4u;
	if (n + 4u + pwords + pad > sizeof(frame) / sizeof(frame[0])) {
		printf("SWEET RPM: data too large %u\n", nbytes);
		return;
	}
	frame[n++] = GLINK_CMD_TX_DATA | (DT_RPM_LCID << 16);
	frame[n++] = 1u; /* dummy riid (intentless) */
	frame[n++] = nbytes;
	frame[n++] = 0u; /* size_left */
	for (unsigned i = 0; i < pwords; ++i) {
		frame[n++] = payload[i];
	}
	while (pad--) {
		frame[n++] = 0u;
	}
	if (!dt_rpm_tx_words(frame, n)) {
		printf("SWEET RPM: send data failed len=%u\n", nbytes);
	}
}

static void
dt_rpm_ring_get(uint32_t *ri, uint32_t nbytes, void *dst)
{
	uint32_t *out = (uint32_t *)dst;
	unsigned n = nbytes / 4u;
	for (unsigned i = 0; i < n; ++i) {
		out[i] = *(volatile uint32_t *)(dt_rpm_rx_fifo + *ri);
		*ri += 4u;
		if (*ri >= dt_rpm_rx_size) {
			*ri -= dt_rpm_rx_size;
		}
	}
}

static int
dt_rpm_poll_once(void)
{
	uint32_t ri = dt_rpm_rx_desc[0];
	uint32_t wi = dt_rpm_rx_desc[1];
	if (ri >= dt_rpm_rx_size || wi >= dt_rpm_rx_size) {
		return 0;
	}
	uint32_t avail = (wi >= ri) ? (wi - ri) :
	    (dt_rpm_rx_size - ri + wi);
	if (avail < 8u) {
		return 0;
	}
	uint32_t nri = ri;
	uint32_t hdr[2];
	dt_rpm_ring_get(&nri, 8u, hdr);
	uint32_t id = hdr[0] & 0xffffu;
	uint32_t p1 = hdr[0] >> 16;
	uint32_t p2 = hdr[1];
	uint32_t extra = 0;

	if (id == GLINK_CMD_OPEN) {
		extra = (p2 + 7u) & ~7u;
	} else if (id == GLINK_CMD_RX_INTENT) {
		if (p2 > 64u) {
			printf("SWEET RPM: RX bad intent count=%u\n", p2);
			return 0;
		}
		extra = p2 * 8u;
	} else if (id == GLINK_CMD_TX_DATA || id == GLINK_CMD_TX_DATA_CONT ||
	    id == GLINK_CMD_TRACER_PKT || id == GLINK_CMD_TRACER_PKT_CONT) {
		if (avail < 16u) {
			return 0;
		}
		uint32_t d[2];
		uint32_t nri2 = nri;
		dt_rpm_ring_get(&nri2, 8u, d);
		uint32_t frag = d[0];
		if (frag > 4096u) {
			printf("SWEET RPM: RX bad frag=%u\n", frag);
			return 0;
		}
		extra = 8u + ((frag + 7u) & ~7u);
	}
	if (avail < 8u + extra) {
		return 0;
	}
	unsigned stored = extra;
	if (extra) {
		unsigned maxb = sizeof(dt_rpm_rx_payload);
		if (extra <= maxb) {
			dt_rpm_ring_get(&nri, extra, dt_rpm_rx_payload);
		} else {
			dt_rpm_ring_get(&nri, maxb, dt_rpm_rx_payload);
			uint32_t skip = extra - maxb;
			while (skip >= 4u) {
				uint32_t dummy;
				dt_rpm_ring_get(&nri, 4u, &dummy);
				skip -= 4u;
			}
			stored = maxb;
		}
	}
	dt_rpm_rx_desc[0] = nri;
	__asm__ volatile("dmb osh" ::: "memory");

	switch (id) {
	case GLINK_CMD_VERSION: {
		uint32_t ver = p1;
		uint32_t feat = p2 & DT_RPM_FEATURES;
		printf("SWEET RPM: RX VERSION ver=%u feat=%#x\n", p1, p2);
		if (ver > 1u) {
			ver = 1u;
		}
		dt_rpm_remote_ver = true;
		dt_rpm_send_cmd(GLINK_CMD_VERSION_ACK | (ver << 16), feat);
		break;
	}
	case GLINK_CMD_VERSION_ACK:
		printf("SWEET RPM: RX VERSION_ACK ver=%u feat=%#x\n", p1, p2);
		dt_rpm_local_ver = true;
		break;
	case GLINK_CMD_OPEN_ACK:
		printf("SWEET RPM: RX OPEN_ACK lcid=%u p2=%#x\n", p1, p2);
		if (p1 == DT_RPM_LCID) {
			dt_rpm_open_ack = true;
		}
		break;
	case GLINK_CMD_OPEN: {
		char name[40];
		unsigned nl = p2 < sizeof(name) - 1 ? p2 : sizeof(name) - 1;
		unsigned have = stored;
		unsigned words = have / 4u;
		unsigned j = 0;
		for (unsigned i = 0; i < words && j < nl; ++i) {
			uint32_t v = dt_rpm_rx_payload[i];
			for (unsigned k = 0; k < 4u && j < nl; ++k) {
				uint8_t c = (uint8_t)(v >> (k * 8u));
				name[j++] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
			}
		}
		name[j] = '\0';
		printf("SWEET RPM: RX OPEN lcid=%u namelen=%u name=%s\n", p1, p2, name);
		dt_rpm_send_cmd(GLINK_CMD_OPEN_ACK | (p1 << 16), 0u);
		break;
	}
	case GLINK_CMD_CLOSE:
		printf("SWEET RPM: RX CLOSE lcid=%u\n", p1);
		dt_rpm_send_cmd(GLINK_CMD_CLOSE_ACK | (p1 << 16), 0u);
		break;
	case GLINK_CMD_RX_INTENT:
		printf("SWEET RPM: RX INTENT lcid=%u count=%u\n", p1, p2);
		break;
	case GLINK_CMD_RX_DONE:
	case GLINK_CMD_RX_DONE_W_REUSE:
		printf("SWEET RPM: RX DONE lcid=%u liid=%u id=%u\n", p1, p2, id);
		break;
	case GLINK_CMD_RX_INTENT_REQ:
		printf("SWEET RPM: RX INTENT_REQ lcid=%u size=%u\n", p1, p2);
		break;
	case GLINK_CMD_RX_INTENT_REQ_ACK:
		printf("SWEET RPM: RX INTENT_REQ_ACK lcid=%u resp=%u\n", p1, p2);
		break;
	case GLINK_CMD_TX_DATA:
	case GLINK_CMD_TX_DATA_CONT:
	case GLINK_CMD_TRACER_PKT:
	case GLINK_CMD_TRACER_PKT_CONT: {
		/* payload[0]=frag_size payload[1]=size_remaining, data at [2] */
		uint32_t frag = stored >= 8u ? dt_rpm_rx_payload[0] : 0u;
		uint32_t rem = stored >= 8u ? dt_rpm_rx_payload[1] : 0u;
		uint32_t dwords = frag / 4u;
		uint32_t maxw = stored >= 8u ? (stored - 8u) / 4u : 0u;
		if (dwords > maxw) {
			dwords = maxw;
		}
		printf("SWEET RPM: RX DATA id=%u lcid=%u riid=%u frag=%u rem=%u\n",
		    id, p1, hdr[1], frag, rem);
		if (frag >= 20u && stored >= 8u + 20u) {
			dt_rpm_ack_count++;
			dt_rpm_last_ack = dt_rpm_rx_payload[2 + 4];
			printf("SWEET RPM: ACK req=%#x rlen=%u rsc=%u mlen=%u id=%u\n",
			    dt_rpm_rx_payload[2], dt_rpm_rx_payload[3],
			    dt_rpm_rx_payload[4], dt_rpm_rx_payload[5],
			    dt_rpm_rx_payload[6]);
		}
		for (uint32_t i = 0; i < dwords && i < 8u; ++i) {
			printf("SWEET RPM: DATA[%u]=%#x\n", i,
			    dt_rpm_rx_payload[2 + i]);
		}
		break;
	}
	case GLINK_CMD_READ_NOTIF:
		printf("SWEET RPM: RX READ_NOTIF\n");
		dt_rpm_ring_irq();
		break;
	case GLINK_CMD_SIGNALS:
		printf("SWEET RPM: RX SIGNALS lcid=%u sigs=%#x\n", p1, p2);
		break;
	default:
		printf("SWEET RPM: RX unknown id=%u p1=%u p2=%#x\n", id, p1, p2);
		break;
	}
	return 1;
}

static int
dt_rpm_drain(void)
{
	int n = 0;
	while (n < 32 && dt_rpm_poll_once()) {
		++n;
	}
	return n;
}

static bool
dt_rpm_setup(void)
{
	printf("SWEET RPM: setup enter\n");
	dt_rpm_msg = ml_io_map(DT_RPM_MSGRAM_PA, DT_RPM_MSGRAM_SIZE);
	printf("SWEET RPM: msg map=%#lx\n", (unsigned long)dt_rpm_msg);
	dt_rpm_irqreg = ml_io_map(DT_RPM_IRQ_PA & ~0xfffu, 0x1000u);
	printf("SWEET RPM: irq map=%#lx\n", (unsigned long)dt_rpm_irqreg);
	if (!dt_rpm_msg || !dt_rpm_irqreg) {
		printf("SWEET RPM: MMIO map failed\n");
			return false;
	}
	vm_offset_t toc = dt_rpm_msg + DT_RPM_MSGRAM_SIZE - DT_RPM_TOC_SIZE;
	uint32_t *t = (uint32_t *)toc;
	printf("SWEET RPM: reading toc\n");
	uint32_t toc_id = *(volatile uint32_t *)(toc + 0);
	uint32_t toc_n = *(volatile uint32_t *)(toc + 4);
	printf("SWEET RPM: toc id=%#x entries=%u\n", toc_id, toc_n);
	if (toc_id != DT_RPM_TOC_ID || toc_n == 0 || toc_n > 20u) {
		printf("SWEET RPM: invalid toc\n");
		return false;
	}
	uint32_t n = toc_n;
	for (uint32_t i = 0; i < n; ++i) {
		printf("SWEET RPM: toc[%u] id=%#x off=%#x size=%#x\n",
		    i, t[2 + i * 3u], t[3 + i * 3u], t[4 + i * 3u]);
	}
	uint32_t tx_off = 0, tx_sz = 0, rx_off = 0, rx_sz = 0;
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t eid = t[2 + i * 3u];
		uint32_t eoff = t[3 + i * 3u];
		uint32_t esz = t[4 + i * 3u];
		if (eid == DT_RPM_TX_FIFO_ID) {
			tx_off = eoff;
			tx_sz = esz;
		} else if (eid == DT_RPM_RX_FIFO_ID) {
			rx_off = eoff;
			rx_sz = esz;
		}
	}
	if (!tx_off || !rx_off || !tx_sz || !rx_sz ||
	    tx_off + 8u + tx_sz > DT_RPM_MSGRAM_SIZE ||
	    rx_off + 8u + rx_sz > DT_RPM_MSGRAM_SIZE) {
		printf("SWEET RPM: bad fifos tx=%#x/%u rx=%#x/%u\n",
		    tx_off, tx_sz, rx_off, rx_sz);
		return false;
	}
	dt_rpm_tx_desc = (volatile uint32_t *)(dt_rpm_msg + tx_off);
	dt_rpm_tx_fifo = dt_rpm_msg + tx_off + 8u;
	dt_rpm_tx_size = tx_sz;
	dt_rpm_rx_desc = (volatile uint32_t *)(dt_rpm_msg + rx_off);
	dt_rpm_rx_fifo = dt_rpm_msg + rx_off + 8u;
	dt_rpm_rx_size = rx_sz;
	printf("SWEET RPM: tx off=%#x sz=%#x idx r=%u w=%u; rx off=%#x sz=%#x idx r=%u w=%u\n",
	    tx_off, tx_sz, dt_rpm_tx_desc[0], dt_rpm_tx_desc[1],
	    rx_off, rx_sz, dt_rpm_rx_desc[0], dt_rpm_rx_desc[1]);
	return true;
}

static int
dt_rpm_wait_ver(unsigned ms)
{
	for (unsigned i = 0; i < ms; ++i) {
		dt_rpm_drain();
		if (dt_rpm_local_ver && dt_rpm_remote_ver) {
			return 1;
		}
		dt_wait(1);
	}
	return 0;
}

static int
dt_rpm_wait_open(unsigned ms)
{
	for (unsigned i = 0; i < ms; ++i) {
		dt_rpm_drain();
		if (dt_rpm_open_ack) {
			return 1;
		}
		dt_wait(1);
	}
	return 0;
}

static int
dt_rpm_wait_ack(uint32_t prev, unsigned ms)
{
	for (unsigned i = 0; i < ms; ++i) {
		dt_rpm_drain();
		if (dt_rpm_ack_count != prev) {
			return 1;
		}
		dt_wait(1);
	}
	return 0;
}

static void
dt_rpm_send_ldo(uint32_t res_id, uint32_t uvolts, uint32_t msg_id)
{
	/* RPM v0 format, active set, "ldoa" resource, swen=1 + uv=uvolts */
	uint32_t m[16];
	unsigned n = 0;
	m[n++] = 0x00716572u;      /* req\0 */
	m[n++] = 24u + 20u;        /* request_len = data_len + 28 - 8 */
	m[n++] = msg_id;
	m[n++] = 0u;               /* MSM_RPM_CTX_ACTIVE_SET */
	m[n++] = 0x616f646cu;      /* ldoa */
	m[n++] = res_id;
	m[n++] = 24u;              /* data_len: two 12-byte KVPs */
	m[n++] = 0x6e657773u;      /* swen */
	m[n++] = 4u;
	m[n++] = 1u;
	m[n++] = 0x00007675u;      /* uv */
	m[n++] = 4u;
	m[n++] = uvolts;
	printf("SWEET RPM: TX ldoa%u uv=%u msg_id=%u bytes=%u\n",
	    res_id, uvolts, msg_id, n * 4u);
	dt_rpm_send_data(m, n * 4u);
}

static void
dt_rpm_enable_tsp(void)
{
	dt_rpm_local_ver = false;
	dt_rpm_remote_ver = false;
	dt_rpm_open_ack = false;
	dt_rpm_ack_count = 0;
	dt_rpm_last_ack = 0;
	if (!dt_rpm_setup()) {
		return;
	}
	/* Same AP-side reset as Linux glink_rpm_native_probe(). */
	dt_rpm_tx_desc[1] = 0u;
	dt_rpm_rx_desc[0] = 0u;
	__asm__ volatile("dsb osh" ::: "memory");
	printf("SWEET RPM: reset AP indices\n");

	/* link_up: VERSION_CMD(version=1, features=TRACER_PKT_FEATURE) */
	dt_rpm_send_cmd(GLINK_CMD_VERSION | (1u << 16), DT_RPM_FEATURES);
	printf("SWEET RPM: sent VERSION_CMD\n");
	int vok = dt_rpm_wait_ver(500);
	printf("SWEET RPM: ver_wait=%d local_ack=%d remote_cmd=%d\n",
	    vok, dt_rpm_local_ver, dt_rpm_remote_ver);

	/* open channel "rpm_requests" (lcid=1, length includes NUL) */
	uint32_t open[6];
	open[0] = GLINK_CMD_OPEN | (DT_RPM_LCID << 16);
	open[1] = 13u;
	open[2] = 0x5f6d7072u; /* rpm_ */
	open[3] = 0x75716572u; /* requ */
	open[4] = 0x73747365u; /* ests */
	open[5] = 0x00000000u; /* NUL + pad */
	if (!dt_rpm_tx_words(open, 6)) {
		printf("SWEET RPM: send OPEN failed\n");
		return;
	}
	printf("SWEET RPM: sent OPEN rpm_requests\n");
	int ook = dt_rpm_wait_open(1000);
	printf("SWEET RPM: open_wait=%d ack=%d\n", ook, dt_rpm_open_ack);

	uint32_t prev = dt_rpm_ack_count;
	dt_rpm_send_ldo(6u, 1800000u, 2u);
	int a1 = dt_rpm_wait_ack(prev, 500);
	printf("SWEET RPM: ldo6 ack_wait=%d acks=%u\n", a1, dt_rpm_ack_count);
	prev = dt_rpm_ack_count;
	dt_rpm_send_ldo(28u, 3000000u, 3u);
	int a2 = dt_rpm_wait_ack(prev, 500);
	printf("SWEET RPM: ldo28 ack_wait=%d acks=%u last_ack=%u\n",
	    a2, dt_rpm_ack_count, dt_rpm_last_ack);
	dt_rpm_drain();
}

static bool
dt_ldo_enable(const char *name, unsigned sid, unsigned per)
{
	unsigned addr = per << 8;
	uint32_t apid_owner = 0;
	printf("SWEET SPMI: L0 %s sid=%u addr=%#x\n", name, sid, addr);
	unsigned apid = dt_spmi_find_apid(sid, addr, &apid_owner);
	printf("SWEET SPMI: L1 apid=%u own=%u\n", apid, apid_owner);
	uint8_t ctl[8] = {0}, en[1] = {0}, rb[1] = {0};
	if (apid == 0xffffffffu || !dt_spmi_read(sid, addr + 0x40u, 8, ctl)) {
		printf("SWEET SPMI: %s probe failed apid=%u\n", name, apid);
		return false;
	}
	printf("SWEET SPMI: L2 ctl=%02x %02x %02x %02x %02x %02x %02x %02x\n",
	    ctl[0], ctl[1], ctl[2], ctl[3], ctl[4], ctl[5], ctl[6], ctl[7]);
	(void)en;
	printf("SWEET SPMI: %s write skipped (chls access hangs here)\n", name);
	if (!dt_spmi_read(sid, addr + 0x46u, 1, rb)) {
		return false;
	}
	printf("SWEET SPMI: %s sid%u per=%#x apid=%u own=%u mode=%#x en_before=%#x en_after=%#x vset=%#x%02x\n",
	    name, sid, per, apid, apid_owner, ctl[5], ctl[6], rb[0], ctl[1], ctl[0]);
	return (rb[0] & 0x80u) != 0;
}

static void
dt_spmi_probe(void)
{
	dt_spmi_core = ml_io_map(DT_SPMI_CORE_PA, 0x1000u);
	dt_spmi_cnfg = ml_io_map(DT_SPMI_CNFG_PA, 0x1000u);
	if (!dt_spmi_core || !dt_spmi_cnfg) {
		printf("SWEET SPMI: map failed\n");
		return;
	}
	printf("SWEET SPMI: ver=%#x info=%#x\n", dt_rd(dt_spmi_core, 0),
	    dt_rd(dt_spmi_core, 4));
	dt_ldo_enable("tsp_io", 1, 0x45u);
	dt_ldo_enable("tsp_avdd", 1, 0x5bu);
	dt_rpm_enable_tsp();
	dt_ldo_enable("tsp_io", 1, 0x45u);
	dt_ldo_enable("tsp_avdd", 1, 0x5bu);
	delay(20000);
	printf("SWEET TOUCH: post-ldo io6=%#x io7=%#x irq=%#x\n",
	    dt_rd(dt_i2c_pins, 4), dt_rd(dt_i2c_pins, 0x1004),
	    dt_rd(dt_irq_pin, 4));
}

static void
dt_touch_report(const uint8_t *ev)
{
	if ((ev[0] & 3u) != 0 || !(ev[0] & 0x3cu)) {
		return; /* not a coordinate event */
	}
	unsigned tid = ((ev[0] & 0x3cu) >> 2) - 1u;
	unsigned state = (ev[0] & 0xc0u) >> 6;
	if (tid >= DT_TOUCH_MAX) {
		return;
	}
	unsigned rawx = ((unsigned)ev[1] << 4) | (ev[3] >> 4);
	unsigned rawy = ((unsigned)ev[2] << 4) | (ev[3] & 0xfu);
	int x = (int)(rawx * DT_TS_MAX_LOGICAL / 4096u);
	int y = (int)(rawy * DT_TS_MAX_LOGICAL_Y / 4096u);
	if (x >= DT_TS_MAX_LOGICAL) {
		x = DT_TS_MAX_LOGICAL - 1;
	}
	if (y >= DT_TS_MAX_LOGICAL_Y) {
		y = DT_TS_MAX_LOGICAL_Y - 1;
	}
	if (state == 1 || state == 2) { /* press / move */
		if (!dt_down[tid]) {
			printf("SWEET TOUCH: down id=%u raw=%u,%u logical=%d,%d\n",
			    tid, rawx, rawy, x, y);
		}
		dt_down[tid] = true;
		dt_x[tid] = (uint16_t)x;
		dt_y[tid] = (uint16_t)y;
		if (tid < 5) {
			sweet_hid_touch((int)tid, 1, x, y);
		}
	} else if (state == 3 && dt_down[tid]) { /* release */
		dt_down[tid] = false;
		if (tid < 5) {
			sweet_hid_touch((int)tid, 0, dt_x[tid], dt_y[tid]);
		}
	}
}

static void
dt_touch_thread(void *arg, wait_result_t result)
{
	uint8_t ev[8];
	unsigned errors = 0;
	(void)arg;
	(void)result;
	printf("SWEET TOUCH: worker started\n");
	for (;;) {
		if (dt_irq_level()) {
			dt_wait(8);
			continue;
		}
		if (!dt_i2c_read(0x60, ev, sizeof(ev))) { /* READ_ONE_EVENT */
			if (++errors <= 8 || !(errors & 255u)) {
				printf("SWEET TOUCH: event read failed (%u)\n", errors);
			}
			dt_wait(20);
			continue;
		}
		if (!ev[0]) {
			dt_wait(4);
			continue;
		}
		errors = 0;
		dt_touch_report(ev);
	}
}

void
dreamqlte_touch_init(void)
{
	uint8_t b[11];
	thread_t thread;
	int enabled = 1;
	(void)PE_parse_boot_argn("dreamtouch", &enabled, sizeof(enabled));
	if (!enabled) {
		printf("SWEET TOUCH: disabled\n");
		return;
	}
	dt_qup = ml_io_map(DT_TOUCH_QUP_PA, 0x1000);
	dt_gcc = ml_io_map(DT_TOUCH_GCC_PA, 0xb0000);
	dt_i2c_pins = ml_io_map(DT_TOUCH_I2C_PINS_PA, 0x2000);
	dt_irq_pin = ml_io_map(DT_TOUCH_IRQ_PIN_PA, 0x1000);
	if (!dt_qup || !dt_gcc || !dt_i2c_pins || !dt_irq_pin) {
		printf("SWEET TOUCH: MMIO mapping failed\n");
		return;
	}
	dt_touch_clocks();
	/* I2C8 pins: blsp_i2c8 function 3, 2 mA, no pulls, input. */
	/* Diagnostic: GPIO input / internal pull-up / back to blsp_i2c8. */
	dt_pin_set(dt_i2c_pins, 0, 0, 0, 0, false);
	dt_pin_set(dt_i2c_pins, 1, 0, 0, 0, false);
	delay(1000);
	printf("SWEET TOUCH: gpio in ctl=%#x,%#x io=%#x,%#x\n",
	    dt_rd(dt_i2c_pins, 0), dt_rd(dt_i2c_pins, 0x1000),
	    dt_rd(dt_i2c_pins, 4), dt_rd(dt_i2c_pins, 0x1004));
	dt_pin_set(dt_i2c_pins, 0, 0, 3, 0, false);
	dt_pin_set(dt_i2c_pins, 1, 0, 3, 0, false);
	delay(1000);
	printf("SWEET TOUCH: gpio pullup ctl=%#x,%#x io=%#x,%#x\n",
	    dt_rd(dt_i2c_pins, 0), dt_rd(dt_i2c_pins, 0x1000),
	    dt_rd(dt_i2c_pins, 4), dt_rd(dt_i2c_pins, 0x1004));
	dt_pin_set(dt_i2c_pins, 0, 3, 3, 0, false);
	dt_pin_set(dt_i2c_pins, 1, 3, 3, 0, false);
	/* Attention GPIO121 input, no pull. */
	dt_pin_set(dt_irq_pin, 0, 0, 0, 0, false);
	delay(1000);
	printf("SWEET TOUCH: i2c pullup ctl=%#x,%#x io=%#x,%#x irq_ctl=%#x irq_io=%#x\n",
	    dt_rd(dt_i2c_pins, 0), dt_rd(dt_i2c_pins, 0x1000),
	    dt_rd(dt_i2c_pins, 4), dt_rd(dt_i2c_pins, 0x1004),
	    dt_rd(dt_irq_pin, 0), dt_rd(dt_irq_pin, 4));
	printf("SWEET TOUCH: QUP hw=%#x io_mode=%#x state=%#x\n",
	    dt_rd(dt_qup, 0x30), dt_rd(dt_qup, 0x08), dt_rd(dt_qup, 0x04));
	dt_spmi_probe();
	delay(10000);

	if (!dt_i2c_read(0x55, b, 1)) { /* BOOT_STATUS */
		printf("SWEET TOUCH: no S6SY761 response\n");
		return;
	}
	printf("SWEET TOUCH: boot_status=%#x irq=%u\n", b[0], dt_irq_level());
	if (b[0] != 0x20) {
		printf("SWEET TOUCH: not in application mode (%#x)\n", b[0]);
		return;
	}
	if (dt_i2c_read(0x52, b, 3)) { /* DEVICE_ID */
		printf("SWEET TOUCH: id %02x %02x %02x\n", b[0], b[1], b[2]);
	}
	if (dt_i2c_read(0x23, b, 11)) { /* PANEL_INFO */
		unsigned maxx = ((unsigned)b[0] << 8) | b[1];
		unsigned maxy = ((unsigned)b[2] << 8) | b[3];
		printf("SWEET TOUCH: panel %ux%u tx=%u\n", maxx, maxy, b[8]);
	}
	if (dt_i2c_read(0x21, b, 1)) { /* FIRMWARE_INTEGRITY */
		printf("SWEET TOUCH: fw=%#x\n", b[0]);
	}
	{
		static const uint8_t func[3] = { 0x30, 0x01, 0x00 }; /* touch */
		static const uint8_t sense = 0x10;                  /* SENSE_ON */
		if (!dt_i2c_write(func, sizeof(func)) ||
		    !dt_i2c_write(&sense, 1)) {
			printf("SWEET TOUCH: enable sequence failed\n");
			return;
		}
	}
	if (kernel_thread_start(dt_touch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("SWEET TOUCH: thread start failed\n");
	}
}
#endif /* ARM64_BOARD_CONFIG_DREAMQLTE */