#ifndef _KERNEL_SCHED_PDS_H
#define _KERNEL_SCHED_PDS_H

#define ALT_SCHED_NAME "PDS"

static const u64 RT_MASK = ((1ULL << MIN_SCHED_NORMAL_PRIO) - 1);

#define SCHED_NORMAL_PRIO_NUM	(32)
#define SCHED_EDGE_DELTA	(SCHED_NORMAL_PRIO_NUM - NICE_WIDTH / 2)

/* PDS assume SCHED_NORMAL_PRIO_NUM is power of 2 */
#define SCHED_NORMAL_PRIO_MOD(x)	((x) & (SCHED_NORMAL_PRIO_NUM - 1))

/* default time slice 4ms -> shift 22, 2 time slice slots -> shift 23 */
static const int sched_timeslice_shift = 23;
static const int sched_boost_shift = 21;
DECLARE_STATIC_KEY_MAYBE(CONFIG_SCHED_PDS_SLEEP_CREDIT, sched_pds_sleep_credit);

#define SCHED_NICE_DELTA(p)	(((p)->static_prio - (MAX_PRIO - NICE_WIDTH)) / 2)

/*
 * Common interfaces
 */
static inline int
task_sched_prio_normal(const struct task_struct *p, const struct rq *rq)
{
	u64 sched_dl = max(p->deadline, rq->time_edge);

#ifdef ALT_SCHED_DEBUG
	if (WARN_ONCE(sched_dl - rq->time_edge > SCHED_NORMAL_PRIO_NUM - 1,
		      "pds: task_sched_prio_normal() delta %lld\n", sched_dl - rq->time_edge))
		return SCHED_NORMAL_PRIO_NUM - 1;
#endif

	return sched_dl - rq->time_edge;
}

static inline int task_sched_prio(const struct task_struct *p)
{
	return (p->prio < MIN_NORMAL_PRIO) ? (p->prio >> 2) :
		MIN_SCHED_NORMAL_PRIO + task_sched_prio_normal(p, task_rq(p));
}

#define TASK_SCHED_PRIO_IDX(p, rq, idx, prio)							\
	if (p->prio < MIN_NORMAL_PRIO) {							\
		prio = p->prio >> 2;								\
		idx = prio;									\
	} else {										\
		u64 sched_dl = max(p->deadline, rq->time_edge);					\
		prio = MIN_SCHED_NORMAL_PRIO + sched_dl - rq->time_edge;			\
		idx = MIN_SCHED_NORMAL_PRIO + SCHED_NORMAL_PRIO_MOD(sched_dl);			\
	}

static_assert(MIN_SCHED_NORMAL_PRIO + SCHED_NORMAL_PRIO_NUM == IDLE_TASK_SCHED_PRIO);

static inline int sched_prio2idx(int sched_prio, struct rq *rq)
{
	return ((unsigned int)(sched_prio - MIN_SCHED_NORMAL_PRIO) < SCHED_NORMAL_PRIO_NUM) ?
		MIN_SCHED_NORMAL_PRIO + SCHED_NORMAL_PRIO_MOD(sched_prio + rq->time_edge) :
		sched_prio;
}

static inline int sched_idx2prio(int sched_idx, struct rq *rq)
{
	return (sched_idx < MIN_SCHED_NORMAL_PRIO) ?
		sched_idx :
		MIN_SCHED_NORMAL_PRIO + SCHED_NORMAL_PRIO_MOD(sched_idx - rq->time_edge);
}

static inline int sched_rq_prio_idx(struct rq *rq)
{
	return rq->prio_idx;
}

static inline void sched_rq_set_prio(struct rq *rq, int prio)
{
	rq->prio = prio;
	rq->prio_idx = sched_prio2idx(prio, rq);
}

static inline int task_running_nice(struct task_struct *p)
{
	return (p->prio > DEFAULT_PRIO);
}

static noinline __maybe_unused void
sched_rq_time_edge_advance(struct rq *rq, u64 old, u64 now)
{
	struct list_head head;
	u64 prio, delta;
	DECLARE_BITMAP(normal, SCHED_QUEUE_BITS);

	rq->time_edge = now;
	delta = min_t(u64, SCHED_NORMAL_PRIO_NUM, now - old);
	INIT_LIST_HEAD(&head);

	prio = MIN_SCHED_NORMAL_PRIO;
	for_each_set_bit_from(prio, rq->queue.bitmap, MIN_SCHED_NORMAL_PRIO + delta)
		list_splice_tail_init(rq->queue.heads + MIN_SCHED_NORMAL_PRIO +
				      SCHED_NORMAL_PRIO_MOD(prio + old), &head);

	bitmap_shift_right(normal, rq->queue.bitmap, delta, SCHED_QUEUE_BITS);
	if (!list_empty(&head)) {
		u64 idx = MIN_SCHED_NORMAL_PRIO + SCHED_NORMAL_PRIO_MOD(now);

		__list_splice(&head, rq->queue.heads + idx, rq->queue.heads[idx].next);
		__set_bit(MIN_SCHED_NORMAL_PRIO, normal);
	}
	bitmap_replace(rq->queue.bitmap, normal, rq->queue.bitmap,
		       (const unsigned long *)&RT_MASK, SCHED_QUEUE_BITS);

	if (rq->prio < MIN_SCHED_NORMAL_PRIO || IDLE_TASK_SCHED_PRIO == rq->prio)
		return;

	sched_rq_set_prio(rq, max_t(u64, MIN_SCHED_NORMAL_PRIO, rq->prio - delta));
}

