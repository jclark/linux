// SPDX-License-Identifier: GPL-2.0-only
/* OCP Time Card blocks on the DE25-Nano lightweight HPS-to-FPGA bus. */
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/pps_kernel.h>
#include <linux/ptp_clock_kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/timekeeping.h>

#include "ptp_ocp_class.h"
#include "ptp_ocp_hw.h"

#define OCP_VERSION 0x00010000

static const char * const input_names[] = { "gnss", "sma1", "sma2", "sma3", "sma4" };

/* v2 fixed 256-byte pages in the card aperture */
#define PAGE_GEN(i) ((9 + (i)) << 8)
#define PAGE_FREQ(i) ((13 + (i)) << 8)
#define PAGE_SERVO 0x1100
#define PAGE_TOD 0x1200
#define PAGE_PPS 0x1300
#define PAGE_INTERNAL 0x1400
#define CARD_ID 0x1f00
#define CARD_STATUS 0x1f04
#define CARD_REF 0x1f08
#define CARD_SERVO 0x1f0c
#define CARD_UART 0x1f10
#define CARD_FEATURES 0x1f14
#define CARD_DIV2 BIT(0)
#define CARD_COUNTER(i) (0x1f20 + 4 * (i))
#define CARD_ROUTE(i) (0x1f40 + 4 * (i))
#define CARD_ONLINE BIT(0)
#define CARD_BUSY BIT(2)
#define CARD_FAILED BIT(3)
#define CARD_LOST BIT(4)
#define PPS_PIN 8

struct ocp_capture;

struct ocp_input {
	struct ocp_platform *parent;
	struct ts_reg __iomem *reg;
	unsigned int index;
	int irq;
	bool enabled;
};

struct ocp_platform {
	struct ptp_clock_info info;
	struct ptp_clock *phc;
	struct device *card;
	int card_id;
	struct ocp_reg __iomem *reg;
	struct ocp_input input[9];
	struct ptp_pin_desc pins[9];
	struct ocp_capture *capture;
	void __iomem *base;
	unsigned long outputs;
	unsigned int idle_source;
	bool switching;
	bool divided;
	spinlock_t lock; /* Clock transactions, input state and IRQ acknowledgment */
	bool stopping;
};

static bool ocp_ready(struct ocp_platform *ocp)
{
	return !ocp->stopping && !ocp->switching &&
		(!ocp->base || (ioread32(ocp->base + CARD_STATUS) & CARD_ONLINE));
}

static int ocp_read(struct ocp_platform *ocp, struct timespec64 *ts,
		    struct ptp_system_timestamp *sts)
{
	int ret;

	if (!ocp_ready(ocp))
		return -EIO;
	ret = ocp_hw_read(ocp->reg, ts, sts, 0);
	if (ret)
		return ret;
	return ts->tv_nsec >= NSEC_PER_SEC ? -EIO : 0;
}

#include "ptp_ocp_smtg.h"

static int ocp_gettimex(struct ptp_clock_info *info, struct timespec64 *ts,
			struct ptp_system_timestamp *sts)
{
	struct ocp_platform *ocp = container_of(info, struct ocp_platform, info);

	guard(spinlock_irqsave)(&ocp->lock);
	return ocp_read(ocp, ts, sts);
}

static int ocp_set_locked(struct ocp_platform *ocp, const struct timespec64 *ts)
{
	if (!timespec64_valid(ts) || ts->tv_sec > U32_MAX)
		return -ERANGE;
	ocp_hw_set(ocp->reg, ts);
	return 0;
}

static int ocp_settime(struct ptp_clock_info *info, const struct timespec64 *ts)
{
	struct ocp_platform *ocp = container_of(info, struct ocp_platform, info);

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	return ocp_set_locked(ocp, ts);
}

static int ocp_adjtime(struct ptp_clock_info *info, s64 delta)
{
	struct ocp_platform *ocp = container_of(info, struct ocp_platform, info);
	struct timespec64 ts;
	int ret;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	if (delta >= -NSEC_PER_SEC && delta <= NSEC_PER_SEC) {
		ocp_hw_adjust(ocp->reg, delta < 0 ? BIT(31) | -delta : delta);
		return 0;
	}

	ret = ocp_hw_read(ocp->reg, &ts, NULL, 0);
	if (ret)
		return ret;
	ts = timespec64_add(ts, ns_to_timespec64(delta));
	return ocp_set_locked(ocp, &ts);
}

static int ocp_adjfine(struct ptp_clock_info *info, long scaled_ppm)
{
	struct ocp_platform *ocp = container_of(info, struct ocp_platform, info);
	struct ocp_reg __iomem *reg = ocp->reg;
	long ppb = scaled_ppm_to_ppb(scaled_ppm);

	if (!ocp->base)
		return scaled_ppm ? -EOPNOTSUPP : 0;
	if (ppb < -info->max_adj || ppb > info->max_adj)
		return -ERANGE;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	if (ioread32(&reg->select) & 0xff)
		return -EBUSY;
	iowrite32(OCP_SELECT_CLK_REG, &reg->select);
	iowrite32(ppb < 0 ? BIT(31) | -ppb : ppb, &reg->drift_ns);
	iowrite32(NSEC_PER_SEC, &reg->drift_window_ns);
	iowrite32(OCP_CTRL_ENABLE | OCP_CTRL_ADJUST_DRIFT, &reg->ctrl);
	iowrite32(0, &reg->select);
	return ocp_ready(ocp) ? 0 : -EIO;
}

