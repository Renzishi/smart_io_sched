/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/bitops.h>
#include <linux/ioprio.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>

#include "smart_io_prio_policy.h"
#include "smart_io_throttle.h"

static DEFINE_MUTEX(token_config_lock);
static LIST_HEAD(token_queues);
static bool token_enabled;
static u32 token_caps[SMART_IO_TOKEN_COUNT];

/* Serialize publication with dispatch. The limit check and reservation must
 * see the same configuration, including during a disable/re-enable.
 */
static void smart_io_tokens_update(struct smart_io_tokens *tokens)
{
	unsigned int mask = 0;
	int i;

	spin_lock(tokens->dispatch_lock);
	for (i = 0; i < SMART_IO_TOKEN_COUNT; i++) {
		WRITE_ONCE(tokens->caps[i], token_caps[i]);
		if (token_enabled && token_caps[i])
			mask |= BIT(i);
	}
	smp_store_release(&tokens->mask, mask);
	spin_unlock(tokens->dispatch_lock);
}

void smart_io_tokens_init(struct smart_io_tokens *tokens, struct request_queue *q,
			  spinlock_t *dispatch_lock)
{
	int i;

	tokens->q = q;
	tokens->dispatch_lock = dispatch_lock;
	for (i = 0; i < SMART_IO_TOKEN_COUNT; i++)
		atomic_set(&tokens->used[i], 0);
	mutex_lock(&token_config_lock);
	smart_io_tokens_update(tokens);
	list_add_tail(&tokens->node, &token_queues);
	mutex_unlock(&token_config_lock);
}

void smart_io_tokens_exit(struct smart_io_tokens *tokens)
{
	int i;

	mutex_lock(&token_config_lock);
	list_del(&tokens->node);
	mutex_unlock(&token_config_lock);
	for (i = 0; i < SMART_IO_TOKEN_COUNT; i++)
		WARN_ON_ONCE(atomic_read(&tokens->used[i]));
}

bool smart_io_token_available(const struct smart_io_tokens *tokens,
			      enum smart_io_token_class cls)
{
	u32 cap = READ_ONCE(tokens->caps[cls]);

	return !cap || atomic_read(&tokens->used[cls]) < cap;
}

/* Only dispatch takes a token, under the scheduler's queue-wide lock. */
void smart_io_token_take(struct smart_io_tokens *tokens, struct request *rq,
			 enum smart_io_token_class cls)
{
	atomic_inc(&tokens->used[cls]);
	WRITE_ONCE(rq->elv.priv[1], &tokens->used[cls]);
}

bool smart_io_token_put(struct smart_io_tokens *tokens, struct request *rq)
{
	atomic_t *slot = READ_ONCE(rq->elv.priv[1]);
	u32 cap;
	int used;

	if (!slot)
		return false;
	slot = xchg(&rq->elv.priv[1], NULL);
	if (!slot)
		return false;
	used = atomic_dec_return(slot);
	cap = READ_ONCE(tokens->caps[slot - tokens->used]);
	return cap && used == cap - 1;
}

/* New limits require drained queues. Disable never drops old reservations;
 * their owners still return them on reinsertion or final release.
 */
int smart_io_throttle_set_enabled(bool enabled)
{
	struct smart_io_tokens *tokens;
	mutex_lock(&token_config_lock);
	if (enabled == token_enabled)
		goto out;
	WRITE_ONCE(token_enabled, enabled);
	list_for_each_entry(tokens, &token_queues, node) {
		smart_io_tokens_update(tokens);
		if (!enabled)
			blk_mq_run_hw_queues(tokens->q, true);
	}
out:
	mutex_unlock(&token_config_lock);
	return 0;
}

bool smart_io_throttle_get_enabled(void)
{
	return READ_ONCE(token_enabled);
}

int smart_io_throttle_set_queue_tokens(u32 vip, u32 hp, u32 rt, u32 be)
{
	u32 cap[] = { vip, hp, rt, be };
	int i, ret = 0;

	for (i = 0; i < SMART_IO_TOKEN_COUNT; i++)
		if (cap[i] > INT_MAX)
			return -EINVAL;

	mutex_lock(&token_config_lock);
	if (token_enabled) {
		ret = -EBUSY;
		goto out;
	}
	for (i = 0; i < SMART_IO_TOKEN_COUNT; i++)
		WRITE_ONCE(token_caps[i], cap[i]);
out:
	mutex_unlock(&token_config_lock);
	return ret;
}

void smart_io_throttle_get_queue_tokens(u32 *vip, u32 *hp, u32 *rt, u32 *be)
{
	mutex_lock(&token_config_lock);
	*vip = token_caps[SMART_IO_TOKEN_VIP];
	*hp = token_caps[SMART_IO_TOKEN_HP];
	*rt = token_caps[SMART_IO_TOKEN_RT];
	*be = token_caps[SMART_IO_TOKEN_BE];
	mutex_unlock(&token_config_lock);
}

void smart_io_tokens_show(struct seq_file *m)
{
	struct smart_io_tokens *tokens;

	mutex_lock(&token_config_lock);
	seq_printf(m, "io_throttle enabled:%u queue_tokens:%u/%u/%u/%u\n",
		   token_enabled, token_caps[0], token_caps[1], token_caps[2],
		   token_caps[3]);
	list_for_each_entry(tokens, &token_queues, node)
		seq_printf(m, "io_throttle_depth dev:%s reserved:%d/%d/%d/%d\n",
			   tokens->q->disk ? tokens->q->disk->disk_name : "unknown",
			   atomic_read(&tokens->used[0]),
			   atomic_read(&tokens->used[1]),
			   atomic_read(&tokens->used[2]),
			   atomic_read(&tokens->used[3]));
	mutex_unlock(&token_config_lock);
}

/* HP is preserved for explicitly marked writes; all other writes use BE. */
static enum smart_io_queue_class queue_for_ioprio(u16 ioprio, unsigned int op,
						bool bio)
{
	if (op_is_write(op))
		return is_hp_ioprio(ioprio) ? SMART_IO_QUEUE_HP : SMART_IO_QUEUE_BE;
	if (is_hp_ioprio(ioprio) || is_vip_ioprio(ioprio) ||
	    (bio && has_smart_ioprio_hint(ioprio)) ||
	    IOPRIO_PRIO_CLASS(ioprio) == IOPRIO_CLASS_RT)
		return SMART_IO_QUEUE_HP;
	return SMART_IO_QUEUE_RT;
}

enum smart_io_queue_class smart_io_throttle_select_queue(const struct request *rq)
{
	return rq ? queue_for_ioprio(req_get_ioprio((struct request *)rq),
				     req_op(rq), false) : SMART_IO_QUEUE_BE;
}

enum smart_io_queue_class smart_io_throttle_select_bio_queue(const struct bio *bio)
{
	return bio ? queue_for_ioprio(bio->bi_ioprio, bio_op(bio), true) :
		SMART_IO_QUEUE_BE;
}
