// SPDX-License-Identifier: GPL-2.0

/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * Lustre target descriptions
 * These are the only exported functions, they provide some generic
 * infrastructure for target description management used by LOD/LMV
 */

#define DEBUG_SUBSYSTEM S_LOV

#include <linux/module.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/random.h>
#include <linux/sort.h>

#include <obd_class.h>
#include <obd_support.h>
#include <lustre_disk.h>
#include <lustre_fid.h>
#include <lu_object.h>
#include <lu_tgt_alloc.h>

/**
 * lu_prandom_u64_max() - returns pseudo-rand u64 number in interval [0, ep_ro)
 * @ep_ro: right open interval endpoint
 *
 * Returns a pseudo-random 64-bit number that is in interval [0, ep_ro).
 */
u64 lu_prandom_u64_max(u64 ep_ro)
{
	u64 rand = 0;

	if (ep_ro) {
#ifdef HAVE_GET_RANDOM_U32_AND_U64
		rand = get_random_u64() % ep_ro;
#elif BITS_PER_LONG == 32
		/*
		 * If ep_ro > 32-bit, first generate the high
		 * 32 bits of the random number, then add in the low
		 * 32 bits (truncated to the upper limit, if needed)
		 */
		if (ep_ro > 0xffffffffULL)
			rand = (u64)get_random_u32_below((u32)(ep_ro >> 32)) << 32;

		if (rand == (ep_ro & 0xffffffff00000000ULL))
			rand |= get_random_u32_below((u32)ep_ro);
		else
			rand |= get_random_u32();
#else
		rand = ((u64)get_random_u32() << 32 | get_random_u32()) % ep_ro;
#endif
	}

	return rand;
}
EXPORT_SYMBOL(lu_prandom_u64_max);

/**
 * lu_qos_add_tgt() - Add a new target to Quality of Service (QoS) target table.
 * @qos: lu_qos data
 * @tgt: target description
 *
 * Add a new MDT/OST target to the structure representing an OSS. Resort the
 * list of known MDSs/OSSs by the number of MDTs/OSTs attached to each MDS/OSS.
 * The MDS/OSS list is protected internally and no external locking is required.
 *
 * Return:
 * * %0 on success
 * * %-ENOMEM on error
 */
int lu_qos_add_tgt(struct lu_qos *qos, struct lu_tgt_desc *tgt)
{
	struct lu_svr_qos *svr = NULL;
	struct lu_svr_qos *tempsvr;
	struct obd_export *exp = tgt->ltd_exp;
	struct obd_uuid tmp;
	int found = 0;
	__u32 id = 0;
	int rc = 0;

	ENTRY;

	down_write(&qos->lq_rw_sem);
	/*
	 * a bit hacky approach to learn NID of corresponding connection
	 * but there is no official API to access information like this
	 * with OSD API.
	 */
	list_for_each_entry(svr, &qos->lq_svr_list, lsq_svr_list) {
		obd_str2uuid(&tmp,
			     libcfs_nidstr(&exp->exp_connection->c_peer.nid));
		if (obd_uuid_equals(&svr->lsq_uuid, &tmp)) {
			found++;
			break;
		}
		if (svr->lsq_id > id)
			id = svr->lsq_id;
	}

	if (!found) {
		OBD_ALLOC_PTR(svr);
		if (!svr)
			GOTO(out, rc = -ENOMEM);

		memcpy(&svr->lsq_uuid,
		       libcfs_nidstr(&exp->exp_connection->c_peer.nid),
		       sizeof(svr->lsq_uuid));
		++id;
		svr->lsq_id = id;
	} else {
		/* Assume we have to move this one */
		list_del(&svr->lsq_svr_list);
	}

	svr->lsq_tgt_count++;
	tgt->ltd_qos.ltq_svr = svr;

	CDEBUG(D_OTHER, "add tgt %s to server %s (%d targets)\n",
	       obd_uuid2str(&tgt->ltd_uuid), obd_uuid2str(&svr->lsq_uuid),
	       svr->lsq_tgt_count);

	/*
	 * Add sorted by # of tgts.  Find the first entry that we're
	 * bigger than...
	 */
	list_for_each_entry(tempsvr, &qos->lq_svr_list, lsq_svr_list) {
		if (svr->lsq_tgt_count > tempsvr->lsq_tgt_count)
			break;
	}
	/*
	 * ...and add before it.  If we're the first or smallest, tempsvr
	 * points to the list head, and we add to the end.
	 */
	list_add_tail(&svr->lsq_svr_list, &tempsvr->lsq_svr_list);

	set_bit(LQ_DIRTY, &qos->lq_flags);
	set_bit(LQ_DIRTY, &qos->lq_rr.lqr_flags);
out:
	up_write(&qos->lq_rw_sem);
	RETURN(rc);
}
EXPORT_SYMBOL(lu_qos_add_tgt);

