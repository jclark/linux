// SPDX-License-Identifier: GPL-2.0-only
/* Copyright Altera Corporation (C) 2014. All rights reserved.
 *
 * Adopted from dwmac-sti.c
 */

#include <linux/mfd/altera-sysmgr.h>
#include <linux/clocksource_ids.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/regmap.h>
#include <linux/mdio/mdio-regmap.h>
#include <linux/pcs-lynx.h>
#include <linux/reset.h>
#include <linux/stmmac.h>

#include "dwxgmac2.h"
#include "stmmac.h"
#include "stmmac_platform.h"
#include "stmmac_ptp.h"

#define SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII 0x0
#define SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RGMII 0x1
#define SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RMII 0x2
#define SYSMGR_EMACGRP_CTRL_PHYSEL_WIDTH 2
#define SYSMGR_EMACGRP_CTRL_PHYSEL_MASK 0x00000003
#define SYSMGR_EMACGRP_CTRL_PTP_REF_CLK_MASK 0x00000010
#define SYSMGR_GEN10_EMACGRP_CTRL_PTP_REF_SEL_MASK 0x00000100
#define SYSMGR_GEN10_EMAC_GLOBAL_REG	0x00000040
#define SYSMGR_GEN10_EMAC_GLOBAL_PTP_CLK_SEL	0x00000001
#define SYSMGR_AGILEX5_TSN_PPSTRIG_SEL BIT(4)

#define SYSMGR_FPGAGRP_MODULE_REG  0x00000028
#define SYSMGR_FPGAGRP_MODULE_EMAC 0x00000004
#define SYSMGR_FPGAINTF_EMAC_REG	0x00000070
#define SYSMGR_FPGAINTF_EMAC_BIT	0x1

#define EMAC_SPLITTER_CTRL_REG			0x0
#define EMAC_SPLITTER_CTRL_SPEED_MASK		0x3
#define EMAC_SPLITTER_CTRL_SPEED_10		0x2
#define EMAC_SPLITTER_CTRL_SPEED_100		0x3
#define EMAC_SPLITTER_CTRL_SPEED_1000		0x0

#define SGMII_ADAPTER_CTRL_REG		0x00
#define SGMII_ADAPTER_ENABLE		0x0000
#define SGMII_ADAPTER_DISABLE		0x0001

#define SMTG_MDIO_ADDR		0x15
#define SMTG_TSC_WORD0		0xC
#define SMTG_TSC_WORD1		0xD
#define SMTG_TSC_WORD2		0xE
#define SMTG_TSC_WORD3		0xF
#define SMTG_TSC_SHIFT		16

struct socfpga_dwmac;
struct socfpga_dwmac_ops {
	int (*set_phy_mode)(struct socfpga_dwmac *dwmac_priv,
			    struct device *dev);
	void (*setup_plat_dat)(struct socfpga_dwmac *dwmac_priv);
	/* The control register has the ppstrig_sel bit */
	bool has_ppstrig_sel;
};

struct socfpga_dwmac {
	u32	reg_offset;
	u32	reg_shift;
	struct plat_stmmacenet_data *plat_dat;
	struct regmap *sys_mgr_base_addr;
	struct reset_control *stmmac_rst;
	struct reset_control *stmmac_ocp_rst;
	void __iomem *splitter_base;
	void __iomem *tse_pcs_base;
	void __iomem *sgmii_adapter_base;
	bool f2h_ptp_ref_clk;
	bool f2h_ptp_aux_trig;
	const struct socfpga_dwmac_ops *ops;
};

static phy_interface_t socfpga_get_plat_phymode(struct socfpga_dwmac *dwmac)
{
	return dwmac->plat_dat->phy_interface;
}

static void socfpga_sgmii_config(struct socfpga_dwmac *dwmac, bool enable)
{
	u16 val = enable ? SGMII_ADAPTER_ENABLE : SGMII_ADAPTER_DISABLE;

	writew(val, dwmac->sgmii_adapter_base + SGMII_ADAPTER_CTRL_REG);
}

