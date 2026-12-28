// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * External timestamp channels shared by a PHC and its virtual clocks
 */
#include <linux/slab.h>

#include "ptp_private.h"

/* The PHC's pincfg_mux protects changes. Events walk users under RCU. */
struct ptp_extts_chan {
	struct hlist_head users;	/* clocks that have enabled the channel */
	unsigned int flags;		/* flags of the current capture */
};

/* Can virtual clocks use the PHC's external timestamps? */
static bool extts_shareable(struct ptp_clock *phc)
{
	struct ptp_clock_info *info = phc->info;

	if (info->supported_extts_flags & PTP_EXT_OFFSET)
		return false;

	/* They need timestamps from the counter that they run on. */
	return !phc->has_cycles || info->enable_extts_cycles;
}

int ptp_extts_init(struct ptp_clock *ptp)
{
	int i, n = ptp->info->n_ext_ts;

	if (!n)
		return 0;

	if (!ptp->is_virtual_clock) {
		if (!extts_shareable(ptp))
			return 0;
		ptp->extts_chans = kcalloc(n, sizeof(*ptp->extts_chans),
					   GFP_KERNEL);
		if (!ptp->extts_chans)
			return -ENOMEM;
	}

	ptp->extts = kcalloc(n, sizeof(*ptp->extts), GFP_KERNEL);
	if (!ptp->extts)
		return -ENOMEM;

	for (i = 0; i < n; i++)
		ptp->extts[i].clock = ptp;

	return 0;
}

static struct ptp_clock *extts_phc(struct ptp_clock *ptp)
{
	return ptp->is_virtual_clock ? info_to_vclock(ptp->info)->pclock : ptp;
}

static struct ptp_extts_chan *extts_chan(struct ptp_clock *phc, unsigned int i)
{
	if (!phc->extts_chans || i >= phc->info->n_ext_ts)
		return NULL;

	return &phc->extts_chans[i];
}

static int extts_capture(struct ptp_clock *phc, struct ptp_clock_request *req,
			 int on)
{
	struct ptp_clock_info *info = phc->info;

	if (phc->has_cycles)
		return info->enable_extts_cycles(info, &req->extts, on);

	return info->enable(info, req, on);
}

static int extts_start(struct ptp_clock *phc, struct ptp_extts_chan *ch,
		       struct ptp_extts_user *user,
		       struct ptp_clock_request *req)
{
	unsigned int flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	int err;

	if (hlist_empty(&ch->users) ||
	    hlist_is_singular_node(&user->node, &ch->users)) {
		err = extts_capture(phc, req, 1);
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

	return hlist_empty(&ch->users) ? extts_capture(phc, req, 0) : 0;
}

int __ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		       int on)
{
	struct ptp_clock *phc = extts_phc(ptp);
	unsigned int i = req->extts.index;
	struct ptp_extts_chan *ch = extts_chan(phc, i);
	struct ptp_extts_user *user;

	lockdep_assert_held(&phc->pincfg_mux);

	/* With a separate cycle counter, the PHC has a capture of its own. */
	if (!ch || (ptp == phc && phc->has_cycles))
		return phc->info->enable(phc->info, req, on);

	user = &ptp->extts[i];
	return on ? extts_start(phc, ch, user, req) :
		    extts_stop(phc, ch, user, req);
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     int on)
{
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS,
			  &extts_phc(ptp)->pincfg_mux)
		return __ptp_extts_enable(ptp, req, on);
}

/* Stop everything that a virtual clock has enabled */
void ptp_extts_release(struct ptp_clock *ptp)
{
	struct ptp_clock_request req = { .type = PTP_CLK_REQ_EXTTS };
	struct ptp_clock *phc = extts_phc(ptp);
	int i;

	mutex_lock(&phc->pincfg_mux);
	for (i = 0; i < ptp->info->n_ext_ts; i++) {
		if (hlist_unhashed(&ptp->extts[i].node))
			continue;
		req.extts.index = i;
		__ptp_extts_enable(ptp, &req, 0);
	}
	mutex_unlock(&phc->pincfg_mux);
}

/* Does a virtual clock depend on this pin? */
bool ptp_extts_busy(struct ptp_clock *phc, struct ptp_pin_desc *pin)
{
	struct ptp_extts_chan *ch = extts_chan(phc, pin->chan);

	return pin->func == PTP_PF_EXTTS && ch && !hlist_empty(&ch->users) &&
	       !hlist_is_singular_node(&phc->extts[pin->chan].node, &ch->users);
}

void ptp_extts_event(struct ptp_clock *phc, struct ptp_clock_event *event)
{
	struct ptp_extts_chan *ch = extts_chan(phc, event->index);
	struct ptp_clock_event ev = *event;
	struct ptp_extts_user *user;

	/* With no users, the PHC still gets whatever the driver reports. */
	if (event->type == PTP_CLOCK_EXTTS &&
	    (!ch || phc->has_cycles || hlist_empty(&ch->users))) {
		ptp_queue_event(phc, event);
		return;
	}
	if (!ch)
		return;

	ev.type = PTP_CLOCK_EXTTS;
	rcu_read_lock();
	hlist_for_each_entry_rcu(user, &ch->users, node) {
		if (user->clock == phc)
			ptp_queue_event(phc, event);
		else if (ptp_vclock_convert(info_to_vclock(user->clock->info),
					    event->timestamp, &ev.timestamp))
			ptp_queue_event(user->clock, &ev);
	}
	rcu_read_unlock();
}