/**
 * lu_qos_del_tgt() - Remove MDT/OST target from QoS table.
 * @qos: lu_qos data
 * @ltd: target description
 *
 * Removes given MDT/OST target from QoS table and releases related
 * MDS/OSS structure if no target remain on the MDS/OSS.
 *
 * Return:
 * * %0 on success
 * * %-ENOENT if no server was found
 */
int lu_qos_del_tgt(struct lu_qos *qos, struct lu_tgt_desc *ltd)
{
	struct lu_svr_qos *svr;
	int rc = 0;

	ENTRY;

	down_write(&qos->lq_rw_sem);
	svr = ltd->ltd_qos.ltq_svr;
	if (!svr)
		GOTO(out, rc = -ENOENT);

	ltd->ltd_qos.ltq_svr = NULL;
	svr->lsq_tgt_count--;
	if (svr->lsq_tgt_count == 0) {
		CDEBUG(D_OTHER, "removing server %s\n",
		       obd_uuid2str(&svr->lsq_uuid));
		list_del(&svr->lsq_svr_list);
		OBD_FREE_PTR(svr);
	}

	set_bit(LQ_DIRTY, &qos->lq_flags);
	set_bit(LQ_DIRTY, &qos->lq_rr.lqr_flags);
out:
	up_write(&qos->lq_rw_sem);
	RETURN(rc);
}
EXPORT_SYMBOL(lu_qos_del_tgt);

/**
 * lu_qos_rr_init() - Initialize round-robin allocation state
 * @lqr: round-robin state
 *
 * Return:
 * * %0 on success
 * * %-ENOMEM if the round-robin array could not be allocated
 */
int lu_qos_rr_init(struct lu_qos_rr *lqr)
{
	spin_lock_init(&lqr->lqr_alloc);
	set_bit(LQ_DIRTY, &lqr->lqr_flags);

	return lu_tgt_pool_init(&lqr->lqr_pool, 0);
}
EXPORT_SYMBOL(lu_qos_rr_init);

/**
 * lu_qos_rr_fini() - Free a round-robin array and its failure domains
 * @lqr: round-robin state
 */
void lu_qos_rr_fini(struct lu_qos_rr *lqr)
{
	lu_tgt_pool_free(&lqr->lqr_pool);
	OBD_FREE_LARGE(lqr->lqr_fdoms, lqr->lqr_fdoms_size);
	lqr->lqr_fdoms = NULL;
	OBD_FREE_PTR_ARRAY_LARGE(lqr->lqr_wsum, lqr->lqr_wsum_count);
	lqr->lqr_wsum = NULL;
}
EXPORT_SYMBOL(lu_qos_rr_fini);

/**
 * lu_qos_rr_resize() - Make room for targets in the round-robin arrays
 * @lqr: round-robin state
 * @count: number of targets
 *
 * Set the round-robin array to @count targets, for the caller to fill,
 * and make room for their weights.
 *
 * Context: caller holds lq_rw_sem for write.
 *
 * Return:
 * * %0 on success
 * * %-ENOMEM if the arrays could not be allocated
 */
int lu_qos_rr_resize(struct lu_qos_rr *lqr, unsigned int count)
{
	unsigned int old = lqr->lqr_pool.op_count;
	int rc;

	/* lu_tgt_pool_extend() only grows the array beyond op_count */
	lqr->lqr_pool.op_count = count;
	rc = lu_tgt_pool_extend(&lqr->lqr_pool, count);
	if (!rc && lqr->lqr_wsum_count < count) {
		__u64 *wsum;

		OBD_ALLOC_PTR_ARRAY_LARGE(wsum, count);
		if (wsum) {
			OBD_FREE_PTR_ARRAY_LARGE(lqr->lqr_wsum,
						 lqr->lqr_wsum_count);
			lqr->lqr_wsum = wsum;
			lqr->lqr_wsum_count = count;
		} else {
			rc = -ENOMEM;
		}
	}
	if (rc)
		lqr->lqr_pool.op_count = old;

	return rc;
}
EXPORT_SYMBOL(lu_qos_rr_resize);