static void socfpga_dwmac_fix_mac_speed(void *bsp_priv,
					phy_interface_t interface, int speed,
					unsigned int mode)
{
	struct socfpga_dwmac *dwmac = (struct socfpga_dwmac *)bsp_priv;
	void __iomem *sgmii_adapter_base = dwmac->sgmii_adapter_base;
	phy_interface_t phymode = socfpga_get_plat_phymode(dwmac);
	void __iomem *splitter_base = dwmac->splitter_base;
	u32 val;

	if (sgmii_adapter_base)
		socfpga_sgmii_config(dwmac, false);

	if (splitter_base) {
		val = readl(splitter_base + EMAC_SPLITTER_CTRL_REG);
		val &= ~EMAC_SPLITTER_CTRL_SPEED_MASK;

		switch (speed) {
		case 1000:
			val |= EMAC_SPLITTER_CTRL_SPEED_1000;
			break;
		case 100:
			val |= EMAC_SPLITTER_CTRL_SPEED_100;
			break;
		case 10:
			val |= EMAC_SPLITTER_CTRL_SPEED_10;
			break;
		default:
			return;
		}
		writel(val, splitter_base + EMAC_SPLITTER_CTRL_REG);
	}

	if ((phymode == PHY_INTERFACE_MODE_SGMII ||
	     phymode == PHY_INTERFACE_MODE_1000BASEX) && sgmii_adapter_base)
		socfpga_sgmii_config(dwmac, true);
}

static int socfpga_dwmac_parse_data(struct socfpga_dwmac *dwmac, struct device *dev)
{
	struct device_node *np = dev->of_node;
	struct regmap *sys_mgr_base_addr;
	u32 reg_offset, reg_shift;
	int ret, index;
	struct device_node *np_splitter = NULL;
	struct device_node *np_sgmii_adapter = NULL;
	struct resource res_splitter;
	struct resource res_tse_pcs;
	struct resource res_sgmii_adapter;

	sys_mgr_base_addr =
		altr_sysmgr_regmap_lookup_by_phandle(np, "altr,sysmgr-syscon");
	if (IS_ERR(sys_mgr_base_addr)) {
		dev_info(dev, "No sysmgr-syscon node found\n");
		return PTR_ERR(sys_mgr_base_addr);
	}

	ret = of_property_read_u32_index(np, "altr,sysmgr-syscon", 1, &reg_offset);
	if (ret) {
		dev_info(dev, "Could not read reg_offset from sysmgr-syscon!\n");
		return -EINVAL;
	}

	ret = of_property_read_u32_index(np, "altr,sysmgr-syscon", 2, &reg_shift);
	if (ret) {
		dev_info(dev, "Could not read reg_shift from sysmgr-syscon!\n");
		return -EINVAL;
	}

	dwmac->f2h_ptp_ref_clk = of_property_read_bool(np, "altr,f2h_ptp_ref_clk");
	dwmac->f2h_ptp_aux_trig =
		of_property_read_bool(np, "altr,f2h-ptp-aux-trig");

	np_splitter = of_parse_phandle(np, "altr,emac-splitter", 0);
	if (np_splitter) {
		ret = of_address_to_resource(np_splitter, 0, &res_splitter);
		of_node_put(np_splitter);
		if (ret) {
			dev_info(dev, "Missing emac splitter address\n");
			return -EINVAL;
		}

		dwmac->splitter_base = devm_ioremap_resource(dev, &res_splitter);
		if (IS_ERR(dwmac->splitter_base)) {
			dev_info(dev, "Failed to mapping emac splitter\n");
			return PTR_ERR(dwmac->splitter_base);
		}
	}

	np_sgmii_adapter = of_parse_phandle(np,
					    "altr,gmii-to-sgmii-converter", 0);
	if (np_sgmii_adapter) {
		index = of_property_match_string(np_sgmii_adapter, "reg-names",
						 "hps_emac_interface_splitter_avalon_slave");

		if (index >= 0) {
			if (of_address_to_resource(np_sgmii_adapter, index,
						   &res_splitter)) {
				dev_err(dev,
					"%s: ERROR: missing emac splitter address\n",
					__func__);
				ret = -EINVAL;
				goto err_node_put;
			}

			dwmac->splitter_base =
			    devm_ioremap_resource(dev, &res_splitter);

			if (IS_ERR(dwmac->splitter_base)) {
				ret = PTR_ERR(dwmac->splitter_base);
				goto err_node_put;
			}
		}

		index = of_property_match_string(np_sgmii_adapter, "reg-names",
						 "gmii_to_sgmii_adapter_avalon_slave");

		if (index >= 0) {
			if (of_address_to_resource(np_sgmii_adapter, index,
						   &res_sgmii_adapter)) {
				dev_err(dev,
					"%s: ERROR: failed mapping adapter\n",
					__func__);
				ret = -EINVAL;
				goto err_node_put;
			}

			dwmac->sgmii_adapter_base =
			    devm_ioremap_resource(dev, &res_sgmii_adapter);

			if (IS_ERR(dwmac->sgmii_adapter_base)) {
				ret = PTR_ERR(dwmac->sgmii_adapter_base);
				goto err_node_put;
			}
		}

		index = of_property_match_string(np_sgmii_adapter, "reg-names",
						 "eth_tse_control_port");

		if (index >= 0) {
			if (of_address_to_resource(np_sgmii_adapter, index,
						   &res_tse_pcs)) {
				dev_err(dev,
					"%s: ERROR: failed mapping tse control port\n",
					__func__);
				ret = -EINVAL;
				goto err_node_put;
			}

			dwmac->tse_pcs_base =
			    devm_ioremap_resource(dev, &res_tse_pcs);

			if (IS_ERR(dwmac->tse_pcs_base)) {
				ret = PTR_ERR(dwmac->tse_pcs_base);
				goto err_node_put;
			}
		}
	}
	dwmac->reg_offset = reg_offset;
	dwmac->reg_shift = reg_shift;
	dwmac->sys_mgr_base_addr = sys_mgr_base_addr;
	of_node_put(np_sgmii_adapter);

	return 0;

err_node_put:
	of_node_put(np_sgmii_adapter);
	return ret;
}