static irqreturn_t ocp_irq(int irq, void *data)
{
	struct ocp_input *in = data;
	struct ocp_platform *ocp = in->parent;
	struct ts_reg __iomem *reg = in->reg;
	struct ptp_clock_event event = {
		.type = PTP_CLOCK_EXTTS,
		.index = in->index,
	};
	bool dropped;

	scoped_guard(spinlock_irqsave, &ocp->lock) {
		/* A synchronized level can still be high after the W1C. */
		if (!in->enabled || !ocp_ready(ocp) || !(ioread32(&reg->intr) & BIT(0)))
			return IRQ_HANDLED;

		if (in->index == PPS_PIN)
			event.type = PTP_CLOCK_PPS;
		else
			event.timestamp = ocp_hw_timestamp(reg);
		iowrite32(BIT(0), &reg->intr);
		dropped = ioread32(&reg->error) & BIT(0);
		if (dropped)
			iowrite32(BIT(0), &reg->error);
	}
	if (dropped)
		pr_warn_ratelimited("ptp_ocp_platform: %s timestamp dropped\n",
				    ocp->base ? ocp->pins[in->index].name : input_names[in->index]);
	ptp_clock_event(ocp->phc, &event);
	return IRQ_HANDLED;
}

static int ocp_verify(struct ptp_clock_info *info, unsigned int pin,
		      enum ptp_pin_function func, unsigned int chan)
{
	switch (func) {
	case PTP_PF_NONE:
		return 0;
	case PTP_PF_EXTTS:
		return pin < PPS_PIN && pin == chan ? 0 : -EINVAL;
	case PTP_PF_PEROUT:
		return chan < info->n_per_out ? 0 : -EINVAL;
	default:
		return -EOPNOTSUPP;
	}
}

static bool ocp_time_valid(const struct ptp_clock_time *t)
{
	return t->sec >= 0 && t->sec <= U32_MAX && t->nsec < NSEC_PER_SEC;
}

static void ocp_write_time(void __iomem *addr, u64 ns)
{
	u32 nsec, sec = div_u64_rem(ns, NSEC_PER_SEC, &nsec);

	iowrite32(nsec, addr);
	iowrite32(sec, addr + 4);
}

static int ocp_start_signal(struct ocp_platform *ocp,
			    const struct ptp_perout_request *r)
{
	void __iomem *gen = ocp->base + PAGE_GEN(r->index - 1);
	u64 period, start, width, earliest, rem;
	struct timespec64 now;
	int ret;

	if (!ocp_time_valid(&r->period) || !ocp_time_valid(&r->start) ||
	    ((r->flags & PTP_PEROUT_DUTY_CYCLE) && !ocp_time_valid(&r->on)))
		return -ERANGE;
	period = (u64)r->period.sec * NSEC_PER_SEC + r->period.nsec;
	start = (u64)r->start.sec * NSEC_PER_SEC + r->start.nsec;
	width = r->flags & PTP_PEROUT_DUTY_CYCLE ?
		(u64)r->on.sec * NSEC_PER_SEC + r->on.nsec : period / 2;
	if (width < 40 || width >= period || period - width < 40)
		return -ERANGE;
	if (!r->index) {
		/* As on the PCI card, channel zero is the free-running PPS. */
		if (period != NSEC_PER_SEC || width != NSEC_PER_SEC / 2 ||
		    r->start.nsec || ((r->flags & PTP_PEROUT_PHASE) && start))
			return -EOPNOTSUPP;
		return 0;
	}

	ret = ocp_read(ocp, &now, NULL);
	if (ret)
		return ret;
	earliest = timespec64_to_ns(&now) + NSEC_PER_MSEC;
	if ((r->flags & PTP_PEROUT_PHASE) || !start) {
		if (start >= period)
			return -EINVAL;
		div64_u64_rem(earliest, period, &rem);
		start += earliest - rem;
		if (start < earliest)
			start += period;
	}
	if (start < earliest || div_u64(start, NSEC_PER_SEC) > U32_MAX)
		return -ERANGE;
	iowrite32(0, gen);
	ocp_write_time(gen + 0x40, start);
	ocp_write_time(gen + 0x48, width);
	ocp_write_time(gen + 0x50, period);
	iowrite32(0, gen + 0x58);
	iowrite32(1, gen + 8);
	iowrite32(3, gen + 4);
	iowrite32(1, gen + 0x30);
	iowrite32(3, gen);
	return ocp_ready(ocp) ? 0 : -EIO;
}