/* target in @slot of the round-robin array, or NULL if it was removed */
static struct lu_tgt_desc *ltd_rr_tgt(struct lu_tgt_descs *ltd,
				      struct lu_qos_rr *lqr, unsigned int slot)
{
	__u32 idx = lqr->lqr_pool.op_array[slot];

	if (idx >= ltd->ltd_tgts_size || !test_bit(idx, ltd->ltd_tgt_bitmap))
		return NULL;

	return LTD_TGT(ltd, idx);
}

/**
 * ltd_qos_wrr_weights() - Weigh the targets for weighted round-robin
 * @ltd: target table
 * @lqr: round-robin state of the targets to allocate from
 * @stripes: number of stripes per layout
 *
 * Weigh each target in the round-robin array by ltq_avail if it is
 * ltq_usable, or 0 otherwise, and move the weights toward their average
 * by qos_prio_free (see lu_qos_weight_adjust()).  Set ltq_weight to the
 * weight that is used, for qos_*_weights.
 *
 * Context: caller holds lq_rw_sem for write.
 *
 * Return: number of indices per pass for lu_wrr_slot()
 */
unsigned int ltd_qos_wrr_weights(struct lu_tgt_descs *ltd,
				 struct lu_qos_rr *lqr, unsigned int stripes)
{
	unsigned int count = lqr->lqr_pool.op_count;
	unsigned int usable = 0;
	unsigned int shift, ticks, i;
	__u64 max_avail = 0;
	__u64 total = 0;
	__u64 avg;
	__u64 *wsum = lqr->lqr_wsum;
	struct lu_tgt_desc *tgt;

	for (i = 0; i < count; i++) {
		tgt = ltd_rr_tgt(ltd, lqr, i);
		wsum[i] = 0;
		if (tgt && tgt->ltd_qos.ltq_usable) {
			wsum[i] = tgt->ltd_qos.ltq_avail;
			max_avail = max(max_avail, wsum[i]);
			usable++;
		}
	}
	if (!usable)
		return count;

	/* MDT space * inodes can use most of 64 bits, leave room for sums */
	shift = fls64(max_avail) > 40 ? fls64(max_avail) - 40 : 0;
	for (i = 0; i < count; i++) {
		wsum[i] >>= shift;
		total += wsum[i];
	}
	avg = div_u64(total, usable);
	for (i = 0; i < count; i++)
		wsum[i] = lu_qos_weight_adjust(wsum[i], avg,
					       ltd->ltd_qos.lq_prio_free);
	ticks = lu_wrr_prepare(wsum, count, stripes);

	for (i = 0; i < count; i++) {
		__u64 prev = i ? wsum[i - 1] : 0;

		tgt = ltd_rr_tgt(ltd, lqr, i);
		if (tgt)
			tgt->ltd_qos.ltq_weight = wsum[i] - prev;
	}
	CDEBUG(D_OTHER, "want %u count %u usable %u ticks %u total weight %llu\n",
	       stripes, count, usable, ticks, count ? wsum[count - 1] : 0);

	return ticks;
}
EXPORT_SYMBOL(ltd_qos_wrr_weights);

/**
 * ltd_qos_slot() - Pick the next slot of the round-robin array by weight
 * @ltd: target table
 * @lqr: round-robin state with weights from ltd_qos_wrr_weights()
 * @lqrs: round-robin state from lu_rr_start()
 * @ticks: indices per pass from ltd_qos_wrr_weights()
 *
 * Pick the slot by weighted round-robin (see lu_wrr_slot()), or if
 * qos_wrr_enable is 0, at random in proportion to the weights.
 *
 * Context: caller holds lq_rw_sem for write.
 *
 * Return: slot, or lqr_pool.op_count if the total weight is too small
 */
unsigned int ltd_qos_slot(struct lu_tgt_descs *ltd, struct lu_qos_rr *lqr,
			  struct lu_qos_rr_stream *lqrs, unsigned int ticks)
{
	unsigned int count = lqr->lqr_pool.op_count;
	__u64 total = lqr->lqr_wsum[count - 1];
	unsigned int slot = 0, i;

	if (ltd->ltd_qos.lq_wrr_enable)
		return lu_wrr_slot(lqrs, lqr->lqr_wsum, count, ticks,
				   lu_rr_next(lqrs));
	if (!total)
		return count;

