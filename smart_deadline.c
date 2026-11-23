// SPDX-License-Identifier: GPL-2.0
/*
 *  MQ Deadline i/o scheduler - adaptation of the legacy deadline scheduler,
 *  for the blk-mq scheduling framework
 *
 *  Copyright (C) 2016 Jens Axboe <axboe@kernel.dk>
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/init.h>
#include <linux/compiler.h>
#include <linux/ktime.h>
#include <linux/preempt.h>
#include <linux/rbtree.h>
#include <linux/sbitmap.h>
#include <linux/cpumask.h>
#include <linux/workqueue.h>
#include <linux/tracepoint.h>

#include <trace/events/block.h>
#include <trace/hooks/blk.h>

#include <block/elevator.h>
#include <block/blk.h>
#include <block/blk-mq.h>
#include <block/blk-mq-sched.h>

#include "smart_deadline.h"
#include "io_semantics.h"
#include "trace_instance.h"
#include "smart_io_throttle.h"
#include "smart_io_prio_policy.h"

/*
 * See Documentation/block/deadline-iosched.rst
 */
static const int read_expire = HZ / 2;  /* max time before a read is submitted. */
static const int write_expire = 5 * HZ; /* ditto for writes, these limits are SOFT! */
/*
 * Time after which to dispatch lower priority requests even if higher
 * priority requests are pending.
 */
static const int prio_aging_expire = 10 * HZ;
static const int writes_starved = 2;    /* max times reads can starve a write */
static const int fifo_batch = 16;       /* # of sequential requests treated as one
				     by the above parameters. For throughput. */

/*
 * Scheduler-tag admission ladder (nested prefixes, see dd_limit_depth()):
 * writes are limited to dd->async_depth tags, and bios stamped exempt at
 * bio-queue time (VIP/HP hint or IOPRIO_CLASS_RT) ride the whole pool. Gating
 * writes is what blew up main-thread D in the early dispatch-hold experiment,
 * so the write window defaults to the full pool (nr_requests = off).
 */

/*
 * VIP/HP(前台同步读)插入后同步跑一次 hw queue：把 blk-mq 给 elevator 队列安排的
 * 异步派发(kblockd)变成本任务内的内联派发。VIP 默认开启。
 * hp_inline_dispatch 打开时覆盖 VIP 与 HP 两类读请求。
 */
static bool vip_inline_dispatch = true;
module_param(vip_inline_dispatch, bool, 0644);
MODULE_PARM_DESC(vip_inline_dispatch,
		 "Run the hw queue synchronously after inserting a VIP request");

static bool hp_inline_dispatch;
module_param(hp_inline_dispatch, bool, 0644);
MODULE_PARM_DESC(hp_inline_dispatch,
		 "Run the hw queue synchronously after inserting an HP/VIP read request");

/*
 * RT(后台读) 与 BE(写) 之间不做严格优先，按两队头里更老的先发（并列时先写），
 * 两者仍然都在 HP 之下。最初的严格 RT->BE 让写被持续的后台读压到秒级：
 * R64M 实测写 sched P50 28ms、P90 3.4s、56/238 条超过 1s，而按年龄取序后
 * 变成 0 条超过 1s、max 39-207ms。写卡住会牵动写回/checkpoint，主线程在 S 上等，
 * 所以这里宁可与后台读公平分摊，也不让写排在后台读之后。
 */

static bool dd_should_inline_dispatch(const struct request *rq)
{
	u16 ioprio;

	if (!vip_inline_dispatch && !hp_inline_dispatch)
		return false;
	if (req_op((struct request *)rq) != REQ_OP_READ)
		return false;
	ioprio = req_get_ioprio((struct request *)rq);
	if (vip_inline_dispatch && is_vip_ioprio(ioprio))
		return true;
	if (hp_inline_dispatch &&
	    (is_hp_ioprio(ioprio) || is_vip_ioprio(ioprio)))
		return true;
	return false;
}

/*
 * dispatch_mode:
 *   0 = off，沿用 blk-mq 默认的异步派发（kblockd）
 *   非 0 = 把本 elevator 的延迟派发（hctx->run_work）改挂到自己的高优先
 *          workqueue 上执行；不新建 work，保留 core 传入的 delay。
 *          参考 OnePlus wq_dynamic_priority 的 android_vh_blk_mq_delay_run_hw_queue。
 */
static int dispatch_mode;
module_param(dispatch_mode, int, 0644);
MODULE_PARM_DESC(dispatch_mode,
		 "0=off, non-zero=hijack hctx run_work onto smart_io_disp wq");

static struct workqueue_struct *dd_dispatch_wq;
static bool dd_hook_registered;

/* 只作 hctx 归属标记（不分配内存），hctx->sched_data 由 elevator 拥有。 */
static int dd_hctx_marker;

static bool dd_hctx_is_ours(struct blk_mq_hw_ctx *hctx)
{
	return hctx && hctx->sched_data == &dd_hctx_marker;
}