static int socfpga_set_phy_mode_common(int phymode, u32 *val)
{
	switch (phymode) {
	case PHY_INTERFACE_MODE_RGMII:
	case PHY_INTERFACE_MODE_RGMII_ID:
	case PHY_INTERFACE_MODE_RGMII_RXID:
	case PHY_INTERFACE_MODE_RGMII_TXID:
		*val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RGMII;
		break;
	case PHY_INTERFACE_MODE_MII:
	case PHY_INTERFACE_MODE_GMII:
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_1000BASEX:
		*val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII;
		break;
	case PHY_INTERFACE_MODE_RMII:
		*val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RMII;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static void get_smtgtime(struct mii_bus *mii, int smtg_addr, u64 *smtg_time)
{
	u64 ns;

	ns = mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD3);
	ns <<= SMTG_TSC_SHIFT;
	ns |= mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD2);
	ns <<= SMTG_TSC_SHIFT;
	ns |= mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD1);
	ns <<= SMTG_TSC_SHIFT;
	ns |= mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD0);

	*smtg_time = ns;
}

/* EXPERIMENT counters, /sys/module/dwmac_altr_socfpga/parameters/xts_dbg:
 * [0] calls, [1] with an external channel on, [2] timeouts, [3] snapshot
 * outside the PHC times read before and after the trigger.
 */
static unsigned int xts_dbg[4];
static int xts_dbg_n = ARRAY_SIZE(xts_dbg);
module_param_array(xts_dbg, uint, &xts_dbg_n, 0444);

/* EXPERIMENT self-test: write 1 to
 * /sys/module/dwmac_altr_socfpga/parameters/xts_selftest, with external
 * timestamp channel 1 on and a PPS on its input, then make one
 * PTP_SYS_OFFSET_PRECISE call (testptp -X). Instead of a cross-timestamp, it
 * keeps every other reader off the auxiliary snapshot FIFO, fires the internal
 * trigger 12 times 100 ms apart (so a PPS edge lands among them), then reads
 * the FIFO out entry by entry and logs each entry's status (ATSNS, ATSSTN) and
 * time, and the PHC time just before each trigger. The call then fails with
 * -EAGAIN. Per-entry trigger identification shows as one entry with ATSSTN 0x2
 * at the PPS time, in time order among entries with 0x1.
 */
static int xts_selftest;
module_param(xts_selftest, int, 0644);

#define XTS_SELFTEST_TRIGGERS	12

