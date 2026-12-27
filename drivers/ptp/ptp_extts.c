// SPDX-License-Identifier: GPL-2.0-or-later
/* Sharing external timestamp inputs between a PHC and its virtual clocks. */

#include <linux/slab.h>

#include "ptp_private.h"

struct ptp_extts_user {
	struct hlist_node node;
	struct ptp_clock *clock;
};

/* The physical clock's pincfg_mux serializes all configuration changes.
 * Interrupt handlers need only the RCU list and the PHC delivery flag.
 */
struct ptp_extts_channel {
	struct hlist_head users;
	unsigned int flags;
	bool phc;
	bool mute;
	bool cleanup;
};

int ptp_extts_init(struct ptp_clock *ptp)
{
	struct ptp_clock_info *info = ptp->info;

	if ((ptp->has_cycles && !info->enable_extts_cycles) ||
	    !info->n_ext_ts ||
	    (info->supported_extts_flags & PTP_EXT_OFFSET))
		return 0;

	ptp->extts = kcalloc(info->n_ext_ts, sizeof(*ptp->extts), GFP_KERNEL);
	return ptp->extts ? 0 : -ENOMEM;
}

static int child_capture(struct ptp_clock *ptp, struct ptp_clock_request *req,
			 bool on)
{
	struct ptp_clock_info *info = ptp->info;

	if (ptp->has_cycles)
		return info->enable_extts_cycles(info, &req->extts, on);
	return info->enable(info, req, on);
}

static int retry_disable(struct ptp_clock *ptp, unsigned int index)
{
	struct ptp_clock_request req = { .type = PTP_CLK_REQ_EXTTS };
	struct ptp_extts_channel *ch = &ptp->extts[index];
	int err;

	req.extts.index = index;
	err = child_capture(ptp, &req, false);
	if (!err) {
		ch->cleanup = false;
		WRITE_ONCE(ch->mute, false);
	}
	return err;
}

void ptp_extts_cleanup(struct ptp_clock *ptp)
{
	unsigned int i;

	if (!ptp->extts)
		return;

	for (i = 0; i < ptp->info->n_ext_ts; i++)
		if (ptp->extts[i].cleanup)
			retry_disable(ptp, i);
}

static int phc_request(struct ptp_clock *ptp, struct ptp_clock_request *req,
		       bool on)
{
	unsigned int flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	struct ptp_clock_info *info = ptp->info;
	struct ptp_extts_channel *ch;
	int err;

	if (!ptp->extts)
		return info->enable(info, req, on);

	ch = &ptp->extts[req->extts.index];
	if (on && !hlist_empty(&ch->users) && flags != ch->flags)
		return -EBUSY;

	if (ptp->has_cycles || hlist_empty(&ch->users)) {
		/* Preserve repeated requests, including explicit disables. */
		err = info->enable(info, req, on);
		if (err)
			return err;
		if (on)
			ch->flags = flags;
	} else {
		WRITE_ONCE(ch->mute, !on);
		if (!on && ch->phc)
			synchronize_rcu();
	}
	ch->phc = on;
	return 0;
}

static int vclock_request(struct ptp_clock *ptp, struct ptp_clock *child,
			  struct ptp_clock_request *req, bool on)
{
	unsigned int flags = req->extts.flags & ~PTP_ENABLE_FEATURE;
	struct ptp_extts_channel *ch = &ptp->extts[req->extts.index];
	struct ptp_extts_user *user, *pos;
	bool other;
	int err;

	user = NULL;
	hlist_for_each_entry(pos, &ch->users, node) {
		if (pos->clock == child) {
			user = pos;
			break;
		}
	}

	if (!on && !user)
		return 0;

	if (user)
		other = !hlist_is_singular_node(&user->node, &ch->users);
	else
		other = !hlist_empty(&ch->users);
	if (on && (other || ch->phc) && flags != ch->flags)
		return -EBUSY;