/*
 * blk-mq 只有在内核可抢占、且当前 CPU 属于 hctx->cpumask 时才会真正内联派发；
 * 否则 blk_mq_run_hw_queue(..., false) 也会回落到 kblockd。
 */
static bool dd_can_inline_dispatch(struct blk_mq_hw_ctx *hctx)
{
	if (!in_task() || !preemptible() || !hctx)
		return false;
	return cpumask_test_cpu(raw_smp_processor_id(), hctx->cpumask);
}

/*
 * 核心准备把 hctx 的派发交给 kblockd 时先经过这里：把内核自己的
 * hctx->run_work 改挂到 smart_io_disp，并保留原来的 delay。
 * 不新建 work，pending/去重语义仍由 core 维护；非本 elevator 的队列不动。
 */
static void dd_delay_run_hw_queue_hook(void *data, int cpu,
				       struct blk_mq_hw_ctx *hctx,
				       unsigned long delay, bool *skip)
{
	if (!dispatch_mode || !dd_dispatch_wq || !skip)
		return;
	if (!dd_hctx_is_ours(hctx))
		return;
	mod_delayed_work_on(cpu, dd_dispatch_wq, &hctx->run_work, delay);
	*skip = true;
}

enum dd_data_dir {
	DD_READ		= READ,
	DD_WRITE	= WRITE,
};

enum { DD_DIR_COUNT = 2 };

enum dd_prio {
	DD_HP_PRIO	= 0,
	DD_RT_PRIO	= 1,
	DD_BE_PRIO	= 2,
	DD_PRIO_MAX	= 2,
};

enum { DD_PRIO_COUNT = 3 };

/*
 * I/O statistics per I/O priority. It is fine if these counters overflow.
 * What matters is that these counters are at least as wide as
 * log2(max_outstanding_requests).
 */
struct io_stats_per_prio {
	uint32_t inserted;
	uint32_t merged;
	uint32_t dispatched;
	atomic_t completed;
};

/*
 * Deadline scheduler data per I/O priority (enum dd_prio). Requests are
 * present on both sort_list[] and fifo_list[].
 */
struct dd_per_prio {
	struct list_head dispatch;
	struct rb_root sort_list[DD_DIR_COUNT];
	struct list_head fifo_list[DD_DIR_COUNT];
	struct request *vip_tail[DD_DIR_COUNT];
	/* Position of the most recently dispatched request. */
	sector_t latest_pos[DD_DIR_COUNT];
	struct io_stats_per_prio stats;
};

struct deadline_data {
	/*
	 * run time data
	 */

	struct dd_per_prio per_prio[DD_PRIO_COUNT];
	struct smart_io_tokens tokens;

	/* Data direction of latest dispatched request. */
	enum dd_data_dir last_dir;
	unsigned int batching;		/* number of sequential requests made */
	unsigned int starved;		/* times reads have starved writes */

	/*
	 * settings that change how the i/o scheduler behaves
	 */
	int fifo_expire[DD_DIR_COUNT];
	int fifo_batch;
	int writes_starved;
	int front_merges;
	u32 async_depth;
	int prio_aging_expire;

	spinlock_t lock;
};



/* Maps an I/O priority class to a deadline scheduler priority. */
static const enum dd_prio ioprio_class_to_prio[] = {
	[IOPRIO_CLASS_NONE]	= DD_BE_PRIO,
	[IOPRIO_CLASS_RT]	= DD_RT_PRIO,
	[IOPRIO_CLASS_BE]	= DD_BE_PRIO,
	[IOPRIO_CLASS_IDLE]	= DD_BE_PRIO,
};

static inline struct rb_root *
deadline_rb_root(struct dd_per_prio *per_prio, struct request *rq)
{
	return &per_prio->sort_list[rq_data_dir(rq)];
}

/*
 * Returns the I/O priority class (IOPRIO_CLASS_*) that has been assigned to a
 * request.
 */
static __maybe_unused u8 dd_rq_ioclass(struct request *rq)
{
	return IOPRIO_PRIO_CLASS(req_get_ioprio(rq));
}

/*
 * Return the first request for which blk_rq_pos() >= @pos.
 */
static __maybe_unused inline struct request *deadline_from_pos(struct dd_per_prio *per_prio,
				enum dd_data_dir data_dir, sector_t pos)
{
	struct rb_node *node = per_prio->sort_list[data_dir].rb_node;
	struct request *rq, *res = NULL;

	if (!node)
		return NULL;

	rq = rb_entry_rq(node);
	while (node) {
		rq = rb_entry_rq(node);
		if (blk_rq_pos(rq) >= pos) {
			res = rq;
			node = node->rb_left;
		} else {
			node = node->rb_right;
		}
	}
	return res;
}

static void
deadline_add_rq_rb(struct dd_per_prio *per_prio, struct request *rq)
{
	struct rb_root *root = deadline_rb_root(per_prio, rq);

	elv_rb_add(root, rq);
}

static inline void
deadline_del_rq_rb(struct dd_per_prio *per_prio, struct request *rq)
{
	elv_rb_del(deadline_rb_root(per_prio, rq), rq);
}

/*
 * remove rq from rbtree and fifo.
 */
