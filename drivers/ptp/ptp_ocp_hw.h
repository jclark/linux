/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2020 Facebook */
/* OCP Time Card register operations shared by PCI and platform devices. */
#ifndef _PTP_OCP_HW_H
#define _PTP_OCP_HW_H

#include <linux/io.h>
#include <linux/ptp_clock_kernel.h>

struct ocp_reg {
	u32	ctrl;
	u32	status;
	u32	select;
	u32	version;
	u32	time_ns;
	u32	time_sec;
	u32	__pad0[2];
	u32	adjust_ns;
	u32	adjust_sec;
	u32	__pad1[2];
	u32	offset_ns;
	u32	offset_window_ns;
	u32	__pad2[2];
	u32	drift_ns;
	u32	drift_window_ns;
	u32	__pad3[6];
	u32	servo_offset_p;
	u32	servo_offset_i;
	u32	servo_drift_p;
	u32	servo_drift_i;
	u32	status_offset;
	u32	status_drift;
};

#define OCP_CTRL_ENABLE		BIT(0)
#define OCP_CTRL_ADJUST_TIME	BIT(1)
#define OCP_CTRL_ADJUST_OFFSET	BIT(2)
#define OCP_CTRL_ADJUST_DRIFT	BIT(3)
#define OCP_CTRL_ADJUST_SERVO	BIT(8)
#define OCP_CTRL_READ_TIME_REQ	BIT(30)
#define OCP_CTRL_READ_TIME_DONE	BIT(31)

#define OCP_SELECT_CLK_REG	0xfe

struct ts_reg {
	u32	enable;
	u32	error;
	u32	polarity;
	u32	version;
	u32	__pad0[4];
	u32	cable_delay;
	u32	__pad1[3];
	u32	intr;
	u32	intr_mask;
	u32	event_count;
	u32	__pad2[1];
	u32	ts_count;
	u32	time_ns;
	u32	time_sec;
	u32	data_width;
	u32	data;
};

/* The caller serializes each transaction on the clock registers. */
static inline int
ocp_hw_read(struct ocp_reg __iomem *reg, struct timespec64 *ts,
	    struct ptp_system_timestamp *sts, u32 adjust)
{
	u32 ctrl, time_sec, time_ns;
	int i;

	ptp_read_system_prets(sts);

	ctrl = OCP_CTRL_READ_TIME_REQ | OCP_CTRL_ENABLE;
	iowrite32(ctrl, &reg->ctrl);

	for (i = 0; i < 100; i++) {
		ctrl = ioread32(&reg->ctrl);
		if (ctrl & OCP_CTRL_READ_TIME_DONE)
			break;
	}
	ptp_read_system_postts(sts);

	if (sts && adjust)
		sts->post_sts.systime -= adjust;

	time_ns = ioread32(&reg->time_ns);
	time_sec = ioread32(&reg->time_sec);

	ts->tv_sec = time_sec;
	ts->tv_nsec = time_ns;

	return ctrl & OCP_CTRL_READ_TIME_DONE ? 0 : -ETIMEDOUT;
}

static inline void
ocp_hw_set(struct ocp_reg __iomem *reg, const struct timespec64 *ts)
{
	u32 ctrl, time_sec, time_ns;
	u32 select;

	time_ns = ts->tv_nsec;
	time_sec = ts->tv_sec;

	select = ioread32(&reg->select);
	iowrite32(OCP_SELECT_CLK_REG, &reg->select);

	iowrite32(time_ns, &reg->adjust_ns);
	iowrite32(time_sec, &reg->adjust_sec);

	ctrl = OCP_CTRL_ADJUST_TIME | OCP_CTRL_ENABLE;
	iowrite32(ctrl, &reg->ctrl);

	/* restore clock selection */
	iowrite32(select >> 16, &reg->select);
}

static inline void
ocp_hw_adjust(struct ocp_reg __iomem *reg, u32 adj_val)
{
	u32 select, ctrl;

	select = ioread32(&reg->select);
	iowrite32(OCP_SELECT_CLK_REG, &reg->select);

	iowrite32(adj_val, &reg->offset_ns);
	iowrite32(NSEC_PER_SEC, &reg->offset_window_ns);

	ctrl = OCP_CTRL_ADJUST_OFFSET | OCP_CTRL_ENABLE;
	iowrite32(ctrl, &reg->ctrl);

	/* restore clock selection */
	iowrite32(select >> 16, &reg->select);
}

static inline u64 ocp_hw_timestamp(struct ts_reg __iomem *reg)
{
	u32 sec = ioread32(&reg->time_sec);
	u32 nsec = ioread32(&reg->time_ns);

	return (u64)sec * NSEC_PER_SEC + nsec;
}

static inline void ocp_hw_disable(struct ts_reg __iomem *reg)
{
	iowrite32(0, &reg->intr_mask);
	iowrite32(0, &reg->enable);
	ioread32(&reg->intr_mask);
}

#endif
