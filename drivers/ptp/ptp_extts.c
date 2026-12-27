// SPDX-License-Identifier: GPL-2.0-or-later
/* External timestamp configuration. */

#include "ptp_private.h"

int ptp_extts_request_locked(struct ptp_clock *ptp,
			     struct ptp_clock_request *req, bool on)
{
	struct ptp_clock_info *info = ptp->info;

	lockdep_assert_held(&ptp->pincfg_mux);
	return info->enable(info, req, on);
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     bool on)
{
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &ptp->pincfg_mux)
		return ptp_extts_request_locked(ptp, req, on);
}
