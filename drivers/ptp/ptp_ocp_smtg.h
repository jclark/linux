// SPDX-License-Identifier: GPL-2.0-only
/* Adapted from de25-nano-timing, kernel/driver/mctc_smtg.c. */
#ifdef CONFIG_ARM_ARCH_TIMER
/* Agilex 5 timestamp hub on an otherwise unused Ethernet MAC. */
#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/reset.h>
#include <linux/timekeeping.h>
#include <clocksource/arm_arch_timer.h>
#include <linux/slab.h>

struct ocp_pair {
	u64 tick;
	struct system_counterval_t system;
};

/* May sleep. Return both raw readings from a single validated trigger. */
struct ocp_capture {
	int (*read)(struct ocp_capture *op, struct ocp_platform *ocp, struct ocp_pair *pair);
};



/* Fabric samples the actual PHC seconds and nanoseconds, in that order. */
static int ocp_read_tick(struct ocp_platform *ocp, u64 *tick)
{
	struct timespec64 ts;
	int ret;

	guard(spinlock_irqsave)(&ocp->lock);
	ret = ocp_read(ocp, &ts, NULL);
	if (!ret)
		*tick = ((u64)ts.tv_sec << 32) | ts.tv_nsec;
	return ret;
}

/* XGMAC registers used for the SMTG hub (see dwxgmac2.h, stmmac_mdio.c). */
#define XGMAC_VERSION		0x110
#define XGMAC_VERSION_SNPSVER	GENMASK(7, 0)
#define XGMAC_CORE_2_20		0x22
#define XGMAC_MDIO_ADDR		0x200
#define XGMAC_MDIO_ADDR_PA	GENMASK(20, 16)
#define XGMAC_MDIO_ADDR_REG	GENMASK(4, 0)
#define XGMAC_MDIO_DATA		0x204
#define XGMAC_MDIO_DATA_BUSY	BIT(22)
#define XGMAC_MDIO_DATA_CR	GENMASK(21, 19)
#define XGMAC_MDIO_DATA_CMD	GENMASK(17, 16)
#define XGMAC_MDIO_CMD_READ	3
#define XGMAC_MDIO_DATA_DATA	GENMASK(15, 0)
#define XGMAC_MDIO_C22P		0x220
#define XGMAC_GPIO_STATUS	0x27c
#define XGMAC_GPIO_GPO0		BIT(16)

/* SMTG hub registers, 16 bits each, lowest register lowest bits. */
#define SMTG_PORT		0x15
#define SMTG_SYS_COUNTER	0x0c	/* HPS system counter, 0x0c-0x0f */
#define SMTG_FABRIC_COUNTER	0x10	/* fabric (OCP) counter, 0x10-0x13 */

struct ocp_hub {
	struct ocp_capture op;
	struct device *dev;
	void __iomem *base;
	u32 mdio_cr;
	struct mutex lock;	/* one trigger and its readout at a time */
};

/* SMTG hub */

static int ocp_hub_mdio_wait(struct ocp_hub *hub)
{
	u32 val;

	return readl_poll_timeout(hub->base + XGMAC_MDIO_DATA, val,
				  !(val & XGMAC_MDIO_DATA_BUSY), 5, 10000);
}

static int ocp_hub_mdio_read(struct ocp_hub *hub, unsigned int reg)
{
	int ret;

	ret = ocp_hub_mdio_wait(hub);
	if (ret)
		return ret;

	writel(FIELD_PREP(XGMAC_MDIO_ADDR_PA, SMTG_PORT) |
	       FIELD_PREP(XGMAC_MDIO_ADDR_REG, reg),
	       hub->base + XGMAC_MDIO_ADDR);
	writel(FIELD_PREP(XGMAC_MDIO_DATA_CR, hub->mdio_cr) |
	       FIELD_PREP(XGMAC_MDIO_DATA_CMD, XGMAC_MDIO_CMD_READ) |
	       XGMAC_MDIO_DATA_BUSY,
	       hub->base + XGMAC_MDIO_DATA);

	ret = ocp_hub_mdio_wait(hub);
	if (ret)
		return ret;

	return FIELD_GET(XGMAC_MDIO_DATA_DATA,
			 readl(hub->base + XGMAC_MDIO_DATA));
}