static void deadline_remove_request(struct request_queue *q,
				    struct dd_per_prio *per_prio,
				    struct request *rq)
{
	enum dd_data_dir data_dir = rq_data_dir(rq);

	if (per_prio->vip_tail[data_dir] == rq) {
		per_prio->vip_tail[data_dir] =
		rq->queuelist.prev == &per_prio->fifo_list[data_dir] ?
			NULL : list_entry(rq->queuelist.prev, struct request,
					  queuelist);
	}
	list_del_init(&rq->queuelist);

	/*
	 * We might not be on the rbtree, if we are doing an insert merge
	 */
	if (!RB_EMPTY_NODE(&rq->rb_node))
		deadline_del_rq_rb(per_prio, rq);

	elv_rqhash_del(q, rq);
	if (q->last_merge == rq)
		q->last_merge = NULL;
}

static void dd_request_merged(struct request_queue *q, struct request *req,
			      enum elv_merge type)
{
	struct dd_per_prio *per_prio = req->elv.priv[0];

	/*
	 * if the merge was a front merge, we need to reposition request
	 */
	if (type == ELEVATOR_FRONT_MERGE) {
		elv_rb_del(deadline_rb_root(per_prio, req), req);
		deadline_add_rq_rb(per_prio, req);
	}
}

/*
 * Callback function that is invoked after @next has been merged into @req.
 */
static void dd_merged_requests(struct request_queue *q, struct request *req,
			       struct request *next)
{
	struct deadline_data *dd = q->elevator->elevator_data;
	struct dd_per_prio *per_prio = next->elv.priv[0];

	lockdep_assert_held(&dd->lock);

	per_prio->stats.merged++;

	/*
	 * if next expires before rq, assign its expire time to rq
	 * and move into next position (next will be deleted) in fifo
	 */
	if (!list_empty(&req->queuelist) && !list_empty(&next->queuelist)) {
		if (time_before((unsigned long)next->fifo_time,
				(unsigned long)req->fifo_time)) {
			struct request **tail = &per_prio->vip_tail[rq_data_dir(next)];

			if (*tail == next)
				*tail = req;
			else if (*tail == req && req->queuelist.prev != &next->queuelist)
				*tail = list_prev_entry(req, queuelist);
			list_move(&req->queuelist, &next->queuelist);
			req->fifo_time = next->fifo_time;
		}
	}

	/*
	 * kill knowledge of next, this one is a goner
	 */
	deadline_remove_request(q, per_prio, next);
}

/*
 * move an entry to dispatch queue
 */
static void
deadline_move_request(struct deadline_data *dd, struct dd_per_prio *per_prio,
		      struct request *rq)
{
	/*
	 * take it off the sort and fifo list
	 */
	deadline_remove_request(rq->q, per_prio, rq);
}

/* Number of requests queued for a given priority level. */
static u32 dd_queued(struct deadline_data *dd, enum dd_prio prio)
{
	const struct io_stats_per_prio *stats = &dd->per_prio[prio].stats;

	lockdep_assert_held(&dd->lock);

	return stats->inserted - atomic_read(&stats->completed);
}

static bool dd_has_work_for_prio(struct dd_per_prio *per_prio)
{
	return !list_empty_careful(&per_prio->dispatch) ||
		!list_empty_careful(&per_prio->fifo_list[DD_READ]) ||
		!list_empty_careful(&per_prio->fifo_list[DD_WRITE]);
}

/*
 * deadline_check_fifo returns true if and only if there are expired requests
 * in the FIFO list. Requires !list_empty(&dd->fifo_list[data_dir]).
 */
static inline bool deadline_check_fifo(struct dd_per_prio *per_prio,
				       enum dd_data_dir data_dir)
{
	struct request *rq = rq_entry_fifo(per_prio->fifo_list[data_dir].next);

	return time_is_before_eq_jiffies((unsigned long)rq->fifo_time);
}

/*
 * For the specified data direction, return the next request to
 * dispatch using arrival ordered lists.
 */
static __maybe_unused struct request *
deadline_fifo_request(struct deadline_data *dd, struct dd_per_prio *per_prio,
		      enum dd_data_dir data_dir)
{
	if (list_empty(&per_prio->fifo_list[data_dir]))
		return NULL;

	return rq_entry_fifo(per_prio->fifo_list[data_dir].next);
}

/*
 * For the specified data direction, return the next request to
 * dispatch using sector position sorted lists.
 */
static __maybe_unused struct request *
deadline_next_request(struct deadline_data *dd, struct dd_per_prio *per_prio,
		      enum dd_data_dir data_dir)
{
	return deadline_from_pos(per_prio, data_dir,
				 per_prio->latest_pos[data_dir]);
}

/*
 * Returns true if and only if @rq started after @latest_start where
 * @latest_start is in jiffies.
 */
static __maybe_unused bool started_after(struct deadline_data *dd, struct request *rq,
			  unsigned long latest_start)
{
	unsigned long start_time = (unsigned long)rq->fifo_time;

	start_time -= dd->fifo_expire[rq_data_dir(rq)];

	return time_after(start_time, latest_start);
}