static int ocp_perout(struct ocp_platform *ocp, struct ptp_perout_request *r, int on)
{
	int pin, ret;

	if (!ocp->base || r->index >= ocp->info.n_per_out)
		return -EINVAL;
	pin = ptp_find_pin(ocp->phc, PTP_PF_PEROUT, r->index);
	if (pin < 0)
		return on ? -ENXIO : 0;

	guard(spinlock_irqsave)(&ocp->lock);
	if (on) {
		if (!ocp_ready(ocp))
			return -EIO;
		if ((ioread32(&ocp->reg->select) & 0xff) &&
		    ioread32(ocp->base + CARD_SERVO) == pin)
			return -EBUSY;
		ret = ocp_start_signal(ocp, r);
		if (ret)
			return ret;
		iowrite32(r->index + 1, ocp->base + CARD_ROUTE(pin));
		ocp->outputs |= BIT(pin);
	} else {
		iowrite32(pin == PPS_PIN ? ocp->idle_source : 0, ocp->base + CARD_ROUTE(pin));
		ocp->outputs &= ~BIT(pin);
		if (r->index && ocp_ready(ocp))
			iowrite32(0, ocp->base + PAGE_GEN(r->index - 1));
	}
	return 0;
}

static int ocp_enable(struct ptp_clock_info *info, struct ptp_clock_request *req,
		      int on)
{
	struct ocp_platform *ocp = container_of(info, struct ocp_platform, info);
	struct ocp_input *in;
	unsigned int flags = 0, index;

	if (!ocp->phc)
		return -ENODEV;
	if (req->type == PTP_CLK_REQ_PEROUT)
		return ocp_perout(ocp, &req->perout, on);
	if (req->type == PTP_CLK_REQ_PPS && ocp->base) {
		index = PPS_PIN;
	} else if (req->type == PTP_CLK_REQ_EXTTS) {
		index = req->extts.index;
		flags = req->extts.flags;
		if (index >= info->n_ext_ts)
			return -EINVAL;
		if (on && ocp->base && ptp_find_pin(ocp->phc, PTP_PF_EXTTS, index) < 0)
			return -ENXIO;
		if (on && (flags & PTP_FALLING_EDGE) &&
		    (!ocp->base || (flags & PTP_RISING_EDGE)))
			return -EOPNOTSUPP;
	} else {
		return -EOPNOTSUPP;
	}
	in = &ocp->input[index];
	scoped_guard(spinlock_irqsave, &ocp->lock) {
		if (!ocp_ready(ocp)) {
			if (on)
				return -EIO;
		} else if (on) {
			ocp_hw_disable(in->reg);
			iowrite32(!(flags & PTP_FALLING_EDGE), &in->reg->polarity);
			iowrite32(1, &in->reg->intr);
			iowrite32(1, &in->reg->enable);
			iowrite32(1, &in->reg->intr_mask);
			ioread32(&in->reg->intr_mask);
		} else {
			ocp_hw_disable(in->reg);
		}
		in->enabled = on;
	}
	if (!on)
		synchronize_irq(in->irq);
	return 0;
}

static const struct ptp_clock_info ocp_info = {
	.owner = THIS_MODULE,
	.name = "OCP JP1",
	.n_ext_ts = ARRAY_SIZE(input_names),
	.supported_extts_flags = PTP_STRICT_FLAGS | PTP_RISING_EDGE,
	.gettimex64 = ocp_gettimex,
	.settime64 = ocp_settime,
	.adjtime = ocp_adjtime,
	.adjfine = ocp_adjfine,
	.enable = ocp_enable,
};

static void ocp_stop(struct platform_device *pdev)
{
	struct ocp_platform *ocp = platform_get_drvdata(pdev);
	unsigned int i;

	scoped_guard(spinlock_irqsave, &ocp->lock) {
		bool online = ocp_ready(ocp);

		ocp->stopping = true;
		if (ocp->base) {
			for (i = 0; i <= PPS_PIN; i++)
				iowrite32(0, ocp->base + CARD_ROUTE(i));
			if (online) {
				for (i = 0; i < 4; i++)
					iowrite32(0, ocp->base + PAGE_GEN(i));
				iowrite32(0, &ocp->reg->select);
				iowrite32(0, ocp->base + PAGE_TOD);
				iowrite32(0, ocp->base + PAGE_SERVO);
			}
		}
		for (i = 0; i < ocp->info.n_ext_ts + ocp->info.pps; i++) {
			ocp->input[i].enabled = false;
			if (online)
				ocp_hw_disable(ocp->input[i].reg);
		}
	}
	for (i = 0; i < ocp->info.n_ext_ts + ocp->info.pps; i++)
		synchronize_irq(ocp->input[i].irq);
}

static const struct attribute_group *timecard_groups[];

static void ocp_card_unregister(struct ocp_platform *ocp)
{
	sysfs_remove_link(&ocp->card->kobj, "pps");
	sysfs_remove_link(&ocp->card->kobj, "ptp");
	device_unregister(ocp->card);
	ida_free(&ptp_ocp_ids, ocp->card_id);
}