	/* draw again if the target is not usable, e.g. this layout uses it */
	for (i = 0; i < count; i++) {
		struct lu_tgt_desc *tgt;

		slot = lu_wrr_find(lqr->lqr_wsum, count,
				   lu_prandom_u64_max(total));
		tgt = ltd_rr_tgt(ltd, lqr, slot);
		if (tgt && tgt->ltd_qos.ltq_usable)
			break;
	}

	return slot;
}
EXPORT_SYMBOL(ltd_qos_slot);

/* compare NIDs by network, then address */
static int ltd_nid_cmp(const struct lnet_nid *a, const struct lnet_nid *b)
{
	return memcmp(&a->nid_type, &b->nid_type,
		      sizeof(*a) - offsetof(struct lnet_nid, nid_type));
}

/* lowest NID of @tgt, the same for all targets that fail over together */
static void ltd_tgt_failover_nid(struct lu_tgt_desc *tgt,
				 struct lnet_nid *nid)
{
	struct obd_export *exp = tgt->ltd_exp;
	struct obd_import *imp = exp->exp_obd->u.cli.cl_import;
	struct obd_import_conn *conn;

	/* sort targets without a connection last, del_conn can clear it */
	memset(nid, 0xff, sizeof(*nid));
	if (!imp)
		return;

	/* the current connection is also on imp_conn_list */
	spin_lock(&imp->imp_lock);
	list_for_each_entry(conn, &imp->imp_conn_list, oic_item)
		if (conn->oic_conn &&
		    ltd_nid_cmp(&conn->oic_conn->c_peer.nid, nid) < 0)
			*nid = conn->oic_conn->c_peer.nid;
	spin_unlock(&imp->imp_lock);
}

struct ltd_rr_nid {
	struct lnet_nid	lrn_nid;
	unsigned int	lrn_idx;
	__u32		lrn_svr;
};

static int ltd_rr_nid_cmp(const void *a, const void *b)
{
	return ltd_nid_cmp(&((const struct ltd_rr_nid *)a)->lrn_nid,
			   &((const struct ltd_rr_nid *)b)->lrn_nid);
}

static int ltd_rr_svr_nid_cmp(const void *pa, const void *pb)
{
	const struct ltd_rr_nid *a = pa, *b = pb;

	if (a->lrn_svr != b->lrn_svr)
		return a->lrn_svr < b->lrn_svr ? -1 : 1;
	return ltd_nid_cmp(&a->lrn_nid, &b->lrn_nid);
}

/**
 * ltd_rr_failover_order() - Order the round-robin array by failover group
 * @ltd: target table
 * @tgts: targets to place with lu_rr_fill()
 * @count: number of targets in @tgts
 *
 * Group the targets without a failure domain by failover group, the
 * targets with the same lowest NID of their primary and failover NIDs, so
 * that lu_rr_fill() spreads the targets that can fail over together over
 * the array, and spreads the groups by NID.  The targets of a server are
 * all put in the group of its lowest NID, since lu_rr_fill() only orders
 * the array by server if any server is in several groups.  This assumes
 * that every target of a group lists the same failover NIDs, as for HA
 * pairs.  It only orders the array, and does not limit where the stripes
 * of a layout go.
 *
 * Context: caller holds lq_rw_sem for write.
 */
void ltd_rr_failover_order(struct lu_tgt_descs *ltd, struct lu_rr_tgt *tgts,
			   unsigned int count)
{
	unsigned int groups, rank, unset, i;
	struct ltd_rr_nid *nids;

	OBD_ALLOC_PTR_ARRAY_LARGE(nids, count);
	if (!nids)
		return;

	for (unset = 0, i = 0; i < count; i++) {
		if (tgts[i].lrrt_fdom)
			continue;
		ltd_tgt_failover_nid(LTD_TGT(ltd, tgts[i].lrrt_idx),
				     &nids[unset].lrn_nid);
		nids[unset].lrn_svr = tgts[i].lrrt_svr;
		nids[unset++].lrn_idx = i;
	}
	/* e.g. if one target of a server has a different failover NID */
	sort(nids, unset, sizeof(*nids), ltd_rr_svr_nid_cmp, NULL);
	for (i = 1; i < unset; i++)
		if (nids[i].lrn_svr == nids[i - 1].lrn_svr)
			nids[i].lrn_nid = nids[i - 1].lrn_nid;
	sort(nids, unset, sizeof(*nids), ltd_rr_nid_cmp, NULL);

	for (groups = 1, i = 1; i < unset; i++)
		if (ltd_nid_cmp(&nids[i - 1].lrn_nid, &nids[i].lrn_nid))
			groups++;
	for (rank = 0, i = 0; i < unset; i++) {
		if (i && ltd_nid_cmp(&nids[i - 1].lrn_nid, &nids[i].lrn_nid))
			rank++;
		tgts[nids[i].lrn_idx].lrrt_fdom =
			lu_rr_group_order(rank, groups) + 1;
		tgts[nids[i].lrn_idx].lrrt_inferred = true;
	}
	OBD_FREE_PTR_ARRAY_LARGE(nids, count);
}
EXPORT_SYMBOL(ltd_rr_failover_order);