/*
 * deadline_dispatch_requests selects the best request according to
 * read/write expire, fifo_batch, etc and with a start time <= @latest_start.
 */
/* Caller holds dd->lock. VIPs form a prefix of each FIFO. */
static struct request *dd_hp_fifo_head(struct dd_per_prio *per_prio,
				      enum dd_data_dir dir, bool vip)
{
	struct list_head *head = &per_prio->fifo_list[dir];
	struct request *tail = per_prio->vip_tail[dir];
	struct list_head *node;

	if (vip && !tail)
		return NULL;
	node = !vip && tail ? tail->queuelist.next : head->next;
	return node == head ? NULL : list_entry(node, struct request, queuelist);
}

static struct request *dd_older_head(struct request *read_rq,
				     struct request *write_rq)
{
	if (!read_rq)
		return write_rq;
	if (!write_rq)
		return read_rq;
	return time_before((unsigned long)read_rq->fifo_time,
			   (unsigned long)write_rq->fifo_time) ? read_rq : write_rq;
}

static struct request *dd_peek_hp(struct dd_per_prio *per_prio,
				  bool vip_ok, bool hp_ok)
{
	struct request *rq;

	rq = list_first_entry_or_null(&per_prio->dispatch, struct request,
				      queuelist);
	if (rq && (is_vip_request(rq) ? vip_ok : hp_ok))
		return rq;
	if (vip_ok) {
		rq = dd_older_head(dd_hp_fifo_head(per_prio, DD_READ, true),
				   dd_hp_fifo_head(per_prio, DD_WRITE, true));
		if (rq)
			return rq;
	}
	return hp_ok ? dd_older_head(dd_hp_fifo_head(per_prio, DD_READ, false),
				     dd_hp_fifo_head(per_prio, DD_WRITE, false)) : NULL;
}

static void dd_insert_fifo_request(struct dd_per_prio *per_prio,
					   struct request *rq,
					   enum dd_data_dir data_dir)
{
	struct list_head *head = &per_prio->fifo_list[data_dir];

	if (!is_vip_request(rq)) {
		list_add_tail(&rq->queuelist, head);
		return;
	}

	/* Keep VIP requests ahead of regular HP requests and FIFO within VIP. */
	if (per_prio->vip_tail[data_dir])
		list_add(&rq->queuelist,
			 &per_prio->vip_tail[data_dir]->queuelist);
	else
		list_add(&rq->queuelist, head);
	per_prio->vip_tail[data_dir] = rq;
}

/* Head-inserted requests precede the ordinary FIFO heads. */
static struct request *dd_peek_head(struct dd_per_prio *per_prio)
{
	struct request *rq;

	rq = list_first_entry_or_null(&per_prio->dispatch, struct request,
				      queuelist);
	if (rq)
		return rq;
	return dd_older_head(list_first_entry_or_null(&per_prio->fifo_list[DD_READ],
						     struct request, queuelist),
			     list_first_entry_or_null(&per_prio->fifo_list[DD_WRITE],
						      struct request, queuelist));
}

static struct request *dd_dispatch_request(struct blk_mq_hw_ctx *hctx)
{
	struct deadline_data *dd = hctx->queue->elevator->elevator_data;
	struct dd_per_prio *per_prio = &dd->per_prio[DD_HP_PRIO];
	struct smart_io_tokens *tokens = &dd->tokens;
	enum smart_io_token_class cls;
	unsigned int mask;
	struct request *rq;

	spin_lock(&dd->lock);
	mask = smart_io_tokens_mask(tokens);
	if (mask & (BIT(SMART_IO_TOKEN_VIP) | BIT(SMART_IO_TOKEN_HP)))
		rq = dd_peek_hp(per_prio,
				smart_io_token_available(tokens, SMART_IO_TOKEN_VIP),
				smart_io_token_available(tokens, SMART_IO_TOKEN_HP));
	else
		rq = dd_peek_head(per_prio);
	if (rq) {
		if (mask & (BIT(SMART_IO_TOKEN_VIP) | BIT(SMART_IO_TOKEN_HP)))
			cls = is_vip_request(rq) ? SMART_IO_TOKEN_VIP : SMART_IO_TOKEN_HP;
		else
			goto selected;
	} else {
		struct request *rd = NULL, *wr = NULL;

		if (!(mask & BIT(SMART_IO_TOKEN_RT)) ||
		    smart_io_token_available(tokens, SMART_IO_TOKEN_RT))
			rd = dd_peek_head(&dd->per_prio[DD_RT_PRIO]);
		if (!(mask & BIT(SMART_IO_TOKEN_BE)) ||
		    smart_io_token_available(tokens, SMART_IO_TOKEN_BE))
			wr = dd_peek_head(&dd->per_prio[DD_BE_PRIO]);
		rq = dd_older_head(rd, wr);
		if (!rq)
			goto unlock;
		cls = rq == rd ? SMART_IO_TOKEN_RT : SMART_IO_TOKEN_BE;
		per_prio = &dd->per_prio[rq == rd ? DD_RT_PRIO : DD_BE_PRIO];
	}
	if (mask & BIT(cls))
		smart_io_token_take(tokens, rq, cls);
selected:
	deadline_move_request(dd, per_prio, rq);
	per_prio->stats.dispatched++;
	rq->rq_flags |= RQF_STARTED;
unlock:
	spin_unlock(&dd->lock);
	return rq;
}

