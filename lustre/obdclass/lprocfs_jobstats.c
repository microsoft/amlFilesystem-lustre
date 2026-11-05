// SPDX-License-Identifier: GPL-2.0

/*
 * Copyright (c) 2012, 2016, Intel Corporation.
 * Use is subject to license terms.
 */

/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * Author: Niu Yawei <niu@whamcloud.com>
 */

#define DEBUG_SUBSYSTEM S_CLASS

#include <linux/rbtree.h>
#include <obd_class.h>
#include <lprocfs_status.h>

#ifdef CONFIG_PROC_FS

enum js_info_flags {
	JS_EXPIRED,		/* job is timed out and schedule for removal */
};

#define JOB_CLEANUP_BATCH 1024
#define JOB_LOOKUP_ATTEMPTS 3
/*
 * JobID formats & JobID environment variable names for supported
 * job schedulers:
 *
 * SLURM:
 *   JobID format:  32 bit integer.
 *   JobID env var: SLURM_JOB_ID.
 * SGE:
 *   JobID format:  Decimal integer range to 99999.
 *   JobID env var: JOB_ID.
 * LSF:
 *   JobID format:  6 digit integer by default (up to 999999), can be
 *		  increased to 10 digit (up to 2147483646).
 *   JobID env var: LSB_JOBID.
 * Loadleveler:
 *   JobID format:  String of machine_name.cluster_id.process_id, for
 *		  example: fr2n02.32.0
 *   JobID env var: LOADL_STEP_ID.
 * PBS:
 *   JobID format:  String of sequence_number[.server_name][@server].
 *   JobID env var: PBS_JOBID.
 * Maui/MOAB:
 *   JobID format:  Same as PBS.
 *   JobID env var: Same as PBS.
 */

struct job_stat {
	struct rb_node		js_idnode;	/* js_jobid sorted node */
	struct rb_node		js_posnode;	/* pos sorted node */
	struct list_head	js_lru;		/* on ojs_lru, with ojs_lock */
	unsigned long		js_flags;	/* JS_* flags */
	struct llist_node	js_deleted;	/* on ojs_deleted w/ojs_lock */
	u64			js_pos_id;	/* pos for job stats seq file */
	struct kref		js_refcount;	/* num users of this struct */
	char			js_jobid[LUSTRE_JOBID_SIZE]; /* job name + NUL*/
	ktime_t			js_time_init;	/* time of initial stat*/
	ktime_t			js_time_latest;	/* time of most recent stat*/
	struct lprocfs_stats	*js_stats;	/* per-job statistics */
	struct obd_job_stats	*js_jobstats;	/* for accessing ojs_lock */
	struct rcu_head		js_rcu;		/* RCU head for job_reclaim_rcu*/
};

static void job_reclaim_rcu(struct rcu_head *head)
{
	struct job_stat *job = container_of(head, typeof(*job), js_rcu);
	struct obd_job_stats *stats;

	stats = job->js_jobstats;
	lprocfs_stats_free(&job->js_stats);
	OBD_FREE_PTR(job);
	if (atomic64_dec_and_test(&stats->ojs_jobs))
		clear_and_wake_up_bit(OJS_ACTIVE_JOBS, &stats->ojs_flags);
}

/**
 * job_purge_locked() - remove retired records from the lookup trees
 * @stats: statistics with ojs_rwsem held for writing
 * @sched: number of removals before yielding the write lock once
 *
 * Records remain allocated until their RCU callbacks run.
 */
static void job_purge_locked(struct obd_job_stats *stats, unsigned int sched)
{
	struct job_stat *job, *n;
	struct llist_node *entry;
	unsigned int count = 0;

	entry = llist_del_all(&stats->ojs_deleted);
	if (!entry)
		return;

	/* ojs_rwsem lock is needed to project rbtree re-balance on erase */
	llist_for_each_entry_safe(job, n, entry, js_deleted) {
		rb_erase(&job->js_posnode, &stats->ojs_postree);
		rb_erase(&job->js_idnode, &stats->ojs_idtree);
		call_rcu(&job->js_rcu, job_reclaim_rcu);

		if (++count == sched) {
			sched = 0;
			up_write(&stats->ojs_rwsem);
			cond_resched();
			down_write(&stats->ojs_rwsem);
		}
	}
}

static void job_free(struct kref *kref)
{
	struct job_stat *job = container_of(kref, struct job_stat, js_refcount);
	struct obd_job_stats *stats;

	LASSERT(job->js_jobstats);

	stats = job->js_jobstats;
	spin_lock(&stats->ojs_lock);
	list_del_rcu(&job->js_lru);
	llist_add(&job->js_deleted, &stats->ojs_deleted);
	spin_unlock(&stats->ojs_lock);
}

static void job_putref(struct job_stat *job)
{
	LASSERT(kref_read(&job->js_refcount) > 0);
	kref_put(&job->js_refcount, job_free);
}

/*
 * Clean up jobstats that were updated more than @before seconds ago.
 *
 * Since this function may be called frequently, do not scan all of the
 * jobstats on each call, only twice per cleanup interval.  That means stats
 * may be on average around cleanup_interval / 4 older than the cleanup
 * interval, but that is not considered harmful.
 *
 * The value stored in ojs_cleanup_interval is how often to perform a cleanup
 * scan, and 1/2 of the maximum age of the individual statistics.  This is
 * done rather than dividing the interval by two each time, because it is
 * much easier to do the division when the value is initially set (in seconds)
 * rather than after it has been converted to ktime_t, and maybe a bit faster.
 *
 * If @clear is true then this will force clean up all jobstats
 * (e.g. at shutdown).
 *
 * If there is already another thread doing jobstats cleanup, don't try to
 * do this again in the current thread unless this is a force cleanup.
 *
 * @stats: stucture tracking all job stats for this device
 * @clear: clear all job stats if true
 */