static int smtg_selftest(struct stmmac_priv *priv, u32 int_bit)
{
	u64 trig_time[XTS_SELFTEST_TRIGGERS], ts;
	struct mac_device_info *hw = priv->hw;
	void __iomem *ptpaddr = priv->ptpaddr;
	void __iomem *ioaddr = hw->pcsr;
	u32 status, gpio_value, acr_value;
	unsigned long flags;
	int i, ret;

	if (!(priv->plat->flags & STMMAC_FLAG_EXT_SNAPSHOT_EN)) {
		pr_info("xts selftest: needs an external channel on\n");
		return -EINVAL;
	}

	stmmac_mac_irq_modify(priv, XGMAC_TSIE, 0);
	spin_lock_irqsave(&hw->ts_status_lock, flags);
	hw->aux_hold = true;
	spin_unlock_irqrestore(&hw->ts_status_lock, flags);

	acr_value = readl(ptpaddr + PTP_ACR) | int_bit | PTP_ACR_ATSFC;
	writel(acr_value, ptpaddr + PTP_ACR);
	ret = readl_poll_timeout(ptpaddr + PTP_ACR, acr_value,
				 !(acr_value & PTP_ACR_ATSFC), 10, 10000);
	if (ret)
		goto out;
	pr_info("xts selftest: PTP_ACR 0x%08x\n", readl(ptpaddr + PTP_ACR));

	for (i = 0; i < XTS_SELFTEST_TRIGGERS; i++) {
		read_lock_irqsave(&priv->ptp_lock, flags);
		stmmac_get_systime(priv, ptpaddr, &trig_time[i], NULL);
		read_unlock_irqrestore(&priv->ptp_lock, flags);
		gpio_value = readl(ioaddr + XGMAC_GPIO_STATUS);
		writel(gpio_value & ~XGMAC_GPIO_GPO0, ioaddr + XGMAC_GPIO_STATUS);
		writel(gpio_value | XGMAC_GPIO_GPO0, ioaddr + XGMAC_GPIO_STATUS);
		msleep(100);
	}

	for (i = 0; i < XTS_SELFTEST_TRIGGERS; i++)
		pr_info("xts selftest: trigger %d at %llu\n", i, trig_time[i]);

	for (i = 0; i < 20; i++) {
		status = readl(ioaddr + XGMAC_TIMESTAMP_STATUS);
		if (!FIELD_GET(XGMAC_TIMESTAMP_ATSNS_MASK, status))
			break;
		read_lock_irqsave(&priv->ptp_lock, flags);
		stmmac_get_ptptime(priv, ptpaddr, &ts);
		read_unlock_irqrestore(&priv->ptp_lock, flags);
		pr_info("xts selftest: entry %d status 0x%08x ATSNS %lu ATSSTN 0x%lx ATSSTM %d ts %llu\n",
			i, status, FIELD_GET(XGMAC_TIMESTAMP_ATSNS_MASK, status),
			FIELD_GET(XGMAC_TIMESTAMP_ATSSTN_MASK, status),
			!!(status & XGMAC_TIMESTAMP_ATSSTM), ts);
	}
	status = readl(ioaddr + XGMAC_TIMESTAMP_STATUS);
	pr_info("xts selftest: done, %d entries, status after 0x%08x\n", i,
		status);
	ret = -EAGAIN;
out:
	spin_lock_irqsave(&hw->ts_status_lock, flags);
	hw->aux_hold = false;
	spin_unlock_irqrestore(&hw->ts_status_lock, flags);
	stmmac_mac_irq_modify(priv, 0, XGMAC_TSIE);
	return ret;
}