/*
 * 'depth' is a number in the range 1..INT_MAX representing a number of
 * requests. Scale it with a factor (1 << bt->sb.shift) / q->nr_requests since
 * 1..(1 << bt->sb.shift) is the range expected by sbitmap_get_shallow().
 * Values larger than q->nr_requests have the same effect as q->nr_requests.
 */
static int dd_to_word_depth(struct blk_mq_hw_ctx *hctx, unsigned int qdepth)
{
	struct sbitmap_queue *bt = &hctx->sched_tags->bitmap_tags;
	const unsigned int nrr = hctx->queue->nr_requests;

	return ((qdepth << bt->sb.shift) + nrr - 1) / nrr;
}

/*
 * Admission window on the scheduler-tag pool for writes (dd->async_depth).
 * sbitmap only honours a per-word prefix, so the write window is normalised by
 * dd_to_word_depth(); a window of 0 or >= nr_requests disables it. Bios stamped
 * exempt at bio-queue time (VIP/HP hint or IOPRIO_CLASS_RT) ride the whole pool.
 * The exemption is a blk_opf bit and not an ioprio test because blk-mq has not
 * copied bi_ioprio into the request when this hook runs. blk-mq skips
 * limit_depth for FLUSH and passthrough, so those are exempt by construction,
 * and requests taken off the plug's cached list never reach here (their tag was
 * already allocated by the bio that filled the cache).
 */
static void dd_limit_depth(blk_opf_t opf, struct blk_mq_alloc_data *data)
{
	struct deadline_data *dd = data->q->elevator->elevator_data;

	if (!op_is_write(opf))
		return;
	if (opf & SMART_IO_OPF_SCHED_EXEMPT)
		return;
	if (!dd->async_depth || dd->async_depth >= data->q->nr_requests)
		return;

	data->shallow_depth = dd_to_word_depth(data->hctx, dd->async_depth);
}

/* Called by blk_mq_update_nr_requests(). */
static void dd_depth_updated(struct blk_mq_hw_ctx *hctx)
{
	struct request_queue *q = hctx->queue;
	struct deadline_data *dd = q->elevator->elevator_data;
	struct blk_mq_tags *tags = hctx->sched_tags;

	/* async_depth is the write window of the admission ladder (see
	 * dd_limit_depth). Full pool by default, which disables it. */
	dd->async_depth = q->nr_requests;

	sbitmap_queue_min_shallow_depth(&tags->bitmap_tags, 1);
}

/* Called by blk_mq_init_hctx() and blk_mq_init_sched(). */
static int dd_init_hctx(struct blk_mq_hw_ctx *hctx, unsigned int hctx_idx)
{
	hctx->sched_data = &dd_hctx_marker;

	dd_depth_updated(hctx);
	return 0;
}

static void dd_exit_hctx(struct blk_mq_hw_ctx *hctx, unsigned int hctx_idx)
{
	if (hctx->sched_data == &dd_hctx_marker)
		hctx->sched_data = NULL;
}

static void dd_exit_sched(struct elevator_queue *e)
{
	struct deadline_data *dd = e->elevator_data;
	enum dd_prio prio;

	smart_io_tokens_exit(&dd->tokens);

	for (prio = 0; prio <= DD_PRIO_MAX; prio++) {
		struct dd_per_prio *per_prio = &dd->per_prio[prio];
		const struct io_stats_per_prio *stats = &per_prio->stats;
		uint32_t queued;

		WARN_ON_ONCE(!list_empty(&per_prio->fifo_list[DD_READ]));
		WARN_ON_ONCE(!list_empty(&per_prio->fifo_list[DD_WRITE]));

		spin_lock(&dd->lock);
		queued = dd_queued(dd, prio);
		spin_unlock(&dd->lock);

		WARN_ONCE(queued != 0,
			  "statistics for priority %d: i %u m %u d %u c %u\n",
			  prio, stats->inserted, stats->merged,
			  stats->dispatched, atomic_read(&stats->completed));
	}

	kfree(dd);
}

/*
 * initialize elevator private data (deadline_data).
 */