static void lprocfs_job_cleanup(struct obd_job_stats *stats, bool clear)
{
	struct job_stat *job;
	ktime_t cleanup_interval = stats->ojs_cleanup_interval;
	ktime_t now = ktime_get_real();
	ktime_t oldest;
	unsigned int sched = JOB_CLEANUP_BATCH;

	if (unlikely(clear)) {
		/* user request or shutdown: block until safe to clear */
		do {
			wait_on_bit(&stats->ojs_flags, OJS_CLEANING,
				    TASK_UNINTERRUPTIBLE);
		} while (test_and_set_bit(OJS_CLEANING, &stats->ojs_flags));
		sched = UINT_MAX;
	} else {
		/* ojs_cleanup_interval of zero means never clean up stats */
		if (ktime_to_ns(cleanup_interval) == 0)
			return;

		if (ktime_before(now, ktime_add(stats->ojs_cleanup_last,
						cleanup_interval)))
			return;

		/* skip if clean is in progress */
		if (test_and_set_bit(OJS_CLEANING, &stats->ojs_flags))
			return;
	}

	cleanup_interval = ktime_add(cleanup_interval, cleanup_interval);
	if (likely(!clear))
		oldest = ktime_sub(now, cleanup_interval);
	else
		oldest = ktime_add(now, cleanup_interval);

	/* remove all jobs older oldest */
	rcu_read_lock();
	list_for_each_entry_rcu(job, &stats->ojs_lru, js_lru) {
		if (!ktime_before(job->js_time_latest, oldest))
			break;
		/* only put jobs that have not expired */
		if (test_and_set_bit(JS_EXPIRED, &job->js_flags))
			continue;
		job_putref(job); /* drop ref to initiate removal */
	}
	rcu_read_unlock();
	stats->ojs_cleanup_last = ktime_get_real();

	if (down_write_trylock(&stats->ojs_rwsem)) {
		job_purge_locked(stats, sched);
		up_write(&stats->ojs_rwsem);
	}
	clear_and_wake_up_bit(OJS_CLEANING, &stats->ojs_flags);
}

/**
 * job_alloc() - allocate and initialize a new job
 * @jobid: validated nonempty job identifier
 * @jobs: owner of the record and its counter definitions
 *
 * Return: referenced new job, or an error pointer on allocation failure
 */
static struct job_stat *job_alloc(const char *jobid,
				  struct obd_job_stats *jobs)
{
	struct job_stat *job;

	OBD_ALLOC_PTR(job);
	if (!job)
		return ERR_PTR(-ENOMEM);

	job->js_stats = lprocfs_stats_alloc(jobs->ojs_cntr_num, 0);
	if (!job->js_stats) {
		OBD_FREE_PTR(job);
		return ERR_PTR(-ENOMEM);
	}

	jobs->ojs_cntr_init_fn(job->js_stats, 0, 0);

	strscpy(job->js_jobid, jobid, sizeof(job->js_jobid));
	job->js_time_latest = job->js_stats->ls_init;
	job->js_jobstats = jobs;
	RB_CLEAR_NODE(&job->js_idnode);
	RB_CLEAR_NODE(&job->js_posnode);
	INIT_LIST_HEAD(&job->js_lru);
	clear_bit(JS_EXPIRED, &job->js_flags);
	/* open code init_llist_node */
	job->js_deleted.next = &job->js_deleted;
	kref_init(&job->js_refcount);
	if (atomic64_inc_return(&jobs->ojs_jobs) == 1)
		set_bit(OJS_ACTIVE_JOBS, &jobs->ojs_flags);

	return job;
}

static inline int cmp_key_jobid(const void *_key, const struct rb_node *node)
{
	struct job_stat *job = container_of(node, struct job_stat, js_idnode);
	const char *key = (const char *)_key;

	return strcmp(key, job->js_jobid);
}

/* return the next job in pos_id order or NULL*/
static struct job_stat *job_get_next_pos(struct job_stat *job)
{
	struct rb_node *next = rb_next(&job->js_posnode);

	while (next) {
		struct job_stat *next_job;

		next_job = container_of(next, struct job_stat, js_posnode);
		if (kref_get_unless_zero(&next_job->js_refcount))
			return next_job;

		/* 'next_job' is going away, try again */
		if (next)
			next = rb_next(next);
	}

	return NULL;
}

/* find and add a ref to a job with pos_id >= pos or NULL */
static struct job_stat *job_find_first_pos(struct obd_job_stats *stats, u64 pos)
{
	struct rb_node *node = stats->ojs_postree.rb_node;
	struct job_stat *found = NULL;

	while (node) {
		struct job_stat *job;

		job = container_of(node, struct job_stat, js_posnode);
		if (pos <= job->js_pos_id) {
			found = job;
			if (pos == job->js_pos_id)
				break;
			node = node->rb_left;
		} else {
			node = node->rb_right;
		}
	}
	if (found) {
		if (kref_get_unless_zero(&found->js_refcount))
			return found;
		return job_get_next_pos(found);
	}
	return NULL;
}

/* find and add a ref to a job, returns NULL if the job is being deleted */
static struct job_stat *job_find(struct obd_job_stats *stats,
				 const char *key)
{
	struct rb_node *node;
	struct job_stat *job;

	node = rb_find((void *)key, &stats->ojs_idtree, cmp_key_jobid);
	if (node) {
		job = container_of(node, struct job_stat, js_idnode);
		if (kref_get_unless_zero(&job->js_refcount))
			return job;
	}
	return NULL;
}