static void lu_tgt_qos_avail(struct lu_tgt_desc *tgt, __u64 *bavail,
			     __u64 *iavail)
{
	struct obd_statfs *sfs = &tgt->ltd_statfs;

	*bavail = READ_ONCE(sfs->os_bavail) * READ_ONCE(sfs->os_bsize);
	*iavail = READ_ONCE(sfs->os_ffree);
}

/**
 * lu_tgt_qos_avail_calc() - Calculate the QoS free space of a target
 * @tgt: target descriptor
 * @is_mdt: target table is for MDT selection (use inodes)
 *
 * Set ltq_avail, which ltd_qos_wrr_weights() uses as the weight of the
 * target.  It uses free space for OSTs, and free space times inodes for
 * MDTs.
 */
void lu_tgt_qos_avail_calc(struct lu_tgt_desc *tgt, bool is_mdt)
{
	struct lu_tgt_qos *ltq = &tgt->ltd_qos;
	__u64 bavail, iavail;

	lu_tgt_qos_avail(tgt, &bavail, &iavail);
	if (is_mdt)
		ltq->ltq_avail = (bavail >> 16) * (iavail >> 8);
	else
		ltq->ltq_avail = bavail >> 8;
}
EXPORT_SYMBOL(lu_tgt_qos_avail_calc);

/**
 * lu_tgt_descs_init() - Allocate and initialize target table.
 * @ltd: target's table to initialize
 * @is_mdt: target table for MDTs
 *
 * A helper function to initialize the target table and allocate
 * a bitmap of the available targets.
 *
 * Return:
 * * %0 on success
 * * %negative negated errno on error
 */
int lu_tgt_descs_init(struct lu_tgt_descs *ltd, bool is_mdt)
{
	mutex_init(&ltd->ltd_mutex);
	init_rwsem(&ltd->ltd_rw_sem);

	/*
	 * the tgt array and bitmap are allocated/grown dynamically as tgts are
	 * added to the LOD/LMV, see lu_tgt_descs_add()
	 */
	ltd->ltd_tgt_bitmap = bitmap_zalloc(BITS_PER_LONG, GFP_NOFS);
	if (!ltd->ltd_tgt_bitmap)
		return -ENOMEM;

	ltd->ltd_tgts_size  = BITS_PER_LONG;
	ltd->ltd_death_row = 0;
	atomic_set(&ltd->ltd_refcount, 0);

	/* Set up allocation policy (QoS and RR) */
	INIT_LIST_HEAD(&ltd->ltd_qos.lq_svr_list);
	/* in the distant past, so the first statfs update is not skipped */
	ltd->ltd_qos.lq_statfs_age = ktime_get_seconds() - 1000;
	init_rwsem(&ltd->ltd_qos.lq_rw_sem);
	set_bit(LQ_DIRTY, &ltd->ltd_qos.lq_flags);
	ltd->ltd_qos.lq_wrr_enable = true;
	ltd->ltd_is_mdt = is_mdt;
	/* MDT imbalance threshold is low to balance across MDTs
	 * relatively quickly, because each directory may result
	 * in a large number of files/subdirs created therein.
	 */
	if (is_mdt) {
		ltd->ltd_lmv_desc.ld_pattern = LMV_HASH_TYPE_DEFAULT;
		ltd->ltd_qos.lq_prio_free = LMV_QOS_DEF_PRIO_FREE * 256 / 100;
		ltd->ltd_qos.lq_threshold_rr =
			LMV_QOS_DEF_THRESHOLD_RR_PCT *
			QOS_THRESHOLD_MAX / 100;
	} else {
		ltd->ltd_qos.lq_prio_free = LOV_QOS_DEF_PRIO_FREE * 256 / 100;
		ltd->ltd_qos.lq_threshold_rr =
			LOV_QOS_DEF_THRESHOLD_RR_PCT *
			QOS_THRESHOLD_MAX / 100;
	}

	return 0;
}
EXPORT_SYMBOL(lu_tgt_descs_init);