static int dd_init_sched(struct request_queue *q, struct elevator_type *e)
{
	struct deadline_data *dd;
	struct elevator_queue *eq;
	enum dd_prio prio;
	int ret = -ENOMEM;

	eq = elevator_alloc(q, e);
	if (!eq)
		return ret;

	dd = kzalloc_node(sizeof(*dd), GFP_KERNEL, q->node);
	if (!dd)
		goto put_eq;

	eq->elevator_data = dd;

	for (prio = 0; prio <= DD_PRIO_MAX; prio++) {
		struct dd_per_prio *per_prio = &dd->per_prio[prio];

		INIT_LIST_HEAD(&per_prio->dispatch);
		INIT_LIST_HEAD(&per_prio->fifo_list[DD_READ]);
		INIT_LIST_HEAD(&per_prio->fifo_list[DD_WRITE]);
		per_prio->sort_list[DD_READ] = RB_ROOT;
		per_prio->sort_list[DD_WRITE] = RB_ROOT;
	}
	dd->fifo_expire[DD_READ] = read_expire;
	dd->fifo_expire[DD_WRITE] = write_expire;
	dd->writes_starved = writes_starved;
	dd->front_merges = 1;
	dd->last_dir = DD_WRITE;
	dd->fifo_batch = fifo_batch;
	dd->prio_aging_expire = prio_aging_expire;
	spin_lock_init(&dd->lock);

	/* We dispatch from request queue wide instead of hw queue */
	blk_queue_flag_set(QUEUE_FLAG_SQ_SCHED, q);

	q->elevator = eq;
	smart_io_tokens_init(&dd->tokens, q, &dd->lock);
	return 0;

put_eq:
	kobject_put(&eq->kobj);
	return ret;
}

/*
 * Try to merge @bio into an existing request. If @bio has been merged into
 * an existing request, store the pointer to that request into *@rq.
 */
static int dd_request_merge(struct request_queue *q, struct request **rq,
			    struct bio *bio)
{
	struct deadline_data *dd = q->elevator->elevator_data;
	const enum dd_prio prio = (enum dd_prio)
		smart_io_throttle_select_bio_queue(bio);
	struct dd_per_prio *per_prio = &dd->per_prio[prio];
	sector_t sector = bio_end_sector(bio);
	struct request *__rq;

	if (!dd->front_merges)
		return ELEVATOR_NO_MERGE;

	__rq = elv_rb_find(&per_prio->sort_list[bio_data_dir(bio)], sector);
	if (__rq) {
		BUG_ON(sector != blk_rq_pos(__rq));

		if (elv_bio_merge_ok(__rq, bio)) {
			*rq = __rq;
			if (blk_discard_mergable(__rq))
				return ELEVATOR_DISCARD_MERGE;
			return ELEVATOR_FRONT_MERGE;
		}
	}

	return ELEVATOR_NO_MERGE;
}

/*
 * Attempt to merge a bio into an existing request. This function is called
 * before @bio is associated with a request.
 */
static bool dd_bio_merge(struct request_queue *q, struct bio *bio,
		unsigned int nr_segs)
{
	struct deadline_data *dd = q->elevator->elevator_data;
	struct request *free = NULL;
	bool ret;

	spin_lock(&dd->lock);
	ret = blk_mq_sched_try_merge(q, bio, nr_segs, &free);
	spin_unlock(&dd->lock);

	if (free)
		blk_mq_free_request(free);

	return ret;
}

/*
 * add rq to rbtree and fifo
 */
static void dd_insert_request(struct blk_mq_hw_ctx *hctx, struct request *rq,
			      blk_insert_t flags, struct list_head *free)
{
	struct request_queue *q = hctx->queue;
	struct deadline_data *dd = q->elevator->elevator_data;
	const enum dd_data_dir data_dir = rq_data_dir(rq);
	struct dd_per_prio *per_prio;
	enum dd_prio prio;
	int keyio_sample;

	lockdep_assert_held(&dd->lock);

	/* Must run before the queue class is latched below. */
	keyio_sample = smart_io_keyio_decide(rq);
	prio = (enum dd_prio)smart_io_throttle_select_queue(rq);
	per_prio = &dd->per_prio[prio];
	if (!rq->elv.priv[0])
		per_prio->stats.inserted++;
	rq->elv.priv[0] = per_prio;

	if (blk_mq_sched_try_insert_merge(q, rq, free)) {
		if (keyio_sample)
			smart_io_raw_emit("keyio_s_merge: seq=%d rq=%p\n", keyio_sample, rq);
		return;
	}

	trace_block_rq_insert(rq);

	if (flags & BLK_MQ_INSERT_AT_HEAD) {
		list_add(&rq->queuelist, &per_prio->dispatch);
		rq->fifo_time = jiffies;
	} else {
		deadline_add_rq_rb(per_prio, rq);

		if (rq_mergeable(rq)) {
			elv_rqhash_add(q, rq);
			if (!q->last_merge)
				q->last_merge = rq;
		}

		/*
		 * set expire time and add to fifo list
		 */
		/* Keep arrival time for FIFO ordering; deadline expiry is disabled. */
		rq->fifo_time = jiffies;
		dd_insert_fifo_request(per_prio, rq, data_dir);
	}
}

/*
 * Called from blk_mq_insert_request() or blk_mq_dispatch_plug_list().
 */