static int smtg_crosststamp(ktime_t *device, struct system_counterval_t *system,
			    void *ctx)
{
	struct stmmac_priv *priv = (struct stmmac_priv *)ctx;
	void __iomem *ptpaddr = priv->ptpaddr;
	void __iomem *ioaddr = priv->hw->pcsr;
	u32 gpio_value, acr_value, int_bit;
	u64 smtg_time = 0, ptp_time = 0;
	u64 before, after;
	unsigned long flags;
	bool ext, done;
	int ret;

	switch (priv->plat->int_snapshot_num) {
	case AUX_SNAPSHOT0:
		int_bit = PTP_ACR_ATSEN0;
		break;
	case AUX_SNAPSHOT1:
		int_bit = PTP_ACR_ATSEN1;
		break;
	case AUX_SNAPSHOT2:
		int_bit = PTP_ACR_ATSEN2;
		break;
	case AUX_SNAPSHOT3:
		int_bit = PTP_ACR_ATSEN3;
		break;
	default:
		return -EINVAL;
	}

	/* Hold the lock until the system counter has been read, so that no
	 * other trigger replaces the hub's capture, and an external channel
	 * is not switched in the middle.
	 */
	mutex_lock(&priv->aux_ts_lock);
	if (xts_selftest) {
		xts_selftest = 0;
		ret = smtg_selftest(priv, int_bit);
		goto out;
	}
	xts_dbg[0]++;

	/* EXPERIMENT: with an external timestamp channel on, add the internal
	 * trigger to it, and let the snapshot reader sort the entries by
	 * trigger. Without, as before: only the internal trigger, FIFO cleared.
	 */
	ext = priv->plat->flags & STMMAC_FLAG_EXT_SNAPSHOT_EN;
	acr_value = readl(ptpaddr + PTP_ACR);
	if (ext) {
		xts_dbg[1]++;
		acr_value |= int_bit;
		writel(acr_value, ptpaddr + PTP_ACR);
	} else {
		acr_value &= ~PTP_ACR_MASK;
		acr_value |= int_bit | PTP_ACR_ATSFC;
		writel(acr_value, ptpaddr + PTP_ACR);
		ret = readl_poll_timeout(ptpaddr + PTP_ACR, acr_value,
					 !(acr_value & PTP_ACR_ATSFC), 10, 10000);
		if (ret)
			goto out;
	}

	dwxgmac2_aux_int_snapshot(priv, true, false, NULL);

	read_lock_irqsave(&priv->ptp_lock, flags);
	stmmac_get_systime(priv, ptpaddr, &before, NULL);
	read_unlock_irqrestore(&priv->ptp_lock, flags);

	/* Trigger Internal snapshot signal. Create a rising edge by just toggle
	 * the GPO0 to low and back to high.
	 */
	gpio_value = readl(ioaddr + XGMAC_GPIO_STATUS);
	gpio_value &= ~XGMAC_GPIO_GPO0;
	writel(gpio_value, ioaddr + XGMAC_GPIO_STATUS);
	gpio_value |= XGMAC_GPIO_GPO0;
	writel(gpio_value, ioaddr + XGMAC_GPIO_STATUS);

	ret = read_poll_timeout(dwxgmac2_aux_int_snapshot, done, done, 100,
				10000, false, priv, false, false, &ptp_time);
	if (ret) {
		dwxgmac2_aux_int_snapshot(priv, false, true, &ptp_time);
		xts_dbg[2]++;
		netdev_err(priv->dev, "%s: Wait for time sync operation timeout\n",
			   __func__);
		goto out;
	}

	read_lock_irqsave(&priv->ptp_lock, flags);
	stmmac_get_systime(priv, ptpaddr, &after, NULL);
	read_unlock_irqrestore(&priv->ptp_lock, flags);
	if (ptp_time < before || ptp_time > after) {
		xts_dbg[3]++;
		pr_info_ratelimited("xts: snapshot %llu outside %llu..%llu\n",
				    ptp_time, before, after);
	}

	*device = ns_to_ktime(ptp_time);
	*system = (struct system_counterval_t) {
		.cycles = 0,
		.cs_id = CSID_ARM_ARCH_COUNTER,
		.use_nsecs = false,
	};
	get_smtgtime(priv->mii, SMTG_MDIO_ADDR, &smtg_time);
	system->cycles = smtg_time;
	ret = 0;
out:
	mutex_unlock(&priv->aux_ts_lock);
	return ret;
}

static int socfpga_gen5_set_phy_mode(struct socfpga_dwmac *dwmac,
				     struct device *dev)
{
	struct regmap *sys_mgr_base_addr = dwmac->sys_mgr_base_addr;
	phy_interface_t phymode = socfpga_get_plat_phymode(dwmac);
	u32 reg_offset = dwmac->reg_offset;
	u32 reg_shift = dwmac->reg_shift;
	u32 ctrl, val, module;

	if (socfpga_set_phy_mode_common(phymode, &val)) {
		dev_err(dev, "bad phy mode %d\n", phymode);
		return -EINVAL;
	}

	/* Overwrite val to GMII if splitter core is enabled. The phymode here
	 * is the actual phy mode on phy hardware, but phy interface from
	 * EMAC core is GMII.
	 */
	if (dwmac->splitter_base)
		val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII;

	/* Assert reset to the enet controller before changing the phy mode */
	reset_control_assert(dwmac->stmmac_ocp_rst);
	reset_control_assert(dwmac->stmmac_rst);

	regmap_read(sys_mgr_base_addr, reg_offset, &ctrl);
	ctrl &= ~(SYSMGR_EMACGRP_CTRL_PHYSEL_MASK << reg_shift);
	ctrl |= val << reg_shift;

	if (dwmac->f2h_ptp_ref_clk ||
	    phymode == PHY_INTERFACE_MODE_MII ||
	    phymode == PHY_INTERFACE_MODE_GMII ||
	    phymode == PHY_INTERFACE_MODE_SGMII) {
		regmap_read(sys_mgr_base_addr, SYSMGR_FPGAGRP_MODULE_REG,
			    &module);
		module |= (SYSMGR_FPGAGRP_MODULE_EMAC << (reg_shift / 2));
		regmap_write(sys_mgr_base_addr, SYSMGR_FPGAGRP_MODULE_REG,
			     module);
	}

	if (dwmac->f2h_ptp_ref_clk)
		ctrl |= SYSMGR_EMACGRP_CTRL_PTP_REF_CLK_MASK << (reg_shift / 2);
	else
		ctrl &= ~(SYSMGR_EMACGRP_CTRL_PTP_REF_CLK_MASK <<
			  (reg_shift / 2));

	regmap_write(sys_mgr_base_addr, reg_offset, ctrl);