	if (on && user && flags == ch->flags)
		return 0;

	if (on && !user) {
		user = kzalloc_obj(*user);
		if (!user)
			return -ENOMEM;
		user->clock = child;
	}

	if (!other && (ptp->has_cycles || !ch->phc)) {
		/* The driver may report an edge before enable returns. */
		if (on && !ptp->has_cycles)
			WRITE_ONCE(ch->mute, true);
		err = child_capture(ptp, req, on);
		if (err) {
			if (on && hlist_unhashed(&user->node)) {
				WRITE_ONCE(ch->mute, false);
				kfree(user);
			}
			if (on || !info_to_vclock(child->info)->retiring)
				return err;

			/* Never leave a reference to a disappearing clock. */
			ch->cleanup = true;
			dev_warn(&ptp->dev, "EXTTS %u disable failed: %d\n",
				 req->extts.index, err);
		}
	}

	if (on) {
		ch->flags = flags;
		if (hlist_unhashed(&user->node))
			hlist_add_head_rcu(&user->node, &ch->users);
	} else {
		hlist_del_rcu(&user->node);
		synchronize_rcu();
		if (!other && !ch->cleanup)
			WRITE_ONCE(ch->mute, false);
		kfree(user);
	}
	return 0;
}

int ptp_extts_request_locked(struct ptp_clock *ptp,
			     struct ptp_clock_request *req, bool on)
{
	unsigned int index = req->extts.index;
	int cleanup = 0;

	lockdep_assert_held(&ptp->pincfg_mux);
	if (ptp->extts && ptp->extts[index].cleanup) {
		cleanup = retry_disable(ptp, index);
		if (on && cleanup)
			return cleanup;
		if (!on && !ptp->has_cycles)
			return cleanup;
	}

	/* A failed cycle disable must not prevent an independent PHC
	 * disable. Report either failure before allowing a pin change.
	 */
	return phc_request(ptp, req, on) ?: cleanup;
}

int ptp_extts_enable(struct ptp_clock *ptp, struct ptp_clock_request *req,
		     bool on)
{
	struct ptp_vclock *vclock;
	struct ptp_clock *parent;
	int err;

	if (!ptp->is_virtual_clock) {
		scoped_cond_guard(mutex_intr, return -ERESTARTSYS,
				  &ptp->pincfg_mux)
			return ptp_extts_request_locked(ptp, req, on);
	}

	vclock = info_to_vclock(ptp->info);
	parent = vclock->pclock;
	scoped_cond_guard(mutex_intr, return -ERESTARTSYS,
			  &parent->pincfg_mux) {
		if (vclock->retiring)
			return -ENODEV;
		if (on && parent->extts[req->extts.index].cleanup) {
			err = retry_disable(parent, req->extts.index);
			if (err)
				return err;
		}
		return vclock_request(parent, ptp, req, on);
	}
}

void ptp_extts_unregister(struct ptp_clock *child)
{
	struct ptp_vclock *vclock = info_to_vclock(child->info);
	struct ptp_clock_request req = { .type = PTP_CLK_REQ_EXTTS };
	struct ptp_clock *parent = vclock->pclock;
	unsigned int i;

	guard(mutex)(&parent->pincfg_mux);
	vclock->retiring = true;
	for (i = 0; i < vclock->info.n_ext_ts; i++) {
		req.extts.index = i;
		vclock_request(parent, child, &req, false);
	}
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
			      ptp->extts[index].cleanup);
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
	if (!ptp->has_cycles && !READ_ONCE(ch->mute))
		ptp_queue_event(ptp, event);

	hlist_for_each_entry_rcu(user, &ch->users, node) {
		struct ptp_vclock *vc = info_to_vclock(user->clock->info);

		if (ptp_vclock_convert(vc, event->timestamp,
				       &converted.timestamp))
			ptp_queue_event(user->clock, &converted);
	}
}