static inline void sched_update_rq_clock(struct rq *rq)
{
	u64 old = rq->time_edge;
	u64 now = rq->clock >> sched_timeslice_shift;

	if (likely(now == old))
		return;

	sched_rq_time_edge_advance(rq, old, now);
}

static inline void sched_task_deadline_reset(struct task_struct *p, const struct rq *rq)
{
	p->sleep_credit = 0;
	if (p->prio >= MIN_NORMAL_PRIO)
		p->deadline = rq->time_edge + SCHED_EDGE_DELTA + SCHED_NICE_DELTA(p);
}

static inline bool sched_task_used_slice(const struct task_struct *p)
{
	return p->sched_time - p->wake_sched_time >=
		4 * (sysctl_sched_base_slice - RESCHED_NS);
}

static inline bool sched_task_long_run(const struct task_struct *p)
{
	return p->sched_time - p->wake_sched_time >=
		2 * (sysctl_sched_base_slice - RESCHED_NS);
}

static inline void sched_task_renew(struct task_struct *p, const struct rq *rq)
{
	if (p->prio >= MIN_NORMAL_PRIO) {
		u64 cap = (normal_policy(p->policy) && !sched_task_used_slice(p)) ?
			max(SCHED_NICE_DELTA(p) - (NICE_WIDTH / 8 + 1), 0) : 0;

		if (sched_task_long_run(p))
			cap = min_t(u64, cap, 2);
		if (p->sleep_credit > cap)
			p->sleep_credit = cap;
		p->deadline = rq->time_edge + SCHED_EDGE_DELTA + SCHED_NICE_DELTA(p) -
			p->sleep_credit;
	}
}

static inline void sched_task_sanity_check(struct task_struct *p, struct rq *rq)
{
	u64 max_dl = rq->time_edge + SCHED_EDGE_DELTA + NICE_WIDTH / 2 - 1;
	if (unlikely(p->deadline > max_dl))
		p->deadline = max_dl;
}

static inline void sched_task_fork(struct task_struct *p, struct rq *rq)
{
	p->wake_sched_time = 0;
	p->wake_period = 64 * NSEC_PER_MSEC;
	p->credit_wake = 0;
	sched_task_deadline_reset(p, rq);
}

static inline void do_sched_yield_type_1(struct task_struct *p, struct rq *rq)
{
	p->time_slice = sysctl_sched_base_slice;
	sched_task_deadline_reset(p, rq);
}

static inline void sched_task_ttwu(struct task_struct *p)
{
	if (!static_branch_maybe(CONFIG_SCHED_PDS_SLEEP_CREDIT, &sched_pds_sleep_credit))
		return;

	u64 now = local_clock();
	s64 delta = now - p->sleep_start;
	s64 credit;
	u64 boost;
	bool used_slice = sched_task_used_slice(p);
	bool long_run = sched_task_long_run(p);
	bool rescue = false;

	p->wake_sched_time = p->sched_time;
	if (used_slice) {
		p->deadline += p->sleep_credit;
		p->sleep_credit = 0;
	}

	if (p->prio < MIN_NORMAL_PRIO || !normal_policy(p->policy) ||
	    delta < (1LL << (sched_boost_shift - 2)))
		return;

	if (p->credit_wake) {
		u64 run = p->sched_time - p->credit_sched_time;

		p->wake_period += (s64)(now - p->credit_wake - p->wake_period) >> 3;
		if (run > (u64)delta)
			used_slice = true;
		rescue = run <= 2 * (u64)delta;
	}
	p->credit_wake = now;
	p->credit_sched_time = p->sched_time;

	boost = min_t(u64, NICE_WIDTH / 4,
		      max_t(u64, 1, (u64)delta >> sched_boost_shift));
	if (p->wake_period <= (1ULL << sched_boost_shift))
		boost = max_t(u64, boost, 4);
	else if (p->wake_period <= (1ULL << (sched_boost_shift + 4)))
		boost = max_t(u64, boost, 3);
	else
		rescue = false;
	credit = SCHED_NICE_DELTA(p) - max_t(s64, NICE_WIDTH / 8 + 1,
					     SCHED_NICE_DELTA(p) - (s64)boost);
	credit = max_t(s64, credit, 0);
	if (used_slice)
		credit = rescue ? min_t(s64, credit, 1) : 0;
	if (long_run)
		credit = min_t(s64, credit, 2);

	p->deadline = min(p->deadline, (now >> sched_timeslice_shift) + SCHED_EDGE_DELTA +
				       SCHED_NICE_DELTA(p) - credit);
	p->sleep_credit = credit;
}

static inline bool sched_task_has_credit(const struct task_struct *p)
{
	return p->sleep_credit;
}

static inline void sched_task_deactivate(struct task_struct *p, struct rq *rq)
{
	p->sleep_start = rq->clock;
}

#endif /* _KERNEL_SCHED_PDS_H */