	/* Deassert reset for the phy configuration to be sampled by
	 * the enet controller, and operation to start in requested mode
	 */
	reset_control_deassert(dwmac->stmmac_ocp_rst);
	reset_control_deassert(dwmac->stmmac_rst);
	if (phymode == PHY_INTERFACE_MODE_SGMII)
		socfpga_sgmii_config(dwmac, true);

	return 0;
}

/* On Arria 10 and later the source of the PTP reference clock is selected by
 * a single bit, ptp_clk_sel in the System Manager's emac_global register,
 * shared by all three EMACs. It is meant to be set before the EMACs leave
 * reset. This EMAC is in reset here, but another one may already be running,
 * and setting the bit switches that one's clock too; so the property belongs
 * on every enabled EMAC, or the boot firmware sets the bit. Never clear it:
 * the boot firmware or another EMAC with the property may have set it.
 * Without the property, only warn if it is set.
 *
 * The boot firmware may refuse access to the register (on SoCs where the
 * System Manager is reached through the secure monitor). Then the EMAC still
 * works, with its PTP clock from the Clock Manager, so only report it.
 */
static void socfpga_gen10_set_ptp_clk_sel(struct socfpga_dwmac *dwmac,
					  struct device *dev)
{
	struct regmap *sys_mgr_base_addr = dwmac->sys_mgr_base_addr;
	u32 global;
	int ret;

	ret = regmap_read(sys_mgr_base_addr, SYSMGR_GEN10_EMAC_GLOBAL_REG,
			  &global);
	if (ret) {
		if (dwmac->f2h_ptp_ref_clk)
			dev_err(dev, "cannot read the PTP clock select (%d), so cannot select the FPGA clock\n",
				ret);
		return;
	}

	if (!dwmac->f2h_ptp_ref_clk) {
		if (global & SYSMGR_GEN10_EMAC_GLOBAL_PTP_CLK_SEL)
			dev_warn(dev, "PTP reference clock is from the FPGA, but altr,f2h_ptp_ref_clk is not set\n");
		return;
	}

	if (global & SYSMGR_GEN10_EMAC_GLOBAL_PTP_CLK_SEL)
		return;

	ret = regmap_write(sys_mgr_base_addr, SYSMGR_GEN10_EMAC_GLOBAL_REG,
			   global | SYSMGR_GEN10_EMAC_GLOBAL_PTP_CLK_SEL);
	if (ret)
		dev_err(dev, "cannot set the PTP clock select (%d), so cannot select the FPGA clock\n",
			ret);
	else
		dev_info(dev, "PTP reference clock of all EMACs now from the FPGA\n");
}

static int socfpga_gen10_set_phy_mode(struct socfpga_dwmac *dwmac,
				      struct device *dev)
{
	struct regmap *sys_mgr_base_addr = dwmac->sys_mgr_base_addr;
	phy_interface_t phymode = socfpga_get_plat_phymode(dwmac);
	u32 reg_offset = dwmac->reg_offset;
	u32 reg_shift = dwmac->reg_shift;
	u32 ctrl, val, module;

	if (socfpga_set_phy_mode_common(phymode, &val))
		return -EINVAL;

	/* Overwrite val to GMII if splitter core is enabled. The phymode here
	 * is the actual phy mode on phy hardware, but phy interface from
	 * EMAC core is GMII.
	 */
	if (dwmac->splitter_base)
		val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII;

	/* Assert reset to the enet controller before changing the phy mode */
	reset_control_assert(dwmac->stmmac_ocp_rst);
	reset_control_assert(dwmac->stmmac_rst);

	socfpga_gen10_set_ptp_clk_sel(dwmac, dev);

	regmap_read(sys_mgr_base_addr, reg_offset, &ctrl);
	ctrl &= ~(SYSMGR_EMACGRP_CTRL_PHYSEL_MASK);
	ctrl |= val;

	if (phymode == PHY_INTERFACE_MODE_MII ||
	    phymode == PHY_INTERFACE_MODE_GMII ||
	    phymode == PHY_INTERFACE_MODE_SGMII)
		ctrl |= SYSMGR_GEN10_EMACGRP_CTRL_PTP_REF_SEL_MASK;
	else
		ctrl &= ~SYSMGR_GEN10_EMACGRP_CTRL_PTP_REF_SEL_MASK;