/**
 * lu_tgt_descs_fini() - Free bitmap and target table pages.
 * @ltd: target table
 */
void lu_tgt_descs_fini(struct lu_tgt_descs *ltd)
{
	int i;

	bitmap_free(ltd->ltd_tgt_bitmap);
	for (i = 0; i < ARRAY_SIZE(ltd->ltd_tgt_idx); i++) {
		OBD_FREE_PTR(ltd->ltd_tgt_idx[i]);
		ltd->ltd_tgt_idx[i] = NULL;
	}
	ltd->ltd_tgts_size = 0;
}
EXPORT_SYMBOL(lu_tgt_descs_fini);

/**
 * lu_tgt_descs_resize() - Expand size of target table.
 * @ltd: target table
 * @newsize: new size of the table
 *
 * When the target table is full, we have to extend the table. To do so,
 * we allocate new memory with some reserve, move data from the old table
 * to the new one and release memory consumed by the old table.
 *
 * Return:
 * * %0 on success
 * * %-ENOMEM if reallocation failed
 */
static int lu_tgt_descs_resize(struct lu_tgt_descs *ltd, __u32 newsize)
{
	unsigned long *new_bitmap, *old_bitmap = NULL;

	/* someone else has already resize the array */
	if (newsize <= ltd->ltd_tgts_size)
		return 0;

	new_bitmap = bitmap_zalloc(newsize, GFP_NOFS);
	if (!new_bitmap)
		return -ENOMEM;

	if (ltd->ltd_tgts_size > 0) {
		/* the bitmap already exists, copy data from old one */
		bitmap_copy(new_bitmap, ltd->ltd_tgt_bitmap,
			    ltd->ltd_tgts_size);
		old_bitmap = ltd->ltd_tgt_bitmap;
	}

	ltd->ltd_tgts_size  = newsize;
	ltd->ltd_tgt_bitmap = new_bitmap;

	bitmap_free(old_bitmap);

	CDEBUG(D_CONFIG, "tgt size: %d\n", ltd->ltd_tgts_size);

	return 0;
}

/**
 * ltd_add_tgt() - Add new target to target table.
 * @ltd: target table
 * @tgt: new target desc
 *
 * Extend target table if it's full, update target table and bitmap.
 * Notice we need to take ltd_rw_sem exclusively before entry to ensure
 * atomic switch.
 *
 * Return:
 * * %0 on success
 * * %-ENOMEM if reallocation failed or %-EEXIST if target existed
 */
int ltd_add_tgt(struct lu_tgt_descs *ltd, struct lu_tgt_desc *tgt)
{
	__u32 index = tgt->ltd_index;
	int rc;

	ENTRY;

	if (index >= ltd->ltd_tgts_size) {
		__u32 newsize = 1;

		if (index > TGT_PTRS * TGT_PTRS_PER_BLOCK)
			RETURN(-ENFILE);

		while (newsize < index + 1)
			newsize = newsize << 1;

		rc = lu_tgt_descs_resize(ltd, newsize);
		if (rc)
			RETURN(rc);
	} else if (test_bit(index, ltd->ltd_tgt_bitmap)) {
		RETURN(-EEXIST);
	}

	if (ltd->ltd_tgt_idx[index / TGT_PTRS_PER_BLOCK] == NULL) {
		OBD_ALLOC_PTR(ltd->ltd_tgt_idx[index / TGT_PTRS_PER_BLOCK]);
		if (ltd->ltd_tgt_idx[index / TGT_PTRS_PER_BLOCK] == NULL)
			RETURN(-ENOMEM);
	}

	LTD_TGT(ltd, tgt->ltd_index) = tgt;
	set_bit(tgt->ltd_index, ltd->ltd_tgt_bitmap);

	ltd->ltd_lov_desc.ld_tgt_count++;
	if (tgt->ltd_active)
		ltd->ltd_lov_desc.ld_active_tgt_count++;

	RETURN(0);
}
EXPORT_SYMBOL(ltd_add_tgt);

/**
 * ltd_del_tgt() - Delete target from target table
 * @ltd: target table
 * @tgt: target desc to be deleted
 */