static void dd_insert_requests(struct blk_mq_hw_ctx *hctx,
			       struct list_head *list,
			       blk_insert_t flags)
{
	struct request_queue *q = hctx->queue;
	struct deadline_data *dd = q->elevator->elevator_data;
	LIST_HEAD(free);
	bool inserted_inline = false, wake = false;

	spin_lock(&dd->lock);
	while (!list_empty(list)) {
		struct request *rq;

		rq = list_first_entry(list, struct request, queuelist);
		list_del_init(&rq->queuelist);
		/* Driver retries that bypass this callback keep their token. */
		wake |= smart_io_token_put(&dd->tokens, rq);
		if (dd_should_inline_dispatch(rq))
			inserted_inline = true;
		dd_insert_request(hctx, rq, flags, &free);
	}
	spin_unlock(&dd->lock);

	blk_mq_free_requests(&free);

	/*
	 * BLOCKING 队列派发会取 SRCU（可能睡眠），只能在内核可抢占的进程上下文里
	 * 同步执行；且只有当前 CPU 属于 hctx->cpumask 时 blk-mq 才真正内联派发。
	 * 否则保持 blk-mq 原有的异步派发（dispatch_mode 打开时由 vendor hook 改挂
	 * 到 smart_io_disp 上执行）。
	 */
	if (inserted_inline && dd_can_inline_dispatch(hctx))
		blk_mq_run_hw_queue(hctx, false);
	if (wake)
		blk_mq_run_hw_queues(q, true);
}

/* Callback from inside blk_mq_rq_ctx_init(). */
static void dd_prepare_request(struct request *rq)
{
	rq->elv.priv[0] = NULL;
	rq->elv.priv[1] = NULL;
}

/*
 * Callback from inside blk_mq_free_request().
 */
static void dd_finish_request(struct request *rq)
{
	struct dd_per_prio *per_prio = rq->elv.priv[0];
	struct deadline_data *dd = rq->q->elevator->elevator_data;

	if (smart_io_token_put(&dd->tokens, rq))
		blk_mq_run_hw_queues(rq->q, true);

	/*
	 * The block layer core may call dd_finish_request() without having
	 * called dd_insert_requests(). Skip requests that bypassed I/O
	 * scheduling. See also blk_mq_request_bypass_insert().
	 */
	if (per_prio)
		atomic_inc(&per_prio->stats.completed);
	rq->elv.priv[0] = NULL;
}

static bool dd_has_work(struct blk_mq_hw_ctx *hctx)
{
	struct deadline_data *dd = hctx->queue->elevator->elevator_data;
	const unsigned int mask = smart_io_tokens_mask(&dd->tokens);
	struct dd_per_prio *hp = &dd->per_prio[DD_HP_PRIO];

	if (dd_has_work_for_prio(hp)) {
		bool ready;

		if (!(mask & (BIT(SMART_IO_TOKEN_VIP) | BIT(SMART_IO_TOKEN_HP))))
			return true;
		/* The hint may be called while the queue lock is busy. */
		if (!spin_trylock(&dd->lock))
			return true;
		ready = dd_peek_hp(hp,
			smart_io_token_available(&dd->tokens, SMART_IO_TOKEN_VIP),
			smart_io_token_available(&dd->tokens, SMART_IO_TOKEN_HP)) != NULL;
		spin_unlock(&dd->lock);
		if (ready)
			return true;
	}
	return (dd_has_work_for_prio(&dd->per_prio[DD_RT_PRIO]) &&
		(!(mask & BIT(SMART_IO_TOKEN_RT)) ||
		 smart_io_token_available(&dd->tokens, SMART_IO_TOKEN_RT))) ||
	       (dd_has_work_for_prio(&dd->per_prio[DD_BE_PRIO]) &&
		(!(mask & BIT(SMART_IO_TOKEN_BE)) ||
		 smart_io_token_available(&dd->tokens, SMART_IO_TOKEN_BE)));
}

/*
 * sysfs parts below
 */
#define SHOW_INT(__FUNC, __VAR)						\
static ssize_t __FUNC(struct elevator_queue *e, char *page)		\
{									\
	struct deadline_data *dd = e->elevator_data;			\
									\
	return sysfs_emit(page, "%d\n", __VAR);				\
}
#define SHOW_JIFFIES(__FUNC, __VAR) SHOW_INT(__FUNC, jiffies_to_msecs(__VAR))
SHOW_JIFFIES(deadline_read_expire_show, dd->fifo_expire[DD_READ]);
SHOW_JIFFIES(deadline_write_expire_show, dd->fifo_expire[DD_WRITE]);
SHOW_JIFFIES(deadline_prio_aging_expire_show, dd->prio_aging_expire);
SHOW_INT(deadline_writes_starved_show, dd->writes_starved);
SHOW_INT(deadline_front_merges_show, dd->front_merges);
SHOW_INT(deadline_async_depth_show, dd->async_depth);
SHOW_INT(deadline_fifo_batch_show, dd->fifo_batch);
#undef SHOW_INT
#undef SHOW_JIFFIES

