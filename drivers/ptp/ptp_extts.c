// SPDX-License-Identifier: GPL-2.0-or-later
/* External timestamp configuration. */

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
	struct ptp_clock_info *info = ptp->info;
	unsigned int index = req->extts.index;
	int err;

	lockdep_assert_held(&ptp->pincfg_mux);
	err = info->enable(info, req, on);
	if (!err && ptp->extts && index < info->n_ext_ts) {
		struct ptp_extts_channel *ch = &ptp->extts[index];

		ch->phc = on;
		ch->flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	}
	return err;
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     bool on)
{
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &ptp->pincfg_mux)
		return ptp_extts_request_locked(ptp, req, on);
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
