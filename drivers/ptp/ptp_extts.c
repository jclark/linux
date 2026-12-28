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

	if (!info->n_ext_ts || (info->supported_extts_flags & PTP_EXT_OFFSET))
		return 0;

	/* Virtual clocks need timestamps in the domain of their time base. */
	if (ptp->has_cycles && !info->enable_extts_cycles)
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

	/* Virtual clocks sharing the capture keep the hardware enabled.
	 * Otherwise pass on every request, including a repeated one.
	 */
	if (ptp->has_cycles || hlist_empty(&ch->vclocks))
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

static void ptp_extts_attach(struct ptp_extts_channel *ch,
			     struct ptp_vclock_extts *extts,
			     struct ptp_clock *ptp)
{
	extts->clock = ptp;
	hlist_add_head_rcu(&extts->node, &ch->vclocks);
}

static void ptp_extts_detach(struct ptp_vclock_extts *extts)
{
	hlist_del_init_rcu(&extts->node);
	/* Queue no more events after returning. */
	synchronize_rcu();
}

/* Does the PHC or a virtual clock other than this one use the channel? */
static bool ptp_extts_has_other_users(struct ptp_extts_channel *ch,
				      struct ptp_vclock_extts *extts)
{
	if (ch->phc_enabled)
		return true;

	return !hlist_empty(&ch->vclocks) &&
	       !hlist_is_singular_node(&extts->node, &ch->vclocks);
}

/* Is this virtual clock the only user of the hardware capture that it needs?
 * A PHC with separate cycles uses a capture of its own.
 */
static bool ptp_extts_is_sole_user(struct ptp_clock *pclock,
				   struct ptp_extts_channel *ch,
				   struct ptp_vclock_extts *extts)
{
	if (pclock->has_cycles)
		return hlist_is_singular_node(&extts->node, &ch->vclocks);

	return !ptp_extts_has_other_users(ch, extts);
}

/* Start or stop the capture of timestamps for virtual clocks */
static int ptp_extts_vclock_capture(struct ptp_clock *pclock,
				    struct ptp_clock_request *req, bool on)
{
	struct ptp_clock_info *info = pclock->info;

	if (pclock->has_cycles)
		return info->enable_extts_cycles(info, &req->extts, on);

	return info->enable(info, req, on);
}

static int ptp_extts_vclock_enable(struct ptp_clock *ptp,
				   struct ptp_clock_request *req)
{
	struct ptp_vclock *vclock = info_to_vclock(ptp->info);
	struct ptp_vclock_extts *extts = &vclock->extts[req->extts.index];
	unsigned int flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	struct ptp_clock *pclock = vclock->pclock;
	struct ptp_extts_channel *ch = &pclock->extts[req->extts.index];
	int err;

	/* Only a sole user can change the flags. */
	if (flags != ch->flags && ptp_extts_has_other_users(ch, extts))
		return -EBUSY;

	if (!hlist_unhashed(&extts->node)) {
		if (flags == ch->flags)
			return 0;

		err = ptp_extts_vclock_capture(pclock, req, true);
		if (!err)
			ch->flags = flags;
		return err;
	}

	/* Attach first, so that an event reported before the driver returns
	 * does not go to the PHC.
	 */
	ptp_extts_attach(ch, extts, ptp);
	if (!ptp_extts_is_sole_user(pclock, ch, extts))
		return 0;

	err = ptp_extts_vclock_capture(pclock, req, true);
	if (err) {
		ptp_extts_detach(extts);
		return err;
	}

	ch->flags = flags;
	return 0;
}

static int ptp_extts_vclock_disable(struct ptp_clock *ptp,
				    struct ptp_clock_request *req)
{
	struct ptp_vclock *vclock = info_to_vclock(ptp->info);
	struct ptp_vclock_extts *extts = &vclock->extts[req->extts.index];
	struct ptp_clock *pclock = vclock->pclock;
	struct ptp_extts_channel *ch = &pclock->extts[req->extts.index];
	int err;

	if (hlist_unhashed(&extts->node))
		return 0;

	if (ptp_extts_is_sole_user(pclock, ch, extts)) {
		err = ptp_extts_vclock_capture(pclock, req, false);
		if (err)
			return err;
	}

	ptp_extts_detach(extts);
	return 0;
}

static int ptp_extts_vclock_request(struct ptp_clock *ptp,
				    struct ptp_clock_request *req, bool on)
{
	struct ptp_clock *pclock = info_to_vclock(ptp->info)->pclock;

	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &pclock->pincfg_mux) {
		if (READ_ONCE(ptp->defunct))
			return -ENODEV;
		if (on)
			return ptp_extts_vclock_enable(ptp, req);
		return ptp_extts_vclock_disable(ptp, req);
	}
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     bool on)
{
	if (ptp->is_virtual_clock)
		return ptp_extts_vclock_request(ptp, req, on);

	scoped_cond_guard(mutex_intr, return -ERESTARTSYS, &ptp->pincfg_mux)
		return ptp_extts_enable_locked(ptp, req, on);
}

void ptp_extts_release(struct ptp_clock *ptp)
{
	struct ptp_vclock *vclock = info_to_vclock(ptp->info);
	struct ptp_clock *pclock = vclock->pclock;
	unsigned int i;
	int err;

	mutex_lock(&pclock->pincfg_mux);
	for (i = 0; i < ptp->info->n_ext_ts; i++) {
		struct ptp_clock_request req = {
			.type = PTP_CLK_REQ_EXTTS,
			.extts.index = i,
		};

		err = ptp_extts_vclock_disable(ptp, &req);
		if (!err)
			continue;

		/* The clock is going away, so detach it regardless. */
		dev_warn(&pclock->dev, "failed to disable EXTTS channel %u: %d\n",
			 i, err);
		ptp_extts_detach(&vclock->extts[i]);
	}
	mutex_unlock(&pclock->pincfg_mux);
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

	/* With separate cycles, these timestamps are only for the PHC. */
	if (!ch || ptp->has_cycles) {
		ptp_queue_event(ptp, event);
		return;
	}

	rcu_read_lock();
	if (ptp_extts_deliver_to_phc(ch))
		ptp_queue_event(ptp, event);
	ptp_extts_deliver_to_vclocks(ch, event);
	rcu_read_unlock();
}

void ptp_extts_cycles_event(struct ptp_clock *ptp,
			    struct ptp_clock_event *event)
{
	struct ptp_extts_channel *ch = ptp_extts_channel(ptp, event->index);

	if (!ch)
		return;

	rcu_read_lock();
	ptp_extts_deliver_to_vclocks(ch, event);
	rcu_read_unlock();
}