static int ocp_card_register(struct ocp_platform *ocp, struct device *parent)
{
	struct pps_device *pps;
	struct device *phc;
	char name[32];
	int ret;

	ocp->card_id = ida_alloc(&ptp_ocp_ids, GFP_KERNEL);
	if (ocp->card_id < 0)
		return ocp->card_id;

	ocp->card = device_create_with_groups(&ptp_ocp_class, parent, 0, ocp,
					      ocp->base ? timecard_groups : NULL,
					      "ocp%d", ocp->card_id);
	if (IS_ERR(ocp->card)) {
		ida_free(&ptp_ocp_ids, ocp->card_id);
		return PTR_ERR(ocp->card);
	}

	snprintf(name, sizeof(name), "ptp%d", ptp_clock_index(ocp->phc));
	phc = device_find_child_by_name(parent, name);
	if (!phc) {
		ret = -ENODEV;
		goto fail;
	}
	ret = sysfs_create_link(&ocp->card->kobj, &phc->kobj, "ptp");
	put_device(phc);
	if (ret)
		goto fail;

	pps = pps_lookup_dev(ocp->phc);
	if (pps) {
		ret = sysfs_create_link(&ocp->card->kobj, &pps->dev.kobj, "pps");
		if (ret)
			goto fail;
	}
	return 0;

fail:
	ocp_card_unregister(ocp);
	return ret;
}

static void ocp_remove(struct platform_device *pdev)
{
	struct ocp_platform *ocp = platform_get_drvdata(pdev);

	ocp_card_unregister(ocp);
	ocp_stop(pdev);
	ptp_clock_unregister(ocp->phc);
}

static void __iomem *ocp_map(struct platform_device *pdev, const char *name,
			     size_t len)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res || resource_size(res) < len)
		return IOMEM_ERR_PTR(-EINVAL);
	return devm_ioremap_resource(&pdev->dev, res);
}

static int ocp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ocp_platform *ocp;
	struct ptp_clock *phc;
	struct timespec64 ts;
	unsigned int i;
	int ret;

	ocp = devm_kzalloc(dev, sizeof(*ocp), GFP_KERNEL);
	if (!ocp)
		return -ENOMEM;

	spin_lock_init(&ocp->lock);
	platform_set_drvdata(pdev, ocp);
	ocp->info = ocp_info;
	if (of_device_is_compatible(dev->of_node, "jclark,de25-ocp-v2")) {
		struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		u32 status;

		if (!res || resource_size(res) < 0x2000)
			return -EINVAL;
		ocp->base = devm_ioremap_resource(dev, res);
		if (IS_ERR(ocp->base))
			return PTR_ERR(ocp->base);
		if (ioread32(ocp->base + CARD_ID) != 0x4f435002)
			return -ENODEV;
		ret = read_poll_timeout(ioread32, status, status & CARD_ONLINE,
					100, 50000, false, ocp->base + CARD_STATUS);
		if (ret)
			return dev_err_probe(dev, ret, "card clock offline\n");
		ocp->divided = ioread32(ocp->base + CARD_FEATURES) & CARD_DIV2;
		ocp->reg = ocp->base;
		ocp->info.n_ext_ts = 8;
		ocp->info.n_per_out = 5;
		ocp->info.pps = 1;
		ocp->info.n_pins = ARRAY_SIZE(ocp->pins);
		ocp->info.pin_config = ocp->pins;
		ocp->info.verify = ocp_verify;
		ocp->info.max_adj = 1000000;
		ocp->info.supported_perout_flags = PTP_PEROUT_DUTY_CYCLE | PTP_PEROUT_PHASE;
		ocp->info.supported_extts_flags |= PTP_FALLING_EDGE;
		for (i = 0; i <= PPS_PIN; i++) {
			struct ptp_pin_desc *pin = &ocp->pins[i];

			pin->index = i;
			if (i == PPS_PIN) {
				strscpy(pin->name, "PPS");
				pin->func = PTP_PF_PEROUT;
			} else {
				snprintf(pin->name, sizeof(pin->name), "C%u", i);
				pin->func = PTP_PF_EXTTS;
				pin->chan = i;
			}
			iowrite32(0, ocp->base + CARD_ROUTE(i));
		}
		ret = ocp_init_capture(dev, ocp);
		if (ret)
			return ret;
	} else {
		ocp->reg = ocp_map(pdev, "clock", sizeof(*ocp->reg));
	}
	if (IS_ERR(ocp->reg))
		return PTR_ERR(ocp->reg);
	if (ioread32(&ocp->reg->version) != OCP_VERSION)
		return dev_err_probe(dev, -ENODEV, "unexpected clock version\n");

	for (i = 0; i < ocp->info.n_ext_ts + ocp->info.pps; i++) {
		const char *name = ocp->base ? ocp->pins[i].name : input_names[i];
		struct ocp_input *in = &ocp->input[i];

		in->parent = ocp;
		in->index = i;
		if (ocp->base)
			in->reg = ocp->base + (i == PPS_PIN ? PAGE_INTERNAL : (i + 1) << 8);
		else
			in->reg = ocp_map(pdev, name, sizeof(*in->reg));
		if (IS_ERR(in->reg))
			return PTR_ERR(in->reg);
		if (ioread32(&in->reg->version) != OCP_VERSION)
			return dev_err_probe(dev, -ENODEV, "unexpected %s version\n", name);

		ocp_hw_disable(in->reg);
		in->irq = ocp->base ? platform_get_irq(pdev, i) : platform_get_irq_byname(pdev, name);
		if (in->irq < 0)
			return in->irq;
		ret = devm_request_irq(dev, in->irq, ocp_irq, 0, name, in);
		if (ret)
			return dev_err_probe(dev, ret, "IRQ for %s\n", name);
	}

	/* Keep a running PHC across a driver rebind. */
	if (!(ioread32(&ocp->reg->ctrl) & OCP_CTRL_ENABLE)) {
		ktime_get_clocktai_ts64(&ts);
		ret = ocp_set_locked(ocp, &ts);
		if (ret)
			return ret;
	}
	ret = ocp_hw_read(ocp->reg, &ts, NULL, 0);
	if (ret)
		return dev_err_probe(dev, ret, "clock read failed\n");

	if (ocp->base) {
		iowrite32(1, ocp->base + PAGE_PPS + 8);
		iowrite32(1, ocp->base + PAGE_PPS);
	}
	phc = ptp_clock_register(&ocp->info, dev);
	if (IS_ERR_OR_NULL(phc))
		return phc ? PTR_ERR(phc) : -ENODEV;
	scoped_guard(spinlock_irqsave, &ocp->lock)
		ocp->phc = phc;
	ret = ocp_card_register(ocp, dev);
	if (ret) {
		ocp_stop(pdev);
		ptp_clock_unregister(phc);
		return dev_err_probe(dev, ret, "cannot register timecard\n");
	}
	dev_info(dev, "ptp%d with %d JP1 inputs\n", ptp_clock_index(phc), ocp->info.n_ext_ts);
	return 0;
}