void ltd_del_tgt(struct lu_tgt_descs *ltd, struct lu_tgt_desc *tgt)
{
	lu_qos_del_tgt(&ltd->ltd_qos, tgt);
	LTD_TGT(ltd, tgt->ltd_index) = NULL;
	clear_bit(tgt->ltd_index, ltd->ltd_tgt_bitmap);
	ltd->ltd_lov_desc.ld_tgt_count--;
	if (tgt->ltd_active)
		ltd->ltd_lov_desc.ld_active_tgt_count--;
}
EXPORT_SYMBOL(ltd_del_tgt);

/**
 * ltd_qos_same_space() - Whether targets have about the same free space
 * @ltd: target table
 * @pool: targets to check, or NULL for all targets of @ltd
 *
 * Also sum the free space and inodes of each server for qos_*_weights,
 * if @pool is NULL.
 *
 * Context: caller holds lq_rw_sem for write.
 *
 * Return: true if the free space of the active targets, and the free
 * inodes of MDTs, are within qos_threshold_rr of each other
 */
bool ltd_qos_same_space(struct lu_tgt_descs *ltd,
			const struct lu_tgt_pool *pool)
{
	unsigned int keep = QOS_THRESHOLD_MAX - ltd->ltd_qos.lq_threshold_rr;
	unsigned int count = pool ? pool->op_count : ltd->ltd_tgts_size;
	__u64 ba_min = U64_MAX, ba_max = 0;
	__u64 ia_min = U64_MAX, ia_max = 0;
	struct lu_tgt_desc *tgt;
	struct lu_svr_qos *svr;
	unsigned int i;
	__u64 ba, ia;

	if (!pool)
		list_for_each_entry(svr, &ltd->ltd_qos.lq_svr_list,
				    lsq_svr_list)
			svr->lsq_bavail = svr->lsq_iavail = 0;

	for (i = 0; i < count; i++) {
		__u32 idx = pool ? pool->op_array[i] : i;

		if (idx >= ltd->ltd_tgts_size ||
		    !test_bit(idx, ltd->ltd_tgt_bitmap))
			continue;
		tgt = LTD_TGT(ltd, idx);
		if (!tgt->ltd_active)
			continue;

		/* scaled down as for ltq_avail, to avoid overflow */
		lu_tgt_qos_avail(tgt, &ba, &ia);
		ba >>= ltd->ltd_is_mdt ? 16 : 8;
		ia >>= 8;
		if (!ba)
			continue;

		ba_min = min(ba, ba_min);
		ba_max = max(ba, ba_max);
		if (!pool) {
			tgt->ltd_qos.ltq_svr->lsq_bavail += ba;
			tgt->ltd_qos.ltq_svr->lsq_iavail += ia;
		}
		if (ltd->ltd_is_mdt && ia) {
			ia_min = min(ia, ia_min);
			ia_max = max(ia, ia_max);
		}
	}

	return ba_max * keep / QOS_THRESHOLD_MAX < ba_min &&
	       ia_max * keep / QOS_THRESHOLD_MAX < ia_min;
}
EXPORT_SYMBOL(ltd_qos_same_space);

/**
 * ltd_qos_space_calc() - Check whether QoS allocation is needed
 * @ltd: target table
 *
 * After the configuration, the active targets, or their statfs change
 * (LQ_DIRTY), check whether all targets have about the same free space.
 *
 * Context: caller holds lq_rw_sem for write.
 *
 * Return:
 * * %0 if the targets should be allocated by QoS
 * * %-EAGAIN if there are too few targets, or they have the same space
 */
int ltd_qos_space_calc(struct lu_tgt_descs *ltd)
{
	struct lu_qos *qos = &ltd->ltd_qos;

	if (test_bit(LQ_DIRTY, &qos->lq_flags)) {
		if (ltd->ltd_lov_desc.ld_active_tgt_count < 2)
			return -EAGAIN;
		if (ltd_qos_same_space(ltd, NULL))
			set_bit(LQ_SAME_SPACE, &qos->lq_flags);
		else
			clear_bit(LQ_SAME_SPACE, &qos->lq_flags);
		clear_bit(LQ_DIRTY, &qos->lq_flags);
	}

	return test_bit(LQ_SAME_SPACE, &qos->lq_flags) ? -EAGAIN : 0;
}
EXPORT_SYMBOL(ltd_qos_space_calc);