	if (dwmac->f2h_ptp_ref_clk ||
	    phymode == PHY_INTERFACE_MODE_MII ||
	    phymode == PHY_INTERFACE_MODE_GMII ||
	    phymode == PHY_INTERFACE_MODE_SGMII) {
		regmap_read(sys_mgr_base_addr, SYSMGR_FPGAINTF_EMAC_REG,
			    &module);
		module |= (SYSMGR_FPGAINTF_EMAC_BIT << reg_shift);
		regmap_write(sys_mgr_base_addr, SYSMGR_FPGAINTF_EMAC_REG,
			     module);
	}

	/* Take the trigger of auxiliary snapshot 1 from the FPGA fabric, or
	 * from the HPS I/O pin multiplexer
	 */
	if (dwmac->ops->has_ppstrig_sel) {
		if (dwmac->f2h_ptp_aux_trig)
			ctrl |= SYSMGR_AGILEX5_TSN_PPSTRIG_SEL;
		else
			ctrl &= ~SYSMGR_AGILEX5_TSN_PPSTRIG_SEL;
	}

	regmap_write(sys_mgr_base_addr, reg_offset, ctrl);

	/* Deassert reset for the phy configuration to be sampled by
	 * the enet controller, and operation to start in requested mode
	 */
	reset_control_deassert(dwmac->stmmac_ocp_rst);
	reset_control_deassert(dwmac->stmmac_rst);
	if (phymode == PHY_INTERFACE_MODE_SGMII)
		socfpga_sgmii_config(dwmac, true);
	return 0;
}

static int socfpga_dwmac_pcs_init(struct stmmac_priv *priv)
{
	struct socfpga_dwmac *dwmac = priv->plat->bsp_priv;
	struct regmap_config pcs_regmap_cfg = {
		.reg_bits = 16,
		.val_bits = 16,
		.reg_shift = REGMAP_UPSHIFT(1),
	};
	struct mdio_regmap_config mrc;
	struct regmap *pcs_regmap;
	struct phylink_pcs *pcs;
	struct mii_bus *pcs_bus;

	if (!dwmac->tse_pcs_base)
		return 0;

	pcs_regmap = devm_regmap_init_mmio(priv->device, dwmac->tse_pcs_base,
					   &pcs_regmap_cfg);
	if (IS_ERR(pcs_regmap))
		return PTR_ERR(pcs_regmap);

	memset(&mrc, 0, sizeof(mrc));
	mrc.regmap = pcs_regmap;
	mrc.parent = priv->device;
	mrc.valid_addr = 0x0;
	mrc.autoscan = false;

	/* Can't use ndev->name here because it will not have been initialised,
	 * and in any case, the user can rename network interfaces at runtime.
	 */
	snprintf(mrc.name, MII_BUS_ID_SIZE, "%s-pcs-mii",
		 dev_name(priv->device));
	pcs_bus = devm_mdio_regmap_register(priv->device, &mrc);
	if (IS_ERR(pcs_bus))
		return PTR_ERR(pcs_bus);

	pcs = lynx_pcs_create_mdiodev(pcs_bus, 0);
	if (IS_ERR(pcs))
		return PTR_ERR(pcs);

	priv->hw->phylink_pcs = pcs;
	return 0;
}

static void socfpga_dwmac_pcs_exit(struct stmmac_priv *priv)
{
	if (!priv->hw->phylink_pcs)
		return;

	lynx_pcs_destroy(priv->hw->phylink_pcs);
	priv->hw->phylink_pcs = NULL;
}

static struct phylink_pcs *socfpga_dwmac_select_pcs(struct stmmac_priv *priv,
						    phy_interface_t interface)
{
	return priv->hw->phylink_pcs;
}

static int socfpga_dwmac_init(struct device *dev, void *bsp_priv)
{
	struct socfpga_dwmac *dwmac = bsp_priv;

	return dwmac->ops->set_phy_mode(dwmac, dev);
}

static void socfpga_gen5_setup_plat_dat(struct socfpga_dwmac *dwmac)
{
	struct plat_stmmacenet_data *plat_dat = dwmac->plat_dat;

	plat_dat->core_type = DWMAC_CORE_GMAC;

	/* Rx watchdog timer in dwmac is buggy in this hw */
	plat_dat->riwt_off = true;
}

static void socfpga_agilex5_setup_plat_dat(struct socfpga_dwmac *dwmac)
{
	struct plat_stmmacenet_data *plat_dat = dwmac->plat_dat;

	plat_dat->core_type = DWMAC_CORE_XGMAC;

	/* Enable TSO */
	plat_dat->flags |= STMMAC_FLAG_TSO_EN;

	/* Disable split header */
	plat_dat->flags |= STMMAC_FLAG_SPH_DISABLE;

	/* Enable TBS */
	switch (plat_dat->tx_queues_to_use) {
	case 8:
		plat_dat->tx_queues_cfg[7].tbs_en = true;
		fallthrough;
	case 7:
		plat_dat->tx_queues_cfg[6].tbs_en = true;
		break;
	default:
		/* Tx Queues 0 - 5 doesn't support TBS on Agilex5 */
		break;
	}

	/* Hw supported cross-timestamp */
	plat_dat->int_snapshot_num = AUX_SNAPSHOT0;
	plat_dat->crosststamp = smtg_crosststamp;
}