/* Card controls exist only on the second revision. All selectors other
 * than clock_source are changed while the affected function is idle.
 */
static const char * const refs[] = { "board", "jp1-1", "jp1-3", "jp2-1", "jp2-3" };
static const char * const sources[] = { "software", "pps", "ubx", "tsip" };
static const char * const idle[] = { "emac0", "jp1-1", "jp1-3", "jp2-1", "jp2-3", "pps-in" };
static const char * const measurements[] = {
	"C0", "C1", "C2", "C3", "C4", "C5", "C6", "C7",
	"jp1-1", "jp1-3", "jp2-1", "jp2-3", "emac0", "pps", "line", "line-div2",
};
static const unsigned int baudrates[] = {
	0, 0, 4800, 9600, 19200, 38400, 57600, 115200, 230400, 460800,
};

static int ocp_source(struct ocp_platform *ocp)
{
	u32 tod;

	if (!(ioread32(&ocp->reg->select) & 0xff))
		return 0;
	tod = ioread32(ocp->base + PAGE_TOD);
	return !(tod & 1) ? 1 : (tod & BIT(28)) ? 2 : 3;
}

static ssize_t clock_source_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	return sysfs_emit(buf, "%s\n", sources[ocp_source(ocp)]);
}

static ssize_t clock_source_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	int v = sysfs_match_string(sources, buf);
	void __iomem *base = ocp->base;

	if (v < 0)
		return v;
	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	if (v && (ocp->outputs & BIT(ioread32(base + CARD_SERVO) & 7)))
		return -EBUSY;
	iowrite32(0, &ocp->reg->select);
	iowrite32(0, base + PAGE_TOD);
	iowrite32(0, base + PAGE_SERVO);
	if (!v) {
		/* The clock retains the last hardware servo correction. */
		iowrite32(OCP_SELECT_CLK_REG, &ocp->reg->select);
		iowrite32(0, &ocp->reg->drift_ns);
		iowrite32(NSEC_PER_SEC, &ocp->reg->drift_window_ns);
		iowrite32(OCP_CTRL_ENABLE | OCP_CTRL_ADJUST_DRIFT, &ocp->reg->ctrl);
		iowrite32(0, &ocp->reg->select);
	} else {
		iowrite32(1, base + PAGE_SERVO + 8);
		iowrite32(1, base + PAGE_SERVO);
		if (v > 1)
			iowrite32(1 | BIT(v == 2 ? 28 : 29), base + PAGE_TOD);
		iowrite32(1, &ocp->reg->select);
	}
	return ocp_ready(ocp) ? count : -EIO;
}
static DEVICE_ATTR_RW(clock_source);

static ssize_t reference_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	u32 id = (ioread32(ocp->base + CARD_STATUS) >> 5) & 7;

	return id < ARRAY_SIZE(refs) ? sysfs_emit(buf, "%s\n", refs[id]) : -EIO;
}

