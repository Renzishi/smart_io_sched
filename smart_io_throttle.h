/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SMART_IO_THROTTLE_H
#define SMART_IO_THROTTLE_H

#include <linux/atomic.h>
#include <linux/blk-mq.h>
#include <linux/list.h>
#include <linux/spinlock.h>

struct seq_file;

enum smart_io_queue_class {
	SMART_IO_QUEUE_HP,
	SMART_IO_QUEUE_RT,
	SMART_IO_QUEUE_BE,
	SMART_IO_QUEUE_COUNT,
};

enum smart_io_token_class {
	SMART_IO_TOKEN_VIP,
	SMART_IO_TOKEN_HP,
	SMART_IO_TOKEN_RT,
	SMART_IO_TOKEN_BE,
	SMART_IO_TOKEN_COUNT,
};

struct smart_io_tokens {
	struct list_head node;
	struct request_queue *q;
	spinlock_t *dispatch_lock;
	unsigned int mask;
	u32 caps[SMART_IO_TOKEN_COUNT];
	atomic_t used[SMART_IO_TOKEN_COUNT];
};

void smart_io_tokens_init(struct smart_io_tokens *tokens, struct request_queue *q,
			  spinlock_t *dispatch_lock);
void smart_io_tokens_exit(struct smart_io_tokens *tokens);
static inline unsigned int smart_io_tokens_mask(const struct smart_io_tokens *tokens)
{
	return READ_ONCE(tokens->mask);
}
bool smart_io_token_available(const struct smart_io_tokens *tokens,
			      enum smart_io_token_class cls);
void smart_io_token_take(struct smart_io_tokens *tokens, struct request *rq,
			 enum smart_io_token_class cls);
bool smart_io_token_put(struct smart_io_tokens *tokens, struct request *rq);

int smart_io_throttle_set_enabled(bool enabled);
bool smart_io_throttle_get_enabled(void);
int smart_io_throttle_set_queue_tokens(u32 vip, u32 hp, u32 rt, u32 be);
void smart_io_throttle_get_queue_tokens(u32 *vip, u32 *hp, u32 *rt, u32 *be);
void smart_io_tokens_show(struct seq_file *m);

enum smart_io_queue_class smart_io_throttle_select_queue(const struct request *rq);
enum smart_io_queue_class smart_io_throttle_select_bio_queue(const struct bio *bio);

#endif