/* Read a 64-bit capture: four 16-bit registers, lowest bits first. */
static int ocp_hub_read64(struct ocp_hub *hub, unsigned int first, u64 *val)
{
	int i, ret;

	*val = 0;
	for (i = 0; i < 4; i++) {
		ret = ocp_hub_mdio_read(hub, first + i);
		if (ret < 0)
			return ret;
		*val |= (u64)ret << (16 * i);
	}

	return 0;
}

static void ocp_hub_gpo0(struct ocp_hub *hub, bool high)
{
	u32 val;

	val = readl(hub->base + XGMAC_GPIO_STATUS);
	if (high)
		val |= XGMAC_GPIO_GPO0;
	else
		val &= ~XGMAC_GPIO_GPO0;
	writel(val, hub->base + XGMAC_GPIO_STATUS);
	readl(hub->base + XGMAC_GPIO_STATUS);
}

/* Trigger the hub and read its captures. */
static int ocp_hub_capture(struct ocp_capture *op, struct ocp_platform *ocp,
			    struct ocp_pair *pair)
{
	struct ocp_hub *hub = container_of(op, struct ocp_hub, op);
	u64 sys0, sys1, sys_cap, ocp0, ocp1, ocp_cap;
	int ret;

	guard(mutex)(&hub->lock);

	ocp_hub_gpo0(hub, false);

	if (ocp_read_tick(ocp, &ocp0))
		return -EIO;
	sys0 = arch_timer_read_counter();

	/* The rising edge of GPO0 triggers the capture. */
	ocp_hub_gpo0(hub, true);
	udelay(1);

	sys1 = arch_timer_read_counter();
	if (ocp_read_tick(ocp, &ocp1)) {
		ocp_hub_gpo0(hub, false);
		return -EIO;
	}

	ret = ocp_hub_read64(hub, SMTG_SYS_COUNTER, &sys_cap);
	if (!ret)
		ret = ocp_hub_read64(hub, SMTG_FABRIC_COUNTER, &ocp_cap);

	ocp_hub_gpo0(hub, false);

	if (ret) {
		dev_err_ratelimited(hub->dev, "SMTG hub: MDIO read failed: %d\n",
				    ret);
		return ret;
	}

	/*
	 * Each capture must lie between readings of its own counter taken
	 * before and after the trigger; otherwise the hub did not capture on
	 * this trigger.
	 */
	if (sys_cap < sys0 || sys_cap > sys1 ||
	    ocp_cap < ocp0 || ocp_cap > ocp1) {
		dev_err_ratelimited(hub->dev,
				    "SMTG hub: capture outside its bracket: system counter %llu not in [%llu, %llu] or OCP %llu not in [%llu, %llu]\n",
				    sys_cap, sys0, sys1, ocp_cap, ocp0, ocp1);
		return -EIO;
	}

	pair->tick = ocp_cap;
	pair->system = (struct system_counterval_t) {
		.cycles = sys_cap,
		.cs_id = CSID_ARM_ARCH_COUNTER,
	};

	return 0;
}

static void ocp_hub_clk_put(void *data)
{
	struct clk *clk = data;

	clk_disable_unprepare(clk);
	clk_put(clk);
}

/* Take one of the MAC's clocks, so that clk_disable_unused leaves it on. */
static int ocp_hub_clk_get(struct device *dev, struct device_node *np,
			    const char *name)
{
	struct clk *clk;
	int ret;

	clk = of_clk_get_by_name(np, name);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "SMTG MAC %pOF: no %s clock\n", np, name);
	ret = clk_prepare_enable(clk);
	if (ret) {
		clk_put(clk);
		return dev_err_probe(dev, ret,
				     "SMTG MAC %pOF: %s clock enable failed\n",
				     np, name);
	}

	return devm_add_action_or_reset(dev, ocp_hub_clk_put, clk);
}

static void ocp_hub_reset_put(void *data)
{
	struct reset_control *rst = data;

	reset_control_assert(rst);
	reset_control_put(rst);
}

