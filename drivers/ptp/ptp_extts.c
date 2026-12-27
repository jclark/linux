// SPDX-License-Identifier: GPL-2.0-or-later
/* External timestamp configuration. */

#include <linux/slab.h>

#include "ptp_private.h"

struct ptp_extts_channel {
	unsigned int flags;
	bool phc;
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