static inline int cmp_node_jobid(struct rb_node *left,
				 const struct rb_node *node)
{
	struct job_stat *key = container_of(left, struct job_stat, js_idnode);
	struct job_stat *job = container_of(node, struct job_stat, js_idnode);

	return strcmp(key->js_jobid, job->js_jobid);
}

/* insert a (newly allocated) job into the rbtree
 * In the case of a collision handle and existing job
 *  - is being deleted return -EAGAIN
 *  - is active increment the ref count and return it.
 * otherwise no collision and the job as added, add reference the new job
 * and return NULL.
 */
static struct job_stat *job_insert(struct obd_job_stats *stats,
				   struct job_stat *job)
{
	struct rb_node *node;

	node = rb_find_add(&job->js_idnode, &stats->ojs_idtree, cmp_node_jobid);
	if (node) {
		struct job_stat *existing_job;

		existing_job = container_of(node, struct job_stat, js_idnode);
		if (test_bit(JS_EXPIRED, &existing_job->js_flags))
			return ERR_PTR(-EAGAIN);
		if (kref_get_unless_zero(&existing_job->js_refcount))
			return existing_job;
		/* entry is being deleted */
		return ERR_PTR(-EAGAIN);
	}
	kref_get(&job->js_refcount);

	return NULL;
}

static inline int cmp_node_pos(struct rb_node *left, const struct rb_node *node)
{
	struct job_stat *key = container_of(left, struct job_stat, js_posnode);
	struct job_stat *job = container_of(node, struct job_stat, js_posnode);

	if (key->js_pos_id < job->js_pos_id)
		return -1;
	else if (key->js_pos_id > job->js_pos_id)
		return 1;
	return 0;
}

static inline void _next_pos_id(struct obd_job_stats *stats,
				struct job_stat *job)
{
	/* avoid pos clash with 'SEQ_START_TOKEN' */
	do {
		job->js_pos_id = atomic64_inc_return(&stats->ojs_next_pos);
	} while (job->js_pos_id < 2);
}

/* insert a job into the rbtree, return NULL if added otherwise existing job */
static void job_insert_pos(struct obd_job_stats *stats, struct job_stat *job)
{
	struct rb_node *node;

	/* on wrapping u64 insert could fail so advance pos_id need
	 * to fill in gaps
	 */
	do {
		_next_pos_id(stats, job);
		node = rb_find_add(&job->js_posnode, &stats->ojs_postree,
				   cmp_node_pos);
	} while (node);
}

/**
 * job_lookup() - find or create a referenced job record
 * @stats: statistics whose trees own the record
 * @jobid: validated, nonempty job identifier
 *
 * Client insertion retries are limited so concurrent expiry cannot keep
 * an application operation in the accounting path indefinitely.
 *
 * Return: referenced job, or an error pointer on allocation or retry failure
 */
static struct job_stat *job_lookup(struct obd_job_stats *stats,
				   const char *jobid)
{
	struct job_stat *existing;
	struct job_stat *job;
	unsigned int attempts = 0;

	down_read(&stats->ojs_rwsem);
	job = job_find(stats, jobid);
	up_read(&stats->ojs_rwsem);
	if (job)
		return job;

	lprocfs_job_cleanup(stats, false);

	job = job_alloc(jobid, stats);
	if (IS_ERR(job))
		return job;

	do {
		down_write(&stats->ojs_rwsem);
		job_purge_locked(stats, UINT_MAX);
		existing = job_insert(stats, job);
		if (IS_ERR(existing)) {
			up_write(&stats->ojs_rwsem);
			/* Retry while expiry retains the matching ID. */
			if (PTR_ERR(existing) != -EAGAIN)
				break;
			if (test_bit(OJS_CLIENT, &stats->ojs_flags) &&
			    ++attempts == JOB_LOOKUP_ATTEMPTS)
				break;
			continue;
		}
		if (existing) {
			/* Keep the collision reference; discard this job. */
			up_write(&stats->ojs_rwsem);
			job_putref(job);
			return existing;
		}
		job_insert_pos(stats, job);
		LASSERT(list_empty(&job->js_lru));
		spin_lock(&stats->ojs_lock);
		job->js_time_latest = ktime_get_real();
		list_add_tail_rcu(&job->js_lru, &stats->ojs_lru);
		spin_unlock(&stats->ojs_lock);
		up_write(&stats->ojs_rwsem);
		return job;
	} while (true);

	/* An insertion error leaves the new record unlinked. */
	job_putref(job);
	return existing;
}

/**
 * job_touch() - record the latest event and update expiry order
 * @stats: statistics that own the LRU list
 * @job: referenced job receiving a counter update
 *
 * Every event advances the timestamp, as in server job statistics.  Move
 * the record under the same lock so expiry order follows that timestamp.
 */
static void job_touch(struct obd_job_stats *stats, struct job_stat *job)
{
	spin_lock(&stats->ojs_lock);
	job->js_time_latest = ktime_get_real();
	list_del_rcu(&job->js_lru);
	list_add_tail_rcu(&job->js_lru, &stats->ojs_lru);
	spin_unlock(&stats->ojs_lock);
}

/**
 * lprocfs_jobstats_log() - add @amount to counter @event of job @jobid
 * @stats: job statistics of the device
 * @jobid: NUL terminated job identifier, shorter than LUSTRE_JOBID_SIZE
 * @event: counter index, below the count given to lprocfs_jobstats_init()
 * @amount: value to add to the counter
 *
 * An empty @jobid is not counted.
 *
 * Context: must not run concurrently with, or after,
 * lprocfs_jobstats_fini() on the same @stats; the owner stops logging
 * before it tears the statistics down.
 *
 * Return:
 * * %0 - success, or nothing to count
 * * %-EINVAL - @event out of range, or @jobid too long
 * * %-ENOMEM - a new job could not be allocated
 * * %-EAGAIN - client insertion collided with expiry too often
 */