static int socfpga_dwmac_probe(struct platform_device *pdev)
{
	struct plat_stmmacenet_data *plat_dat;
	struct stmmac_resources stmmac_res;
	struct device		*dev = &pdev->dev;
	int			ret;
	struct socfpga_dwmac	*dwmac;
	const struct socfpga_dwmac_ops *ops;

	ops = device_get_match_data(&pdev->dev);
	if (!ops) {
		dev_err(&pdev->dev, "no of match data provided\n");
		return -EINVAL;
	}

	ret = stmmac_get_platform_resources(pdev, &stmmac_res);
	if (ret)
		return ret;

	plat_dat = devm_stmmac_probe_config_dt(pdev, stmmac_res.mac);
	if (IS_ERR(plat_dat))
		return PTR_ERR(plat_dat);

	dwmac = devm_kzalloc_obj(dev, *dwmac);
	if (!dwmac)
		return -ENOMEM;

	dwmac->stmmac_ocp_rst = devm_reset_control_get_optional(dev, "stmmaceth-ocp");
	if (IS_ERR(dwmac->stmmac_ocp_rst)) {
		ret = PTR_ERR(dwmac->stmmac_ocp_rst);
		dev_err(dev, "error getting reset control of ocp %d\n", ret);
		return ret;
	}

	reset_control_deassert(dwmac->stmmac_ocp_rst);

	ret = socfpga_dwmac_parse_data(dwmac, dev);
	if (ret) {
		dev_err(dev, "Unable to parse OF data\n");
		return ret;
	}

	/* The socfpga driver needs to control the stmmac reset to set the phy
	 * mode. Create a copy of the core reset handle so it can be used by
	 * the driver later.
	 */
	dwmac->stmmac_rst = plat_dat->stmmac_rst;
	dwmac->ops = ops;
	dwmac->plat_dat = plat_dat;

	plat_dat->bsp_priv = dwmac;
	plat_dat->fix_mac_speed = socfpga_dwmac_fix_mac_speed;
	plat_dat->init = socfpga_dwmac_init;
	plat_dat->pcs_init = socfpga_dwmac_pcs_init;
	plat_dat->pcs_exit = socfpga_dwmac_pcs_exit;
	plat_dat->select_pcs = socfpga_dwmac_select_pcs;

	ops->setup_plat_dat(dwmac);

	return devm_stmmac_pltfr_probe(pdev, plat_dat, &stmmac_res);
}

static const struct socfpga_dwmac_ops socfpga_gen5_ops = {
	.set_phy_mode = socfpga_gen5_set_phy_mode,
	.setup_plat_dat = socfpga_gen5_setup_plat_dat,
};

static const struct socfpga_dwmac_ops socfpga_gen10_ops = {
	.set_phy_mode = socfpga_gen10_set_phy_mode,
	.setup_plat_dat = socfpga_gen5_setup_plat_dat,
};

static const struct socfpga_dwmac_ops socfpga_agilex5_ops = {
	.set_phy_mode = socfpga_gen10_set_phy_mode,
	.setup_plat_dat = socfpga_agilex5_setup_plat_dat,
	.has_ppstrig_sel = true,
};

static const struct of_device_id socfpga_dwmac_match[] = {
	{ .compatible = "altr,socfpga-stmmac", .data = &socfpga_gen5_ops },
	{ .compatible = "altr,socfpga-stmmac-a10-s10", .data = &socfpga_gen10_ops },
	{ .compatible = "altr,socfpga-stmmac-agilex5", .data = &socfpga_agilex5_ops },
	{ }
};
MODULE_DEVICE_TABLE(of, socfpga_dwmac_match);

static struct platform_driver socfpga_dwmac_driver = {
	.probe  = socfpga_dwmac_probe,
	.driver = {
		.name           = "socfpga-dwmac",
		.pm		= &stmmac_pltfr_pm_ops,
		.of_match_table = socfpga_dwmac_match,
	},
};
module_platform_driver(socfpga_dwmac_driver);

MODULE_DESCRIPTION("Altera SOC DWMAC Specific Glue layer");
MODULE_LICENSE("GPL v2");