#define STORE_FUNCTION(__FUNC, __PTR, MIN, MAX, __CONV)			\
static ssize_t __FUNC(struct elevator_queue *e, const char *page, size_t count)	\
{									\
	struct deadline_data *dd = e->elevator_data;			\
	int __data, __ret;						\
									\
	__ret = kstrtoint(page, 0, &__data);				\
	if (__ret < 0)							\
		return __ret;						\
	if (__data < (MIN))						\
		__data = (MIN);						\
	else if (__data > (MAX))					\
		__data = (MAX);						\
	*(__PTR) = __CONV(__data);					\
	return count;							\
}
#define STORE_INT(__FUNC, __PTR, MIN, MAX)				\
	STORE_FUNCTION(__FUNC, __PTR, MIN, MAX, (int))
#define STORE_JIFFIES(__FUNC, __PTR, MIN, MAX)				\
	STORE_FUNCTION(__FUNC, __PTR, MIN, MAX, msecs_to_jiffies)
STORE_JIFFIES(deadline_read_expire_store, &dd->fifo_expire[DD_READ], 0, INT_MAX);
STORE_JIFFIES(deadline_write_expire_store, &dd->fifo_expire[DD_WRITE], 0, INT_MAX);
STORE_JIFFIES(deadline_prio_aging_expire_store, &dd->prio_aging_expire, 0, INT_MAX);
STORE_INT(deadline_writes_starved_store, &dd->writes_starved, INT_MIN, INT_MAX);
STORE_INT(deadline_front_merges_store, &dd->front_merges, 0, 1);
STORE_INT(deadline_async_depth_store, &dd->async_depth, 1, INT_MAX);
STORE_INT(deadline_fifo_batch_store, &dd->fifo_batch, 0, INT_MAX);
#undef STORE_FUNCTION
#undef STORE_INT
#undef STORE_JIFFIES

#define DD_ATTR(name) \
	__ATTR(name, 0644, deadline_##name##_show, deadline_##name##_store)

static struct elv_fs_entry deadline_attrs[] = {
	DD_ATTR(read_expire),
	DD_ATTR(write_expire),
	DD_ATTR(writes_starved),
	DD_ATTR(front_merges),
	DD_ATTR(async_depth),
	DD_ATTR(fifo_batch),
	DD_ATTR(prio_aging_expire),
	__ATTR_NULL
};

static struct elevator_type smart_deadline_elevator = {
	.ops = {
		.depth_updated		= dd_depth_updated,
		.limit_depth		= dd_limit_depth,
		.insert_requests	= dd_insert_requests,
		.dispatch_request	= dd_dispatch_request,
		.prepare_request	= dd_prepare_request,
		.finish_request		= dd_finish_request,
		.next_request		= elv_rb_latter_request,
		.former_request		= elv_rb_former_request,
		.bio_merge		= dd_bio_merge,
		.request_merge		= dd_request_merge,
		.requests_merged	= dd_merged_requests,
		.request_merged		= dd_request_merged,
		.has_work		= dd_has_work,
		.init_sched		= dd_init_sched,
		.exit_sched		= dd_exit_sched,
		.init_hctx		= dd_init_hctx,
		.exit_hctx		= dd_exit_hctx,
	},

	.elevator_attrs = deadline_attrs,
	.elevator_name = "smart-deadline",
	.elevator_alias = "smart-deadline",
	.elevator_owner = THIS_MODULE,
};
MODULE_ALIAS("smart-deadline-iosched");

bool smart_deadline_rq_is_foreground(const struct request *rq)
{
	struct elevator_queue *elevator;

	if (!rq || !rq->q)
		return false;

	elevator = READ_ONCE(rq->q->elevator);
	if (!elevator || READ_ONCE(elevator->type) != &smart_deadline_elevator)
		return false;

	return smart_io_throttle_select_queue(rq) == SMART_IO_QUEUE_HP;
}

int smart_deadline_init(void)
{
	int ret;

	dd_dispatch_wq = alloc_workqueue("smart_io_disp",
					 WQ_MEM_RECLAIM | WQ_HIGHPRI, 0);
	if (!dd_dispatch_wq)
		return -ENOMEM;

	ret = register_trace_android_vh_blk_mq_delay_run_hw_queue(
		dd_delay_run_hw_queue_hook, NULL);
	if (ret) {
		pr_warn("smart_io_sched: register delay-run hook failed: %d\n", ret);
	} else {
		dd_hook_registered = true;
	}

	ret = elv_register(&smart_deadline_elevator);
	if (ret) {
		if (dd_hook_registered) {
			unregister_trace_android_vh_blk_mq_delay_run_hw_queue(
				dd_delay_run_hw_queue_hook, NULL);
			tracepoint_synchronize_unregister();
			dd_hook_registered = false;
		}
		destroy_workqueue(dd_dispatch_wq);
		dd_dispatch_wq = NULL;
	}
	return ret;
}

void smart_deadline_exit(void)
{
	elv_unregister(&smart_deadline_elevator);

	if (dd_hook_registered) {
		unregister_trace_android_vh_blk_mq_delay_run_hw_queue(
			dd_delay_run_hw_queue_hook, NULL);
		tracepoint_synchronize_unregister();
		dd_hook_registered = false;
	}
	if (dd_dispatch_wq) {
		destroy_workqueue(dd_dispatch_wq);
		dd_dispatch_wq = NULL;
	}
}