static ssize_t reference_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	int v = sysfs_match_string(refs, buf);
	void __iomem *base = ocp->base;
	struct timespec64 ts;
	u32 status;
	int i, ret;

	if (v < 0)
		return v;
	scoped_guard(spinlock_irqsave, &ocp->lock) {
		status = ioread32(base + CARD_STATUS);
		if (ocp->switching || ocp->stopping || (status & CARD_BUSY) ||
		    ocp->outputs || ocp->idle_source)
			return -EBUSY;
		if (v && !(status & BIT(7 + v)))
			return -ENOLINK;
		for (i = 0; i < ARRAY_SIZE(ocp->input); i++)
			if (ocp->input[i].enabled)
				return -EBUSY;
		if ((status & CARD_ONLINE) && ocp_source(ocp))
			return -EBUSY;
		ocp->switching = true;
		iowrite32(v, base + CARD_REF);
	}
	/* The PLL, PHC and slave register banks reset on a switch. */
	ret = read_poll_timeout(ioread32, status, !(status & CARD_BUSY), 100,
				60000, false, base + CARD_STATUS);
	guard(spinlock_irqsave)(&ocp->lock);
	ocp->switching = false;
	if (ret || !(status & CARD_ONLINE))
		return -EIO;
	if (!(ioread32(&ocp->reg->ctrl) & OCP_CTRL_ENABLE)) {
		ktime_get_clocktai_ts64(&ts);
		ocp_hw_set(ocp->reg, &ts);
		iowrite32(1, base + PAGE_PPS + 8);
		iowrite32(1, base + PAGE_PPS);
	}
	return status & CARD_FAILED ? -ENOLINK : count;
}
static DEVICE_ATTR_RW(reference);

static ssize_t pps_output_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);

	guard(spinlock_irqsave)(&ocp->lock);
	if (ocp->outputs & BIT(PPS_PIN))
		return sysfs_emit(buf, "perout%u\n", ioread32(ocp->base + CARD_ROUTE(PPS_PIN)) - 1);
	return sysfs_emit(buf, "%s\n", idle[ocp->idle_source ? ocp->idle_source - 6 : 0]);
}

static ssize_t pps_output_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	int v = sysfs_match_string(idle, buf);

	if (v < 0)
		return v;
	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp) || (ocp->outputs & BIT(PPS_PIN)))
		return -EBUSY;
	ocp->idle_source = v ? v + 6 : 0;
	iowrite32(ocp->idle_source, ocp->base + CARD_ROUTE(PPS_PIN));
	return count;
}
static DEVICE_ATTR_RW(pps_output);

static ssize_t tod_baud_rate_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	u32 val;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	val = ioread32(ocp->base + PAGE_TOD + 0x20);
	if (val >= ARRAY_SIZE(baudrates))
		return -EIO;
	return sysfs_emit(buf, "%u\n", baudrates[val]);
}
static DEVICE_ATTR_RO(tod_baud_rate);

static ssize_t config_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	void __iomem *base = ocp->base;
	u32 val;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	if (!strcmp(attr->attr.name, "tod_uart")) {
		val = ioread32(base + CARD_UART);
	} else {
		val = ioread32(base + CARD_SERVO);
	}
	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t config_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	unsigned int val, i, offset;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	if (!strcmp(attr->attr.name, "tod_baud")) {
		for (i = 2; i < ARRAY_SIZE(baudrates); i++)
			if (val == baudrates[i])
				break;
		if (i == ARRAY_SIZE(baudrates))
			return -EINVAL;
		val = i;
		offset = PAGE_TOD + 0x20;
	} else if (!strcmp(attr->attr.name, "tod_uart")) {
		if (val >= 4)
			return -EINVAL;
		offset = CARD_UART;
	} else {
		if (val >= 8)
			return -EINVAL;
		offset = CARD_SERVO;
	}
	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp) || ocp_source(ocp))
		return -EBUSY;
	iowrite32(val, ocp->base + offset);
	return count;
}
static DEVICE_ATTR(tod_baud, 0644, tod_baud_rate_show, config_store);
static DEVICE_ATTR(tod_uart, 0644, config_show, config_store);
static DEVICE_ATTR(pps_input, 0644, config_show, config_store);

static u32 ocp_frequency(struct ocp_platform *ocp, u32 src, u32 status)
{
	u32 hz = status & 0xffffff;

	if (ocp->divided && ((src >= 8 && src <= 11) || src == 15))
		hz *= 2;
	return hz;
}

static ssize_t counter_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	unsigned int i = attr->attr.name[4] - '1';
	void __iomem *counter = ocp->base + PAGE_FREQ(i);
	u32 src, status;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	if (!(ioread32(counter) & 1))
		return sysfs_emit(buf, "off\n");
	src = ioread32(ocp->base + CARD_COUNTER(i));
	status = ioread32(counter + 4);
	if (src >= ARRAY_SIZE(measurements))
		return -EIO;
	if (!(status & BIT(31)))
		return sysfs_emit(buf, "%s %s\n", measurements[src],
				  status & BIT(30) ? "error" : "pending");
	return sysfs_emit(buf, "%s %u Hz\n", measurements[src], ocp_frequency(ocp, src, status));
}