int lprocfs_jobstats_log(struct obd_job_stats *stats, const char *jobid,
			 int event, long amount)
{
	struct job_stat *job;
	int rc;

	ENTRY;

	if (!stats || test_bit(OJS_FINI, &stats->ojs_flags))
		RETURN(0);

	if (event < 0 || event >= stats->ojs_cntr_num)
		GOTO(out_dropped, rc = -EINVAL);

	if (!jobid || jobid[0] == '\0')
		RETURN(0);

	/* unterminated jobid should be handled in lustre_msg_get_jobid() */
	if (strnlen(jobid, LUSTRE_JOBID_SIZE) >= LUSTRE_JOBID_SIZE) {
		CERROR("%s: jobid longer than %d bytes: rc = %d\n",
		       stats->ojs_name, LUSTRE_JOBID_SIZE - 1, -EINVAL);
		GOTO(out_dropped, rc = -EINVAL);
	}

	job = job_lookup(stats, jobid);
	if (IS_ERR(job))
		GOTO(out_dropped, rc = PTR_ERR(job));

	job_touch(stats, job);
	lprocfs_counter_add(job->js_stats, event, amount);
	job_putref(job);

	RETURN(0);

out_dropped:
	RETURN(rc);
}
EXPORT_SYMBOL(lprocfs_jobstats_log);

/**
 * lprocfs_jobstats_fini() - release all retained jobs
 * @stats: job statistics set up by lprocfs_jobstats_init()
 *
 * The job_stats file must be gone before this is called: remove the
 * directory it was created in first, so no reader can still reach @stats.
 * The owner must also have stopped calling lprocfs_jobstats_log(); the
 * OJS_FINI flag only keeps a straggler from adding a new job.
 */
void lprocfs_jobstats_fini(struct obd_job_stats *stats)
{
	struct job_stat *job, *n;
	bool purge = false;

	set_bit(OJS_FINI, &stats->ojs_flags);
	do {
		lprocfs_job_cleanup(stats, true);
		down_write(&stats->ojs_rwsem);
		job_purge_locked(stats, UINT_MAX);
		up_write(&stats->ojs_rwsem);
		rcu_barrier();
		purge = false;

		rbtree_postorder_for_each_entry_safe(job, n,
						     &stats->ojs_idtree,
						     js_idnode) {
			if (kref_read(&job->js_refcount) > 0) {
				job_putref(job); /* drop ref */
				purge = true;
			}
		}

		rbtree_postorder_for_each_entry_safe(job, n,
						     &stats->ojs_postree,
						     js_posnode) {
			if (kref_read(&job->js_refcount) > 0) {
				job_putref(job); /* drop ref */
				purge = true;
			}
		}
		/* jobs whose last ref was just dropped are purged next pass */
		if (!llist_empty(&stats->ojs_deleted))
			purge = true;
		if (purge)
			continue;

		if (!wait_on_bit_timeout(&stats->ojs_flags, OJS_ACTIVE_JOBS,
					 TASK_UNINTERRUPTIBLE,
					 cfs_time_seconds(30)))
			break;

		LCONSOLE_WARN("%s: waiting for %lld job stats to clear\n",
			      stats->ojs_name,
			      (long long)atomic64_read(&stats->ojs_jobs));
		purge = true;
	} while (purge);
	rcu_barrier();
	LASSERT(RB_EMPTY_ROOT(&stats->ojs_idtree));
	LASSERT(list_empty(&stats->ojs_lru));
	LASSERT(llist_empty(&stats->ojs_deleted));
}
EXPORT_SYMBOL(lprocfs_jobstats_fini);

static void *lprocfs_jobstats_seq_start(struct seq_file *p, loff_t *pos)
{
	struct obd_job_stats *stats = p->private;
	struct job_stat *start;

	down_read(&stats->ojs_rwsem);
	if (*pos == 0)
		set_bit(OJS_HEADER, &stats->ojs_flags);
	start = job_find_first_pos(stats, *pos);
	if (start)
		*pos = start->js_pos_id;

	return start;
}

/**
 * lprocfs_jobstats_client_seq_start() - start a client YAML stream
 * @p: sequence file whose private data is the job statistics
 * @pos: zero for the header, otherwise the next job position
 *
 * The header has its own position.  A large job record can therefore be
 * retried after seq_file expands its buffer without losing the header.
 *
 * Return: header token, referenced job, or NULL at the end
 */
static void *lprocfs_jobstats_client_seq_start(struct seq_file *p, loff_t *pos)
{
	struct obd_job_stats *stats = p->private;
	struct job_stat *job;

	down_read(&stats->ojs_rwsem);
	if (*pos == 0)
		return SEQ_START_TOKEN;

	job = job_find_first_pos(stats, *pos);
	if (job)
		*pos = job->js_pos_id;
	return job;
}

/**
 * lprocfs_jobstats_seq_next() - advance the iterator reference
 * @p: sequence file whose private data is the job statistics
 * @v: current job or the client header token
 * @pos: current job position, updated for the next record
 *
 * The iterator owns one job reference: start() and next() take it, next()
 * drops the previous one and stop() the last.  show() drops nothing, since
 * seq_read() calls next() without show() once the user buffer is full.
 *
 * Return: referenced next job, or NULL at the end
 */
static void *lprocfs_jobstats_seq_next(struct seq_file *p, void *v, loff_t *pos)
{
	struct obd_job_stats *stats = p->private;
	struct job_stat *prev = v;
	struct job_stat *next;

	/* The header holds no job reference; jobs never use pos 0 or 1. */
	if (v == SEQ_START_TOKEN)
		next = job_find_first_pos(stats, *pos + 1);
	else
		next = job_get_next_pos(prev);
	if (next)
		*pos = next->js_pos_id;
	else
		++*pos;
	if (v != SEQ_START_TOKEN)
		job_putref(prev);

	return next;
}

