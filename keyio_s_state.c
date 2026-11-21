/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/cred.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/string.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/user_namespace.h>

#include "keyio_s_state.h"
#include "system_context.h"

/* Bound confidence in unmatched transactions; expiration is unknown, not false. */
#define KEYIO_S_BINDER_MAX_AGE_NS NSEC_PER_SEC

/* Never acquire a scheduler, Binder or deadline lock while holding this lock. */
static DEFINE_SPINLOCK(keyio_s_lock);
static pid_t observed_tgid;
static bool sched_ready;
static bool binder_ready;
static struct {
	u64 s_start_ns;
	u32 s_uid;
	u64 txn_start_ns;
	struct binder_transaction *txn;
	struct binder_transaction *reply;
	pid_t server_tid;
	bool server_received;
	bool binder_seen;
	bool binder_uncertain;
} state;

void keyio_s_reset(void)
{
	unsigned long flags;

	spin_lock_irqsave(&keyio_s_lock, flags);
	observed_tgid = 0;
	memset(&state, 0, sizeof(state));
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

void keyio_s_sched_ready(bool ready)
{
	unsigned long flags;

	spin_lock_irqsave(&keyio_s_lock, flags);
	sched_ready = ready;
	memset(&state, 0, sizeof(state));
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

void keyio_s_binder_ready(bool ready)
{
	unsigned long flags;

	spin_lock_irqsave(&keyio_s_lock, flags);
	binder_ready = ready;
	memset(&state, 0, sizeof(state));
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

static bool is_foreground_main(const struct task_struct *task)
{
	int fg_uid = smart_io_get_fg_uid();

	return task && task->pid == task->tgid && fg_uid >= 0 &&
	       from_kuid(&init_user_ns, task_uid(task)) == (u32)fg_uid;
}

static bool is_target_main(const struct task_struct *task)
{
	pid_t tgid = READ_ONCE(observed_tgid);

	return tgid > 0 && is_foreground_main(task) && task->tgid == tgid;
}

void keyio_s_main_event(struct task_struct *task, bool sleeping)
{
	unsigned long flags;

	if (!is_foreground_main(task))
		return;
	spin_lock_irqsave(&keyio_s_lock, flags);
	if (is_foreground_main(task)) {
		if (observed_tgid != task->tgid) {
			observed_tgid = task->tgid;
			memset(&state, 0, sizeof(state));
		}
		state.s_uid = from_kuid(&init_user_ns, task_uid(task));
		state.s_start_ns = sleeping ? ktime_get_ns() : 0;
	}
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

void keyio_s_task_exit(struct task_struct *task)
{
	unsigned long flags;

	if (!task || !READ_ONCE(observed_tgid))
		return;
	spin_lock_irqsave(&keyio_s_lock, flags);
	if (task->pid == observed_tgid && task->tgid == observed_tgid) {
		observed_tgid = 0;
		memset(&state, 0, sizeof(state));
	} else if (task->pid == state.server_tid && !state.reply) {
		state.binder_uncertain = true;
	}
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

void keyio_s_binder_send(struct binder_transaction *txn)
{
	unsigned long flags;

	if (!is_target_main(current))
		return;
	spin_lock_irqsave(&keyio_s_lock, flags);
	if (is_target_main(current)) {
		/* A single slot cannot safely represent overlapping/nested calls. */
		if (state.txn && state.txn != txn) {
			state.binder_uncertain = true;
		} else {
			state.txn = txn;
			state.txn_start_ns = ktime_get_ns();
			state.binder_seen = true;
		}
	}
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

void keyio_s_binder_reply(struct binder_transaction *txn,
			 struct binder_transaction *reply)
{
	unsigned long flags;

	if (!txn || txn != READ_ONCE(state.txn))
		return;
	spin_lock_irqsave(&keyio_s_lock, flags);
	if (txn == state.txn && state.server_received && current->pid == state.server_tid)
		state.reply = reply;
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

void keyio_s_binder_direct(struct task_struct *server, struct task_struct *from)
{
	unsigned long flags;

	if (!is_target_main(from))
		return;
	spin_lock_irqsave(&keyio_s_lock, flags);
	if (is_target_main(from) && state.txn && !state.reply && !state.server_received)
		state.server_tid = server->pid;
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

void keyio_s_binder_received(struct binder_transaction *txn)
{
	unsigned long flags;

	if (!READ_ONCE(observed_tgid) ||
	    (txn != READ_ONCE(state.txn) && txn != READ_ONCE(state.reply)))
		return;
	spin_lock_irqsave(&keyio_s_lock, flags);
	/* Opaque tokens are compared, never dereferenced or retained as owners. */
	if (txn == state.reply && is_target_main(current)) {
		state.txn = NULL;
		state.reply = NULL;
		state.server_tid = 0;
		state.server_received = false;
	} else if (txn == state.txn && !state.reply && state.server_tid == current->pid &&
		   ktime_get_ns() - state.txn_start_ns <= KEYIO_S_BINDER_MAX_AGE_NS) {
		state.server_received = true;
	}
	spin_unlock_irqrestore(&keyio_s_lock, flags);
}

/* gate_mask: sched, binder, tgid, state UID, fg UID, S interval, binder seen/uncertain, stale txn. */
bool keyio_s_snapshot(uid_t fg_uid, struct keyio_s_snapshot *out)
{
	unsigned long flags;
	u32 gates = 0;
	u64 now;

	spin_lock_irqsave(&keyio_s_lock, flags);
	out->observed_tgid = observed_tgid;
	if (!sched_ready)
		gates |= 1U << 0;
	if (!binder_ready)
		gates |= 1U << 1;
	if (!observed_tgid)
		gates |= 1U << 2;
	if (state.s_uid != fg_uid)
		gates |= 1U << 3;
	if ((u32)smart_io_get_fg_uid() != fg_uid)
		gates |= 1U << 4;
	if (!state.s_start_ns)
		gates |= 1U << 5;
	if (!state.binder_seen)
		gates |= 1U << 6;
	if (state.binder_uncertain)
		gates |= 1U << 7;
	if (state.txn && ktime_get_ns() - state.txn_start_ns >
			 KEYIO_S_BINDER_MAX_AGE_NS)
		gates |= 1U << 8;
	out->gate_mask = gates;
	if (gates)
		goto out_unlock;

	now = ktime_get_ns();
	out->age_us = div_u64(now - state.s_start_ns, NSEC_PER_USEC);
	out->binder_pending = !!state.txn;
	out->binder_server = state.server_received && !state.reply &&
			     current->pid == state.server_tid;
	out->issuer_is_app = current->tgid == observed_tgid;
out_unlock:
	spin_unlock_irqrestore(&keyio_s_lock, flags);
	return gates == 0;
}