static ssize_t counter_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	unsigned int i = attr->attr.name[4] - '1';
	void __iomem *counter = ocp->base + PAGE_FREQ(i);
	int v = sysfs_match_string(measurements, buf);

	if (!ocp->divided && v >= 14)
		return -EOPNOTSUPP;
	if (v < 0 && !sysfs_streq(buf, "off"))
		return v;
	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	iowrite32(0, counter);
	if (v >= 0) {
		iowrite32(v, ocp->base + CARD_COUNTER(i));
		iowrite32(1, counter + 8);
		iowrite32(0x101, counter);
	}
	return count;
}
static DEVICE_ATTR(freq1, 0644, counter_show, counter_store);
static DEVICE_ATTR(freq2, 0644, counter_show, counter_store);
static DEVICE_ATTR(freq3, 0644, counter_show, counter_store);
static DEVICE_ATTR(freq4, 0644, counter_show, counter_store);

static ssize_t card_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	void __iomem *base = ocp->base;
	u32 status;

	guard(spinlock_irqsave)(&ocp->lock);
	status = ioread32(base + CARD_STATUS);
	if (!ocp_ready(ocp))
		return sysfs_emit(buf, "offline status=%#x\n", status);
	return sysfs_emit(buf, "status=%#x refs=%#x clock=%#x offset=%#x drift=%#x pps=%#x tod=%#x utc=%#x gen=%x,%x,%x,%x\n",
			  status, (status >> 8) & 15, ioread32(&ocp->reg->status),
			  ioread32(&ocp->reg->status_offset), ioread32(&ocp->reg->status_drift),
			  ioread32(base + PAGE_SERVO + 4), ioread32(base + PAGE_TOD + 4),
			  ioread32(base + PAGE_TOD + 0x30), ioread32(base + PAGE_GEN(0) + 4),
			  ioread32(base + PAGE_GEN(1) + 4), ioread32(base + PAGE_GEN(2) + 4),
			  ioread32(base + PAGE_GEN(3) + 4));
}
static DEVICE_ATTR_RO(card_status);

static struct attribute *ocp_attrs[] = {
	&dev_attr_clock_source.attr, &dev_attr_reference.attr, &dev_attr_pps_output.attr,
	&dev_attr_tod_uart.attr, &dev_attr_tod_baud.attr, &dev_attr_pps_input.attr,
	&dev_attr_freq1.attr, &dev_attr_freq2.attr, &dev_attr_freq3.attr, &dev_attr_freq4.attr,
	&dev_attr_card_status.attr, NULL,
};

static umode_t ocp_visible(struct kobject *kobj, struct attribute *a, int n)
{
	struct ocp_platform *ocp = dev_get_drvdata(kobj_to_dev(kobj));

	return ocp->base ? a->mode : 0;
}

static const struct attribute_group ocp_group = {
	.attrs = ocp_attrs,
	.is_visible = ocp_visible,
};
static const struct attribute_group *ocp_groups[] = { &ocp_group, NULL };

/*
 * Report the active discipline. PPS and both ToD decoders share
 * adjustment input 1.
 */
static ssize_t card_clock_source_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	static const char * const names[] = { "NONE", "PPS", "TOD", "TOD" };

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	return sysfs_emit(buf, "%s\n", names[ocp_source(ocp)]);
}

static struct device_attribute card_clock_source =
	__ATTR(clock_source, 0444, card_clock_source_show, NULL);

static ssize_t ocp_clock_status(struct ocp_platform *ocp, u32 __iomem *reg, char *buf)
{
	u32 val;
	int magnitude;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	val = ioread32(reg);
	magnitude = val & INT_MAX;
	return sysfs_emit(buf, "%d\n", val & BIT(31) ? -magnitude : magnitude);
}

static ssize_t clock_status_drift_show(struct device *dev, struct device_attribute *attr,
				       char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);

	return ocp_clock_status(ocp, &ocp->reg->status_drift, buf);
}
static DEVICE_ATTR_RO(clock_status_drift);

static ssize_t clock_status_offset_show(struct device *dev, struct device_attribute *attr,
					char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);

	return ocp_clock_status(ocp, &ocp->reg->status_offset, buf);
}
static DEVICE_ATTR_RO(clock_status_offset);

static ssize_t tod_protocol_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	int mode;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	mode = ocp_source(ocp);
	if (mode < 2)
		return -ENODATA;
	return sysfs_emit(buf, "%s\n", mode == 2 ? "UBX" : "TSIP");
}
static DEVICE_ATTR_RO(tod_protocol);

static ssize_t utc_tai_offset_show(struct device *dev, struct device_attribute *attr,
				   char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	u32 utc;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	utc = ioread32(ocp->base + PAGE_TOD + 0x30);
	if (ocp_source(ocp) < 2 || !(utc & BIT(8)))
		return -ENODATA;
	return sysfs_emit(buf, "%u\n", utc & 0xff);
}
static DEVICE_ATTR_RO(utc_tai_offset);

static ssize_t gnss_sync_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	u32 fix, status;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	/* PPS alone cannot tell us whether the receiver has a fix. */
	if (ocp_source(ocp) < 2)
		return -ENODATA;
	fix = ioread32(ocp->base + PAGE_TOD + 0x40);
	status = ioread32(&ocp->reg->status);
	if ((fix & BIT(28)) && (fix & BIT(16)) && (status & 3) == 1)
		return sysfs_emit(buf, "SYNC\n");
	return sysfs_emit(buf, "LOST\n");
}
static DEVICE_ATTR_RO(gnss_sync);