/**
 * lprocfs_jobstats_seq_stop() - release iterator ownership after a read
 * @p: sequence file whose private data is the job statistics
 * @v: final referenced job, client header token, or NULL at the end
 */
static void lprocfs_jobstats_seq_stop(struct seq_file *p, void *v)
{
	struct obd_job_stats *stats = p->private;
	struct job_stat *job = v;

	if (job && v != SEQ_START_TOKEN)
		job_putref(job);
	up_read(&stats->ojs_rwsem);

	/*
	 * Expire idle client jobs during the read. Debugfs protects active
	 * reads from removal; a release does not have the same protection.
	 */
	if (!v && test_bit(OJS_CLIENT, &stats->ojs_flags))
		lprocfs_job_cleanup(stats, false);
}

/*
 * Example of output on MDT:
 *
 * job_stats:
 * - job_id:        dd.4854
 *   snapshot_time: 1322494486.123456789
 *   start_time:    1322494476.012345678
 *   elapsed_time:  10.111111111
 *   open:          { samples:	       1, unit: reqs }
 *   close:         { samples:	       1, unit: reqs }
 *   mknod:         { samples:	       0, unit: reqs }
 *   link:          { samples:	       0, unit: reqs }
 *   unlink:        { samples:	       0, unit: reqs }
 *   mkdir:         { samples:	       0, unit: reqs }
 *   rmdir:         { samples:	       0, unit: reqs }
 *   rename:        { samples:	       0, unit: reqs }
 *   getattr:       { samples:	       1, unit: reqs }
 *   setattr:       { samples:	       0, unit: reqs }
 *   getxattr:      { samples:	       0, unit: reqs }
 *   setxattr:      { samples:	       0, unit: reqs }
 *   statfs:        { samples:	       0, unit: reqs }
 *   sync:          { samples:	       0, unit: reqs }
 *
 * Example of output on OST:
 *
 * job_stats:
 * - job_id         dd.4854
 *   snapshot_time: 1322494602.123456789
 *   start_time:    1322494592.987654321
 *   elapsed_time:  9.135802468
 *   read:          { samples: 0, unit: bytes, min:  0, max:  0, sum:  0 }
 *   write:         { samples: 1, unit: bytes, min: 4096, max: 4096, sum: 4096 }
 *   setattr:       { samples: 0, unit: reqs }
 *   punch:         { samples: 0, unit: reqs }
 *   sync:          { samples: 0, unit: reqs }
 */

static const char spaces[] = "                    ";

static inline int width(const char *str, int len)
{
	return len - min((int)strlen(str), 15);
}

/**
 * lprocfs_jobstats_seq_show() - format one job without consuming its reference
 * @p: sequence file whose private data is the job statistics
 * @v: referenced job, or the separate client header token
 *
 * Return: zero; seq_file detects an output buffer that needs to grow
 */
static int lprocfs_jobstats_seq_show(struct seq_file *p, void *v)
{
	struct obd_job_stats *stats = p->private;
	struct job_stat *job = v;
	struct lprocfs_stats *s;
	struct lprocfs_counter ret;
	struct lprocfs_counter_header *cntr_header;
	char escaped[LUSTRE_JOBID_SIZE * 4] = "";
	char *quote = "", *c, *end;
	int i, joblen = 0;

	/* Client headers are separate records, safe to retry after overflow. */
	if (v == SEQ_START_TOKEN) {
		seq_puts(p, "job_stats:\n");
		return 0;
	}

	if (test_and_clear_bit(OJS_HEADER, &stats->ojs_flags))
		seq_puts(p, "job_stats:\n");

	/* Quote and escape jobid characters to escape hex codes "\xHH" if
	 * it contains any non-standard characters (space, newline, etc),
	 * so it will be confined to single line and not break parsing.
	 */
	for (c = job->js_jobid, end = job->js_jobid + sizeof(job->js_jobid);
	     c < end && *c != '\0';
	     c++, joblen++) {
		if (!isalnum(*c) && strchr(".@-_:/", *c) == NULL) {
			quote = "\"";
			snprintf(escaped + joblen, sizeof(escaped), "\\x%02X",
				 (unsigned char)*c);
			joblen += 3;
		} else {
			escaped[joblen] = *c;
			/* if jobid has ':', it should be quoted too */
			if (*c == ':')
				quote = "\"";
		}
	}
	/* '@' is reserved in YAML, so it cannot start a bare string. */
	if (escaped[0] == '@')
		quote = "\"";

	seq_printf(p, "- %-16s %s%*s%s\n",
		   "job_id:", quote, joblen, escaped, quote);
	lprocfs_stats_header(p, job->js_time_latest, job->js_stats->ls_init,
			     16, ":", true, "  ");

	s = job->js_stats;
	for (i = 0; i < s->ls_num; i++) {
		struct obd_histogram *hist;

		cntr_header = &s->ls_cnt_header[i];
		lprocfs_stats_collect(s, i, &ret);

		seq_printf(p, "  %s:%.*s { samples: %11llu",
			   cntr_header->lc_name,
			   width(cntr_header->lc_name, 15), spaces,
			   ret.lc_count);
		if (cntr_header->lc_units[0] != '\0')
			seq_printf(p, ", unit: %5s", cntr_header->lc_units);

		if (cntr_header->lc_config & LPROCFS_CNTR_AVGMINMAX) {
			seq_printf(p, ", min: %8llu, max: %8llu, sum: %16llu",
				   ret.lc_count ? ret.lc_min : 0,
				   ret.lc_count ? ret.lc_max : 0,
				   ret.lc_count ? ret.lc_sum : 0);
		}
		if (cntr_header->lc_config & LPROCFS_CNTR_STDDEV) {
			seq_printf(p, ", sumsq: %18llu",
				   ret.lc_count ? ret.lc_sumsquare : 0);
		}

		/* show obd_histogram */
		hist = s->ls_cnt_header[i].lc_hist;
		if (hist != NULL) {
			bool first = true;
			int j;

			seq_puts(p, ", hist: { ");
			for (j = 0; j < ARRAY_SIZE(hist->oh_buckets); j++) {
				unsigned long val = hist->oh_buckets[j];

				if (val == 0)
					continue;
				if (first)
					first = false;
				else
					seq_puts(p, ", ");

				if (j < 10)
					seq_printf(p, "%lu: %lu", BIT(j), val);
				else if (j < 20)
					seq_printf(p, "%luK: %lu", BIT(j - 10),
						   val);
				else if (j < 30)
					seq_printf(p, "%luM: %lu", BIT(j - 20),
						   val);
				else
					seq_printf(p, "%luG: %lu", BIT(j - 30),
						   val);
			}
			seq_puts(p, " }");
		}
		seq_puts(p, " }\n");
	}

	return 0;
}

