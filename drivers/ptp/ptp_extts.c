// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sharing of external timestamp channels between a PHC and its virtual clocks
 */
#include <linux/slab.h>

#include "ptp_private.h"

/* State of an external timestamp channel. Changes hold pincfg_mux. Events
 * read phc_enabled and the list of virtual clocks under RCU.
 */
struct ptp_extts_channel {
	struct hlist_head vclocks;	/* virtual clocks using the channel */
	unsigned int flags;		/* flags that its users agreed on */
	bool phc_enabled;		/* the PHC has requested timestamps */
};

int ptp_extts_init(struct ptp_clock *ptp)
{
	struct ptp_clock_info *info = ptp->info;

	/* Virtual clocks need timestamps in the domain of their time base. */
	if (ptp->has_cycles || !info->n_ext_ts ||
	    (info->supported_extts_flags & PTP_EXT_OFFSET))
		return 0;

	ptp->extts = kcalloc(info->n_ext_ts, sizeof(*ptp->extts), GFP_KERNEL);
	if (!ptp->extts)
		return -ENOMEM;

	return 0;
}

static struct ptp_extts_channel *ptp_extts_channel(struct ptp_clock *ptp,
						   unsigned int index)
{
	if (!ptp->extts || index >= ptp->info->n_ext_ts)
		return NULL;

	return &ptp->extts[index];
}

int ptp_extts_enable_locked(struct ptp_clock *ptp,
			    struct ptp_clock_request *req, bool on)
{
	struct ptp_extts_channel *ch = ptp_extts_channel(ptp, req->extts.index);
	unsigned int flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	struct ptp_clock_info *info = ptp->info;
	int err = 0;

	lockdep_assert_held(&ptp->pincfg_mux);

	if (!ch)
		return info->enable(info, req, on);

	if (on && !hlist_empty(&ch->vclocks) && flags != ch->flags)
		return -EBUSY;

	/* Virtual clocks using the channel keep the hardware enabled.
	 * Otherwise pass on every request, including a repeated one.
	 */
	if (hlist_empty(&ch->vclocks))
		err = info->enable(info, req, on);

	/* Forget the request even if the driver fails to disable it, so that
	 * the next user of the channel programs the hardware again.
	 */
	if (!on) {
		WRITE_ONCE(ch->phc_enabled, false);
		/* Queue no more events after returning. */
		if (!hlist_empty(&ch->vclocks))
			synchronize_rcu();
	} else if (!err) {
		ch->flags = flags;
		WRITE_ONCE(ch->phc_enabled, true);
	}

	return err;
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     bool on)
{
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &ptp->pincfg_mux)
		return ptp_extts_enable_locked(ptp, req, on);
}

bool ptp_extts_pin_busy(struct ptp_clock *ptp, const struct ptp_pin_desc *pin)
{
	struct ptp_extts_channel *ch;

	if (!pin || pin->func != PTP_PF_EXTTS)
		return false;

	ch = ptp_extts_channel(ptp, pin->chan);
	return ch && !hlist_empty(&ch->vclocks);
}

/* Without virtual clocks, pass on every event that the driver reports */
static bool ptp_extts_deliver_to_phc(struct ptp_extts_channel *ch)
{
	return READ_ONCE(ch->phc_enabled) || hlist_empty(&ch->vclocks);
}

static void ptp_extts_deliver_to_vclocks(struct ptp_extts_channel *ch,
					 struct ptp_clock_event *event)
{
	struct ptp_clock_event vclock_event = {
		.type = PTP_CLOCK_EXTTS,
		.index = event->index,
	};
	struct ptp_vclock_extts *extts;

	hlist_for_each_entry_rcu(extts, &ch->vclocks, node) {
		if (ptp_vclock_convert(info_to_vclock(extts->clock->info),
				       event->timestamp,
				       &vclock_event.timestamp))
			ptp_queue_event(extts->clock, &vclock_event);
	}
}

void ptp_extts_event(struct ptp_clock *ptp, struct ptp_clock_event *event)
{
	struct ptp_extts_channel *ch = ptp_extts_channel(ptp, event->index);

	if (!ch) {
		ptp_queue_event(ptp, event);
		return;
	}

	rcu_read_lock();
	if (ptp_extts_deliver_to_phc(ch))
		ptp_queue_event(ptp, event);
	ptp_extts_deliver_to_vclocks(ch, event);
	rcu_read_unlock();
}