static int ocp_smtg_probe(struct device *dev, struct ocp_capture **op)
{
	struct device_node *np __free(device_node) =
		of_parse_phandle(dev->of_node, "jclark,smtg-mac", 0);
	struct reset_control *rst;
	struct ocp_hub *hub;
	struct resource res;
	u32 val;
	int ret;

	if (!np) {
		dev_info(dev, "no SMTG MAC: no cross timestamps\n");
		return 0;
	}

	/* An enabled MAC belongs to its own driver. */
	if (of_device_is_available(np))
		return dev_err_probe(dev, -EBUSY,
				     "SMTG MAC %pOF is enabled\n", np);

	hub = devm_kzalloc(dev, sizeof(*hub), GFP_KERNEL);
	if (!hub)
		return -ENOMEM;
	ret = devm_mutex_init(dev, &hub->lock);
	if (ret)
		return ret;

	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return dev_err_probe(dev, ret, "SMTG MAC %pOF: no registers\n",
				     np);
	hub->base = devm_ioremap_resource(dev, &res);
	if (IS_ERR(hub->base))
		return PTR_ERR(hub->base);

	val = 0;
	of_property_read_u32(np, "snps,clk-csr", &val);
	if (val > FIELD_MAX(XGMAC_MDIO_DATA_CR))
		return dev_err_probe(dev, -EINVAL,
				     "SMTG MAC %pOF: snps,clk-csr %u\n",
				     np, val);
	hub->mdio_cr = val;

	/* The clocks first, then out of reset. */
	ret = ocp_hub_clk_get(dev, np, "stmmaceth");
	if (ret)
		return ret;
	ret = ocp_hub_clk_get(dev, np, "ptp_ref");
	if (ret)
		return ret;

	rst = of_reset_control_array_get_exclusive(np);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst),
				     "SMTG MAC %pOF: no resets\n", np);
	/* The boot loader may have left the MAC running. */
	ret = reset_control_assert(rst);
	if (ret) {
		reset_control_put(rst);
		return dev_err_probe(dev, ret,
				     "SMTG MAC %pOF: reset assertion failed\n", np);
	}
	ret = reset_control_deassert(rst);
	if (ret) {
		reset_control_put(rst);
		return dev_err_probe(dev, ret,
				     "SMTG MAC %pOF: reset release failed\n",
				     np);
	}
	ret = devm_add_action_or_reset(dev, ocp_hub_reset_put, rst);
	if (ret)
		return ret;
	fsleep(10000);

	/* Ports above 3 can be clause 22 ports from core 2.20 on. */
	val = readl(hub->base + XGMAC_VERSION);
	if (FIELD_GET(XGMAC_VERSION_SNPSVER, val) < XGMAC_CORE_2_20)
		return dev_err_probe(dev, -ENODEV,
				     "SMTG MAC %pOF: XGMAC version %#x\n",
				     np, val);
	val = readl(hub->base + XGMAC_MDIO_C22P);
	writel(val | BIT(SMTG_PORT), hub->base + XGMAC_MDIO_C22P);
	readl(hub->base + XGMAC_MDIO_C22P);

	hub->dev = dev;
	hub->op.read = ocp_hub_capture;
	*op = &hub->op;
	dev_info(dev, "SMTG hub of %pOF: cross timestamps\n", np);

	return 0;
}

static int ocp_xtstamp_get_time(ktime_t *device, struct system_counterval_t *system,
				void *ctx)
{
	struct ocp_pair *pair = ctx;

	*device = ktime_set(upper_32_bits(pair->tick), lower_32_bits(pair->tick));
	*system = pair->system;
	return 0;
}

static int ocp_getcrosststamp(struct ptp_clock_info *info,
			      struct system_device_crosststamp *cts)
{
	struct ocp_platform *ocp = container_of(info, struct ocp_platform, info);
	struct system_time_snapshot snap;
	struct ocp_pair pair;
	int ret;

	ktime_get_snapshot_id(cts->clock_id, &snap);
	ret = ocp->capture->read(ocp->capture, ocp, &pair);
	if (ret)
		return ret;
	if (lower_32_bits(pair.tick) >= NSEC_PER_SEC)
		return -EIO;
	return get_device_system_crosststamp(ocp_xtstamp_get_time, &pair, &snap, cts);
}

static int ocp_init_capture(struct device *dev, struct ocp_platform *ocp)
{
	int ret = ocp_smtg_probe(dev, &ocp->capture);

	if (!ret && ocp->capture)
		ocp->info.getcrosststamp = ocp_getcrosststamp;
	return ret;
}
#else
static int ocp_init_capture(struct device *dev, struct ocp_platform *ocp)
{
	return 0;
}
#endif