/*
 * start() -> show() -> next() -> show() [-> next() -> show() ...] -> stop()
 * but stop() can also follow start() or next() with no show() in between,
 * so the ref taken by start() and next() is dropped by next() and stop().
 */
static const struct seq_operations lprocfs_jobstats_seq_sops = {
	.start	= lprocfs_jobstats_seq_start,
	.show	= lprocfs_jobstats_seq_show,
	.next	= lprocfs_jobstats_seq_next,
	.stop	= lprocfs_jobstats_seq_stop,
};

static const struct seq_operations lprocfs_jobstats_client_seq_sops = {
	.start	= lprocfs_jobstats_client_seq_start,
	.stop	= lprocfs_jobstats_seq_stop,
	.next	= lprocfs_jobstats_seq_next,
	.show	= lprocfs_jobstats_seq_show,
};

/**
 * lprocfs_jobstats_seq_open() - select the server or client iterator
 * @inode: proc inode for servers or debugfs inode for clients
 * @file: file receiving the sequence state
 *
 * Return: zero on success, or a negative error from seq_open()
 */
static int lprocfs_jobstats_seq_open(struct inode *inode, struct file *file)
{
	struct obd_job_stats *stats;
	struct seq_file *seq;
	int rc;

	/* debugfs passes the stats in i_private, proc in the entry data */
	stats = inode->i_private ? inode->i_private : pde_data(inode);
	if (!stats)
		return -ENODEV;

	if (test_bit(OJS_CLIENT, &stats->ojs_flags))
		rc = seq_open(file, &lprocfs_jobstats_client_seq_sops);
	else
		rc = seq_open(file, &lprocfs_jobstats_seq_sops);
	if (rc)
		return rc;

	/* Keep the server's existing header state separate from clients. */
	if (!test_bit(OJS_CLIENT, &stats->ojs_flags))
		set_bit(OJS_HEADER, &stats->ojs_flags);
	seq = file->private_data;
	seq->private = stats;

	return 0;
}

/**
 * lprocfs_jobstats_seq_write() - clear all records or expire a named job
 * @file: open job statistics file
 * @buf: user buffer containing "clear" or an optionally quoted job identifier
 * @len: bytes in @buf, less than four times LUSTRE_JOBID_SIZE
 * @off: file offset, unused for control writes
 *
 * Return: @len on success, or a negative input, copy, or lookup error
 */
static ssize_t lprocfs_jobstats_seq_write(struct file *file,
					  const char __user *buf,
					  size_t len, loff_t *off)
{
	struct seq_file *seq = file->private_data;
	struct obd_job_stats *stats = seq->private;
	char jobid[4 * LUSTRE_JOBID_SIZE]; /* all escaped chars, plus ""\n\0 */
	char *p1, *p2, *last;
	unsigned int c;
	struct job_stat *job;

	if (len == 0 || len >= 4 * LUSTRE_JOBID_SIZE)
		return -EINVAL;

	if (!stats->ojs_cntr_num)
		return -ENODEV;

	if (copy_from_user(jobid, buf, len))
		return -EFAULT;
	jobid[len] = 0;
	last = jobid + len - 1;

	/* Trim '\n' if any */
	if (*last == '\n')
		*(last--) = 0;

	/* decode escaped chars if jobid is a quoted string */
	if (jobid[0] == '"' && *last == '"') {
		last--;

		for (p1 = jobid, p2 = jobid + 1; p2 <= last; p1++, p2++) {
			if (*p2 != '\\') {
				*p1 = *p2;
			} else if (p2 + 3 <= last && *(p2 + 1) == 'x' &&
				 sscanf(p2 + 2, "%02X", &c) == 1) {
				*p1 = c;
				p2 += 3;
			} else {
				return -EINVAL;
			}
		}
		*p1 = 0;

	}
	jobid[LUSTRE_JOBID_SIZE - 1] = 0;

	if (strcmp(jobid, "clear") == 0) {
		lprocfs_job_cleanup(stats, true);

		return len;
	}

	if (strlen(jobid) == 0)
		return -EINVAL;

	down_read(&stats->ojs_rwsem);
	job = job_find(stats, jobid);
	up_read(&stats->ojs_rwsem);
	if (!job)
		return -EINVAL;
	/*
	 * A client clear must claim expiry before dropping tree ownership.
	 * Cleanup or another clear may already own that reference. Keep the
	 * existing server behavior separate from this client interface.
	 */
	if (!test_bit(OJS_CLIENT, &stats->ojs_flags) ||
	    !test_and_set_bit(JS_EXPIRED, &job->js_flags))
		job_putref(job);
	job_putref(job); /* drop ref from job_find() */

	return len;
}

