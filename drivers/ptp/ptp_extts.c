// SPDX-License-Identifier: GPL-2.0-or-later
/* Sharing external timestamp inputs between a PHC and its virtual clocks. */

#include <linux/slab.h>

#include "ptp_private.h"

/* The physical clock's pincfg_mux serializes all configuration changes.
 * Interrupt handlers need only the RCU list and the PHC delivery flag.
 */
struct ptp_extts_channel {
	struct hlist_head users;
	unsigned int flags;
	bool phc;
	bool mute;
};

int ptp_extts_init(struct ptp_clock *ptp)
{
	struct ptp_clock_info *info = ptp->info;

	if (ptp->has_cycles || !info->n_ext_ts ||
	    (info->supported_extts_flags & PTP_EXT_OFFSET))
		return 0;

	ptp->extts = kcalloc(info->n_ext_ts, sizeof(*ptp->extts), GFP_KERNEL);
	return ptp->extts ? 0 : -ENOMEM;
}

int ptp_extts_request_locked(struct ptp_clock *ptp,
			     struct ptp_clock_request *req, bool on)
{
	unsigned int flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	struct ptp_clock_info *info = ptp->info;
	struct ptp_extts_channel *ch;
	int err;

	lockdep_assert_held(&ptp->pincfg_mux);
	if (!ptp->extts)
		return info->enable(info, req, on);

	ch = &ptp->extts[req->extts.index];
	if (on && !hlist_empty(&ch->users) && flags != ch->flags)
		return -EBUSY;

	if (hlist_empty(&ch->users)) {
		/* Preserve repeated requests, including explicit disables. */
		err = info->enable(info, req, on);
		if (err)
			return err;
		if (on)
			ch->flags = flags;
		WRITE_ONCE(ch->mute, false);
	} else {
		WRITE_ONCE(ch->mute, !on);
		if (!on && ch->phc)
			synchronize_rcu();
	}
	ch->phc = on;
	return 0;
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     bool on)
{
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &ptp->pincfg_mux)
		return ptp_extts_request_locked(ptp, req, on);
}

bool ptp_extts_busy(struct ptp_clock *ptp, struct ptp_pin_desc *pin)
{
	return ptp->extts && pin && pin->func == PTP_PF_EXTTS &&
	       pin->chan < ptp->info->n_ext_ts &&
	       !hlist_empty(&ptp->extts[pin->chan].users);
}

bool ptp_extts_tracked(struct ptp_clock *ptp, unsigned int index)
{
	return ptp->extts && (ptp->extts[index].phc ||
			      ptp->extts[index].mute);
}

void ptp_extts_event(struct ptp_clock *ptp, struct ptp_clock_event *event)
{
	struct ptp_clock_event converted = {
		.type = PTP_CLOCK_EXTTS,
		.index = event->index,
	};
	struct ptp_extts_channel *ch = &ptp->extts[event->index];
	struct ptp_extts_user *user;

	guard(rcu)();
	if (!READ_ONCE(ch->mute))
		ptp_queue_event(ptp, event);

	hlist_for_each_entry_rcu(user, &ch->users, node) {
		struct ptp_vclock *vc = info_to_vclock(user->clock->info);

		if (ptp_vclock_convert(vc, event->timestamp,
				       &converted.timestamp))
			ptp_queue_event(user->clock, &converted);
	}
}