static struct attribute *timecard_attrs[] = {
	&card_clock_source.attr,
	&dev_attr_clock_status_drift.attr,
	&dev_attr_clock_status_offset.attr,
	&dev_attr_gnss_sync.attr,
	&dev_attr_tod_protocol.attr,
	&dev_attr_tod_baud_rate.attr,
	&dev_attr_utc_tai_offset.attr,
	NULL,
};
static const struct attribute_group timecard_group = {
	.attrs = timecard_attrs,
};

struct ocp_channel_attr {
	struct device_attribute attr;
	unsigned int index;
};

static ssize_t freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	unsigned int i = container_of(attr, struct ocp_channel_attr, attr)->index;
	void __iomem *reg = ocp->base + PAGE_FREQ(i);
	u32 ctrl, status, src;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	ctrl = ioread32(reg);
	if (!strcmp(attr->attr.name, "seconds"))
		return sysfs_emit(buf, "%u\n", ctrl & 1 ? (ctrl >> 8) & 0xff : 0);
	if (!(ctrl & 1))
		return 0;
	status = ioread32(reg + 4);
	if (status & BIT(29))
		return sysfs_emit(buf, "overrun\n");
	if (status & BIT(30))
		return sysfs_emit(buf, "error\n");
	if (!(status & BIT(31)))
		return 0;
	src = ioread32(ocp->base + CARD_COUNTER(i));
	if (src >= ARRAY_SIZE(measurements))
		return -EIO;
	return sysfs_emit(buf, "%u\n", ocp_frequency(ocp, src, status));
}

static u64 ocp_gen_time(void __iomem *reg)
{
	return (u64)ioread32(reg + 4) * NSEC_PER_SEC + ioread32(reg);
}

static ssize_t gen_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ocp_platform *ocp = dev_get_drvdata(dev);
	unsigned int i = container_of(attr, struct ocp_channel_attr, attr)->index;
	void __iomem *reg = ocp->base + PAGE_GEN(i);
	const char *name = attr->attr.name;
	u64 period, width;

	guard(spinlock_irqsave)(&ocp->lock);
	if (!ocp_ready(ocp))
		return -EIO;
	if (!strcmp(name, "running"))
		return sysfs_emit(buf, "%u\n", (ioread32(reg) & 1) &&
				  !(ioread32(reg + 4) & 3));
	if (!strcmp(name, "polarity"))
		return sysfs_emit(buf, "%u\n", ioread32(reg + 8) & 1);
	if (!strcmp(name, "start"))
		return sysfs_emit(buf, "%u.%09u\n", ioread32(reg + 0x44),
				  ioread32(reg + 0x40));
	period = ocp_gen_time(reg + 0x50);
	if (!strcmp(name, "period"))
		return sysfs_emit(buf, "%llu\n", period);
	if (!period)
		return -ENODATA;
	width = ocp_gen_time(reg + 0x48);
	return sysfs_emit(buf, "%llu\n", mul_u64_u64_div_u64(width, 100, period));
}

#define OCP_RO(_type, _name, _n) \
	(((struct ocp_channel_attr) { \
		.attr = __ATTR(_name, 0444, _type##_show, NULL), \
		.index = (_n) - 1, \
	}).attr.attr)

#define OCP_CHANNEL_GROUPS(_n) \
	static const struct attribute_group freq##_n = { \
		.name = "freq" #_n, \
		.attrs = (struct attribute *[]) { \
			&OCP_RO(freq, seconds, _n), \
			&OCP_RO(freq, frequency, _n), NULL, \
		}, \
	}; \
	static const struct attribute_group gen##_n = { \
		.name = "gen" #_n, \
		.attrs = (struct attribute *[]) { \
			&OCP_RO(gen, running, _n), \
			&OCP_RO(gen, polarity, _n), \
			&OCP_RO(gen, start, _n), \
			&OCP_RO(gen, period, _n), \
			&OCP_RO(gen, duty, _n), NULL, \
		}, \
	}

OCP_CHANNEL_GROUPS(1);
OCP_CHANNEL_GROUPS(2);
OCP_CHANNEL_GROUPS(3);
OCP_CHANNEL_GROUPS(4);

static const struct attribute_group *timecard_groups[] = {
	&timecard_group,
	&freq1, &freq2, &freq3, &freq4,
	&gen1, &gen2, &gen3, &gen4,
	NULL,
};

static const struct of_device_id ocp_of_match[] = {
	{ .compatible = "jclark,de25-ocp" },
	{ .compatible = "jclark,de25-ocp-v2" },
	{}
};
MODULE_DEVICE_TABLE(of, ocp_of_match);

static struct platform_driver ocp_driver = {
	.probe = ocp_probe,
	.remove = ocp_remove,
	.shutdown = ocp_stop,
	.driver = {
		.name = "ptp_ocp_platform",
		.of_match_table = ocp_of_match,
		.dev_groups = ocp_groups,
	},
};
module_platform_driver(ocp_driver);

MODULE_DESCRIPTION("OCP Time Card AXI platform clock");
MODULE_LICENSE("GPL");