/**
 * lprocfs_jobstats_seq_release() - preserve server expiry on file close
 * @inode: server proc inode
 * @file: file whose statistics remain owned by the server device
 *
 * Return: result of seq_release()
 */
static int lprocfs_jobstats_seq_release(struct inode *inode, struct file *file)
{
	struct seq_file *seq = file->private_data;
	struct obd_job_stats *stats = seq->private;

	lprocfs_job_cleanup(stats, false);
	return seq_release(inode, file);
}

static const struct proc_ops lprocfs_jobstats_proc_fops = {
	PROC_OWNER(THIS_MODULE)
	.proc_open	= lprocfs_jobstats_seq_open,
	.proc_read	= seq_read,
	.proc_write	= lprocfs_jobstats_seq_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= lprocfs_jobstats_seq_release,
};

/* client devices have no proc directory and get the file under debugfs */
static const struct file_operations lprocfs_jobstats_debugfs_fops = {
	.owner		= THIS_MODULE,
	.open		= lprocfs_jobstats_seq_open,
	.read		= seq_read,
	.write		= lprocfs_jobstats_seq_write,
	.llseek		= seq_lseek,
	.release	= seq_release,
};

/**
 * jobstats_struct_init() - initialize empty job statistics
 * @stats: caller-owned zeroed storage
 * @name: owner name that remains valid until teardown
 * @init_fn: initializer for the counters of each new record
 *
 * Keep the server cleanup default. Counter count stays zero until the
 * caller publishes the files successfully.
 */
static void jobstats_struct_init(struct obd_job_stats *stats, const char *name,
				 cntr_init_callback init_fn)
{
	stats->ojs_idtree = RB_ROOT;
	stats->ojs_postree = RB_ROOT;
	atomic64_set(&stats->ojs_next_pos, 2);
	init_rwsem(&stats->ojs_rwsem);
	INIT_LIST_HEAD(&stats->ojs_lru);
	init_llist_head(&stats->ojs_deleted);
	stats->ojs_flags = 0;
	spin_lock_init(&stats->ojs_lock);
	/* Store 1/2 the actual interval, since we use that the most, and
	 * it is easier to work with.
	 */
	stats->ojs_cleanup_interval = ktime_set(600 / 2, 0); /* default 10 min*/
	stats->ojs_cleanup_last = ktime_get_real();
	stats->ojs_cntr_num = 0;
	stats->ojs_cntr_init_fn = init_fn;
	atomic64_set(&stats->ojs_jobs, 0);
	stats->ojs_name = name;
}

/**
 * jobstats_file_create() - publish server or client job statistics
 * @stats: initialized statistics, still unavailable for logging
 * @proc_dir: server proc parent, or NULL for a client
 * @debugfs_dir: client debugfs parent, or NULL for a server
 *
 * Client records are root-only regardless of the mount permissions of the
 * debugfs parent.
 *
 * Return: zero on success, or a negative file creation error
 */
static int jobstats_file_create(struct obd_job_stats *stats,
				struct proc_dir_entry *proc_dir,
				struct dentry *debugfs_dir)
{
	struct proc_dir_entry *entry;
	struct dentry *dentry;

	/* Servers retain their existing proc interface and permissions. */
	if (proc_dir) {
		entry = lprocfs_add_simple(proc_dir, "job_stats", stats,
					   &lprocfs_jobstats_proc_fops);
		return IS_ERR(entry) ? PTR_ERR(entry) : 0;
	}

	dentry = debugfs_create_file("job_stats", 0600, debugfs_dir, stats,
				     &lprocfs_jobstats_debugfs_fops);
	if (IS_ERR_OR_NULL(dentry))
		return dentry ? PTR_ERR(dentry) : -ENOMEM;
	return 0;
}

/**
 * lprocfs_jobstats_init() - set up per-job statistics for one device
 * @stats: zeroed structure owned by the caller
 * @name: owner name for messages; must outlive @stats
 * @proc_dir: parent proc directory of the job_stats file, or NULL
 * @debugfs_dir: parent debugfs directory of the job_stats file, or NULL
 * @cntr_num: number of counters per job
 * @init_fn: initializer for the counters of a new job
 *
 * Exactly one of @proc_dir and @debugfs_dir is given.  The job_stats file
 * is created there and goes away with that directory, which must be
 * removed before lprocfs_jobstats_fini().  stats->ojs_cntr_num stays zero
 * until this succeeds, so it can be tested to see whether @stats is set up.
 *
 * Return:
 * * %0 - success
 * * %-EINVAL - bad arguments
 * * %-ENOMEM - out of memory
 * * negative errno - creating the job_stats file failed
 */
int lprocfs_jobstats_init(struct obd_job_stats *stats, const char *name,
			  struct proc_dir_entry *proc_dir,
			  struct dentry *debugfs_dir, int cntr_num,
			  cntr_init_callback init_fn)
{
	int rc;

	ENTRY;

	if (!stats || !name || !init_fn)
		RETURN(-EINVAL);

	if (cntr_num <= 0 || cntr_num > USHRT_MAX)
		RETURN(-EINVAL);

	if (!proc_dir && !debugfs_dir)
		RETURN(-EINVAL);

	if (proc_dir && debugfs_dir)
		RETURN(-EINVAL);

	jobstats_struct_init(stats, name, init_fn);
	if (debugfs_dir)
		set_bit(OJS_CLIENT, &stats->ojs_flags);

	rc = jobstats_file_create(stats, proc_dir, debugfs_dir);
	if (rc) {
		lprocfs_jobstats_fini(stats);
		RETURN(rc);
	}

	stats->ojs_cntr_num = cntr_num;

	RETURN(0);
}
EXPORT_SYMBOL(lprocfs_jobstats_init);

