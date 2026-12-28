// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * External timestamp channels shared by a PHC and its virtual clocks
 */
#include <linux/slab.h>

#include "ptp_private.h"

/* The PHC's pincfg_mux protects changes. */
struct ptp_extts_chan {
	struct hlist_head users;	/* clocks that have enabled the channel */
	unsigned int flags;		/* flags of the current capture */
};

int ptp_extts_init(struct ptp_clock *ptp)
{
	int i, n = ptp->info->n_ext_ts;

	/* Virtual clocks need timestamps from the counter that they run on. */
	if (!n || ptp->has_cycles ||
	    (ptp->info->supported_extts_flags & PTP_EXT_OFFSET))
		return 0;

	ptp->extts_chans = kcalloc(n, sizeof(*ptp->extts_chans), GFP_KERNEL);
	if (!ptp->extts_chans)
		return -ENOMEM;

	ptp->extts = kcalloc(n, sizeof(*ptp->extts), GFP_KERNEL);
	if (!ptp->extts)
		return -ENOMEM;

	for (i = 0; i < n; i++)
		ptp->extts[i].clock = ptp;

	return 0;
}

static struct ptp_extts_chan *extts_chan(struct ptp_clock *phc, unsigned int i)
{
	if (!phc->extts_chans || i >= phc->info->n_ext_ts)
		return NULL;

	return &phc->extts_chans[i];
}

static int extts_start(struct ptp_clock *phc, struct ptp_extts_chan *ch,
		       struct ptp_extts_user *user,
		       struct ptp_clock_request *req)
{
	unsigned int flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	int err;

	if (hlist_empty(&ch->users) ||
	    hlist_is_singular_node(&user->node, &ch->users)) {
		err = phc->info->enable(phc->info, req, 1);
		if (err)
			return err;
		ch->flags = flags;
	} else if (flags != ch->flags) {
		return -EBUSY;
	}

	if (hlist_unhashed(&user->node))
		hlist_add_head_rcu(&user->node, &ch->users);

	return 0;
}

static int extts_stop(struct ptp_clock *phc, struct ptp_extts_chan *ch,
		      struct ptp_extts_user *user,
		      struct ptp_clock_request *req)
{
	if (!hlist_unhashed(&user->node)) {
		hlist_del_init_rcu(&user->node);
		synchronize_rcu();
	}

	return hlist_empty(&ch->users) ? phc->info->enable(phc->info, req, 0) : 0;
}

int __ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		       int on)
{
	unsigned int i = req->extts.index;
	struct ptp_extts_chan *ch = extts_chan(ptp, i);

	if (!ch)
		return ptp->info->enable(ptp->info, req, on);

	return on ? extts_start(ptp, ch, &ptp->extts[i], req) :
		    extts_stop(ptp, ch, &ptp->extts[i], req);
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     int on)
{
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &ptp->pincfg_mux)
		return __ptp_extts_enable(ptp, req, on);
}
