/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SMART_IO_KEYIO_S_STATE_H
#define SMART_IO_KEYIO_S_STATE_H

#include <linux/types.h>

struct binder_transaction;
struct task_struct;

struct keyio_s_snapshot {
	u64 age_us;
	u32 gate_mask;
	int observed_tgid;
	bool binder_server;
	bool binder_pending;
	bool issuer_is_app;
};

void keyio_s_reset(void);
void keyio_s_sched_ready(bool ready);
void keyio_s_binder_ready(bool ready);
void keyio_s_main_event(struct task_struct *task, bool sleeping);
void keyio_s_task_exit(struct task_struct *task);
void keyio_s_binder_send(struct binder_transaction *txn);
void keyio_s_binder_reply(struct binder_transaction *txn,
			 struct binder_transaction *reply);
void keyio_s_binder_direct(struct task_struct *server, struct task_struct *from);
void keyio_s_binder_received(struct binder_transaction *txn);
bool keyio_s_snapshot(uid_t fg_uid, struct keyio_s_snapshot *out);

#endif