/**
 * lprocfs_jobstats_cleanup_interval_show() - print the job expiry in seconds
 * @stats: job statistics of the device, or NULL if it has none
 * @buf: PAGE_SIZE output buffer
 *
 * Return: number of bytes written, or %-ENODEV if @stats is not set up
 */
ssize_t lprocfs_jobstats_cleanup_interval_show(struct obd_job_stats *stats,
					       char *buf)
{
	struct timespec64 ts;

	if (!stats || !stats->ojs_cntr_num)
		return -ENODEV;

	ts = ktime_to_timespec64(stats->ojs_cleanup_interval);

	return scnprintf(buf, PAGE_SIZE, "%lld\n", (long long)ts.tv_sec * 2);
}
EXPORT_SYMBOL(lprocfs_jobstats_cleanup_interval_show);

/**
 * lprocfs_jobstats_cleanup_interval_store() - set the job expiry in seconds
 * @stats: job statistics of the device, or NULL if it has none
 * @buffer: decimal number of seconds, 0 to keep jobs forever
 * @count: length of @buffer
 *
 * Return: @count on success, %-ENODEV if @stats is not set up, or a
 * negative errno if @buffer is not a number
 */
ssize_t lprocfs_jobstats_cleanup_interval_store(struct obd_job_stats *stats,
						const char *buffer,
						size_t count)
{
	unsigned int val;
	int rc;

	if (!stats || !stats->ojs_cntr_num)
		return -ENODEV;

	rc = kstrtouint(buffer, 0, &val);
	if (rc)
		return rc;

	stats->ojs_cleanup_interval = ktime_set(val / 2, 0);
	lprocfs_job_cleanup(stats, false);

	return count;
}
EXPORT_SYMBOL(lprocfs_jobstats_cleanup_interval_store);

#ifdef CONFIG_LUSTRE_FS_SERVER
/**
 * lprocfs_job_stats_init() - set up job_stats for an MDT or OST
 * @obd: server device with a proc directory
 * @cntr_num: number of counters per job
 * @init_fn: initializer for the counters of a new job
 *
 * The servers keep their job statistics in obd_device_target and test
 * ojs_cntr_num to see whether they are set up; this and the wrappers
 * below keep that interface as it was.
 *
 * Return: see lprocfs_jobstats_init()
 */
int lprocfs_job_stats_init(struct obd_device *obd, int cntr_num,
			   cntr_init_callback init_fn)
{
	struct obd_job_stats *stats;

	stats = &obd2obt(obd)->obt_jobstats;

	return lprocfs_jobstats_init(stats, obd->obd_name, obd->obd_proc_entry,
				     NULL, cntr_num, init_fn);
}
EXPORT_SYMBOL(lprocfs_job_stats_init);

/**
 * lprocfs_job_stats_fini() - tear down job_stats of an MDT or OST
 * @obd: server device whose proc directory is already removed
 */
void lprocfs_job_stats_fini(struct obd_device *obd)
{
	struct obd_job_stats *stats;

	stats = &obd2obt(obd)->obt_jobstats;
	if (!stats->ojs_cntr_num)
		return;

	lprocfs_jobstats_fini(stats);
	stats->ojs_cntr_num = 0;
}
EXPORT_SYMBOL(lprocfs_job_stats_fini);

/**
 * lprocfs_job_stats_log() - add @amount to counter @event of job @jobid
 * @obd: MDT or OST device
 * @jobid: job identifier taken from the request
 * @event: counter index
 * @amount: value to add to the counter
 *
 * Return: see lprocfs_jobstats_log()
 */
int lprocfs_job_stats_log(struct obd_device *obd, const char *jobid,
			  int event, long amount)
{
	struct obd_job_stats *stats;

	stats = &obd2obt(obd)->obt_jobstats;

	return lprocfs_jobstats_log(stats, jobid, event, amount);
}
EXPORT_SYMBOL(lprocfs_job_stats_log);

/**
 * job_cleanup_interval_show() - sysfs job_cleanup_interval of an MDT or OST
 * @kobj: kobject of the device
 * @attr: the sysfs attribute
 * @buf: PAGE_SIZE output buffer
 *
 * Return: see lprocfs_jobstats_cleanup_interval_show()
 */
ssize_t job_cleanup_interval_show(struct kobject *kobj, struct attribute *attr,
				  char *buf)
{
	struct obd_device *obd = container_of(kobj, struct obd_device,
					      obd_kset.kobj);
	struct obd_job_stats *stats;

	stats = &obd2obt(obd)->obt_jobstats;

	return lprocfs_jobstats_cleanup_interval_show(stats, buf);
}
EXPORT_SYMBOL(job_cleanup_interval_show);

/**
 * job_cleanup_interval_store() - set job_cleanup_interval of an MDT or OST
 * @kobj: kobject of the device
 * @attr: the sysfs attribute
 * @buffer: decimal number of seconds
 * @count: length of @buffer
 *
 * Return: see lprocfs_jobstats_cleanup_interval_store()
 */
ssize_t job_cleanup_interval_store(struct kobject *kobj,
				   struct attribute *attr,
				   const char *buffer, size_t count)
{
	struct obd_device *obd = container_of(kobj, struct obd_device,
					      obd_kset.kobj);
	struct obd_job_stats *stats;

	stats = &obd2obt(obd)->obt_jobstats;

	return lprocfs_jobstats_cleanup_interval_store(stats, buffer, count);
}
EXPORT_SYMBOL(job_cleanup_interval_store);
#endif /* CONFIG_LUSTRE_FS_SERVER */
#endif /* CONFIG_PROC_FS */
