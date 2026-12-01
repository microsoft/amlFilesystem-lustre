// SPDX-License-Identifier: LGPL-2.1+
/*
 * Copyright (c) 2003, 2010, Oracle and/or its affiliates. All rights reserved.
 * Use is subject to license terms.
 *
 * Copyright (c) 2011, 2017, Intel Corporation.
 */
/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * lustreapi library for striped (DNE) directories
 */

/* for O_DIRECTORY */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <libgen.h> /* for dirname() */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>

#include <libcfs/util/ioctl.h>
#include <lustre/lustreapi.h>
#include <linux/lustre/lustre_ioctl.h>
#include "lustreapi_internal.h"

static int dir_stripe_limit_check(int stripe_offset, int stripe_count,
				  enum lmv_hash_type hash_type)
{
	int rc;

	if (!llapi_dir_stripe_index_is_valid(stripe_offset)) {
		rc = -EINVAL;
		llapi_error(LLAPI_MSG_ERROR, rc, "error: bad stripe offset %d",
				stripe_offset);
		return rc;
	}
	if (!llapi_dir_stripe_count_is_valid(stripe_count)) {
		rc = -EINVAL;
		llapi_error(LLAPI_MSG_ERROR, rc, "error: bad stripe count %d",
				stripe_count);
		return rc;
	}

	if (!llapi_dir_hash_type_is_valid(hash_type)) {
		rc = -EINVAL;
		llapi_error(LLAPI_MSG_ERROR, rc, "error: bad hash type %d",
				hash_type);
		return rc;
	}
	return 0;
}

static int verify_dir_param(const char *name,
			    const struct llapi_stripe_param *param)
{
	char fsname[MAX_OBD_NAME + 1] = { 0 };
	char *pool_name = param->lsp_pool;
	int rc;

	/* Make sure we are on a Lustre file system */
	rc = llapi_search_fsname(name, fsname);
	if (rc) {
		llapi_error(LLAPI_MSG_ERROR, rc,
			    "'%s' is not on a Lustre filesystem",
			    name);
		return rc;
	}

	/* Check if the stripe pattern is sane. */
	rc = dir_stripe_limit_check(param->lsp_stripe_offset,
				    param->lsp_stripe_count,
				    param->lsp_hash_type);
	if (rc != 0)
		return rc;

	/* Make sure we have a good pool */
	if (pool_name != NULL) {
		/*
		 * in case user gives the full pool name <fsname>.<poolname>,
		 * strip the fsname
		 */
		char *ptr = strchr(pool_name, '.');

		if (ptr != NULL) {
			*ptr = '\0';
			if (strcmp(pool_name, fsname) != 0) {
				*ptr = '.';
				llapi_err_noerrno(LLAPI_MSG_ERROR,
					"Pool '%s' is not on filesystem '%s'",
					pool_name, fsname);
				return -EINVAL;
			}
			pool_name = ptr + 1;
		}

		/* Make sure the pool exists and is non-empty */
		rc = llapi_search_tgt(fsname, pool_name, NULL, true);
		if (rc < 1) {
			char *err = rc == 0 ? "has no OSTs" : "does not exist";

			llapi_err_noerrno(LLAPI_MSG_ERROR, "pool '%s.%s' %s",
					  fsname, pool_name, err);
			return -EINVAL;
		}
	}

	/* sanity check of target list */
	if (param->lsp_is_specific) {
		char mdtname[MAX_OBD_NAME + 64];
		bool found = false;
		int i;

		for (i = 0; i < param->lsp_stripe_count; i++) {
			snprintf(mdtname, sizeof(mdtname), "%s-MDT%04x_UUID",
				 fsname, param->lsp_tgts[i]);
			rc = llapi_search_tgt(fsname, pool_name, mdtname, true);
			if (rc <= 0) {
				if (rc == 0)
					rc = -ENODEV;

				llapi_error(LLAPI_MSG_ERROR, rc,
					    "%s: cannot find MDT %s in %s",
					    __func__, mdtname,
					    pool_name != NULL ?
					    "pool" : "system");
				return rc;
			}

			/* Make sure stripe offset is in MDT list. */
			if (param->lsp_tgts[i] == param->lsp_stripe_offset)
				found = true;
		}
		if (!found) {
			llapi_error(LLAPI_MSG_ERROR, -EINVAL,
				    "%s: stripe offset '%d' is not in the target list",
				    __func__, param->lsp_stripe_offset);
			return -EINVAL;
		}
	}

	return 0;
}

static inline void param2lmu(struct lmv_user_md *lmu,
			     const struct llapi_stripe_param *param)
{
	lmu->lum_magic = param->lsp_is_specific ? LMV_USER_MAGIC_SPECIFIC :
						  LMV_USER_MAGIC;
	lmu->lum_stripe_count = param->lsp_stripe_count;
	lmu->lum_stripe_offset = param->lsp_stripe_offset;
	lmu->lum_hash_type = param->lsp_hash_type;
	lmu->lum_max_inherit = param->lsp_max_inherit;
	lmu->lum_max_inherit_rr = param->lsp_max_inherit_rr;
	if (param->lsp_is_specific) {
		int i;

		for (i = 0; i < param->lsp_stripe_count; i++)
			lmu->lum_objects[i].lum_mds = param->lsp_tgts[i];
	}
	if (param->lsp_pool)
		snprintf(lmu->lum_pool_name, sizeof(lmu->lum_pool_name), "%s",
			 param->lsp_pool);
}

int llapi_dir_set_default_lmv(const char *name,
			      const struct llapi_stripe_param *param)
{
	struct lmv_user_md lmu = { 0 };
	int fd;
	int rc = 0;

	rc = verify_dir_param(name, param);
	if (rc)
		return rc;

	/* TODO: default lmv doesn't support specific targets yet */
	if (param->lsp_is_specific)
		return -EINVAL;

	param2lmu(&lmu, param);

	fd = open(name, O_DIRECTORY | O_RDONLY);
	if (fd < 0) {
		rc = -errno;
		llapi_error(LLAPI_MSG_ERROR, rc, "unable to open '%s'", name);
		return rc;
	}

	rc = ioctl(fd, LL_IOC_LMV_SET_DEFAULT_STRIPE, &lmu);
	if (rc < 0) {
		char *errmsg = "stripe already set";

		rc = -errno;
		if (errno != EEXIST && errno != EALREADY)
			errmsg = strerror(errno);

		llapi_err_noerrno(LLAPI_MSG_ERROR,
				  "default dirstripe error on '%s': %s",
				  name, errmsg);
	}
	close(fd);
	return rc;
}

int llapi_dir_set_default_lmv_stripe(const char *name, int stripe_offset,
				     int stripe_count, enum lmv_hash_type hash,
				     const char *pool_name)
{
	const struct llapi_stripe_param param = {
		.lsp_stripe_count	= stripe_count,
		.lsp_stripe_offset	= stripe_offset,
		.lsp_hash_type		= hash,
		.lsp_pool		= (char *)pool_name
	};

	return llapi_dir_set_default_lmv(name, &param);
}

/**
 * llapi_dir_create() - Create a Lustre directory.
 * @name: the name of the directory to be created
 * @mode: permission of the file if it is created, see mode in open(2)
 * @param: stripe pattern of the newly created directory
 *
 * Return:
 * * %0 on success
 * * %negative errno on failure
 */
int llapi_dir_create(const char *name, mode_t mode,
		     const struct llapi_stripe_param *param)
{
	struct lmv_user_md *lmu = NULL;
	size_t lmu_size;
	struct obd_ioctl_data data = { 0 };
	char rawbuf[8192];
	char *buf = rawbuf;
	char *dirpath = NULL;
	char *namepath = NULL;
	char *dir;
	char *filename;
	int fd, rc;

	rc = verify_dir_param(name, param);
	if (rc)
		return rc;

	lmu_size = lmv_user_md_size(param->lsp_stripe_count,
				    param->lsp_is_specific ?
					 LMV_USER_MAGIC_SPECIFIC :
					 LMV_USER_MAGIC);

	lmu = calloc(1, lmu_size);
	if (lmu == NULL)
		return -ENOMEM;

	dirpath = strdup(name);
	if (!dirpath) {
		free(lmu);
		return -ENOMEM;
	}

	namepath = strdup(name);
	if (!namepath) {
		free(dirpath);
		free(lmu);
		return -ENOMEM;
	}

	param2lmu(lmu, param);

	filename = basename(namepath);
	dir = dirname(dirpath);

	data.ioc_inlbuf1 = (char *)filename;
	data.ioc_inllen1 = strlen(filename) + 1;
	data.ioc_inlbuf2 = (char *)lmu;
	data.ioc_inllen2 = lmu_size;
	data.ioc_type = mode;
	if (param->lsp_is_create)
		/* borrow obdo1.o_flags to store this flag */
		data.ioc_obdo1.o_flags = OBD_FL_OBDMDEXISTS;
	rc = llapi_ioctl_pack(&data, &buf, sizeof(rawbuf));
	if (rc) {
		llapi_error(LLAPI_MSG_ERROR, rc,
			    "error: LL_IOC_LMV_SETSTRIPE pack failed '%s'.",
			    name);
		goto out;
	}

	fd = open(dir, O_DIRECTORY | O_RDONLY);
	if (fd < 0) {
		rc = -errno;
		llapi_error(LLAPI_MSG_ERROR, rc, "unable to open '%s'", name);
		goto out;
	}

	if (ioctl(fd, LL_IOC_LMV_SETSTRIPE, buf)) {
		char *errmsg = "stripe already set";

		rc = -errno;
		if (errno != EEXIST && errno != EALREADY)
			errmsg = strerror(errno);

		llapi_err_noerrno(LLAPI_MSG_ERROR,
				  "dirstripe error on '%s': %s", name, errmsg);
	}
	close(fd);
out:
	free(namepath);
	free(dirpath);
	free(lmu);
	return rc;
}

/**
 * llapi_dir_create_foreign() - Create a foreign directory.
 * @name: the name of the directory to be created
 * @mode: permission of the file if it is created, see mode in open(2)
 * @type: foreign type to be set in LMV EA
 * @flags: foreign flags to be set in LMV EA
 * @value: foreign pattern to be set in LMV EA
 *
 * Return:
 * * %0 on success
 * * %negative errno on failure
 */
int llapi_dir_create_foreign(const char *name, mode_t mode, __u32 type,
			     __u32 flags, const char *value)
{
	struct lmv_foreign_md *lfm = NULL;
	size_t lfm_size, len;
	struct obd_ioctl_data data = { 0 };
	char rawbuf[8192];
	char *buf = rawbuf;
	char *dirpath = NULL;
	char *namepath = NULL;
	char *dir;
	char *filename;
	int fd, rc;

	len = strlen(value);
	if (len > XATTR_SIZE_MAX - offsetof(struct lmv_foreign_md, lfm_value) ||
	    len <= 0) {
		rc = -EINVAL;
		llapi_error(LLAPI_MSG_ERROR, rc,
			    "invalid LOV EA length %zu (must be 0 < len < %zu)",
			    len, XATTR_SIZE_MAX -
			    offsetof(struct lmv_foreign_md, lfm_value));
		return rc;
	}
	lfm_size = len + offsetof(struct lmv_foreign_md, lfm_value);
	lfm = calloc(1, lfm_size);
	if (lfm == NULL)
		return -ENOMEM;

	dirpath = strdup(name);
	if (!dirpath) {
		free(lfm);
		return -ENOMEM;
	}

	namepath = strdup(name);
	if (!namepath) {
		free(dirpath);
		free(lfm);
		return -ENOMEM;
	}

	lfm->lfm_magic = LMV_MAGIC_FOREIGN;
	lfm->lfm_length = len;
	lfm->lfm_type = type;
	lfm->lfm_flags = flags;
	memcpy(lfm->lfm_value, value, len);

	filename = basename(namepath);
	dir = dirname(dirpath);

	data.ioc_inlbuf1 = (char *)filename;
	data.ioc_inllen1 = strlen(filename) + 1;
	data.ioc_inlbuf2 = (char *)lfm;
	data.ioc_inllen2 = lfm_size;
	data.ioc_type = mode;
	rc = llapi_ioctl_pack(&data, &buf, sizeof(rawbuf));
	if (rc) {
		llapi_error(LLAPI_MSG_ERROR, rc,
			    "error: LL_IOC_LMV_SETSTRIPE pack failed '%s'.",
			    name);
		goto out;
	}

	fd = open(dir, O_DIRECTORY | O_RDONLY);
	if (fd < 0) {
		rc = -errno;
		llapi_error(LLAPI_MSG_ERROR, rc, "unable to open '%s'", name);
		goto out;
	}

	if (ioctl(fd, LL_IOC_LMV_SETSTRIPE, buf)) {
		char *errmsg = "stripe already set";

		rc = -errno;
		if (errno != EEXIST && errno != EALREADY)
			errmsg = strerror(errno);

		llapi_err_noerrno(LLAPI_MSG_ERROR,
				  "dirstripe error on '%s': %s", name, errmsg);
	}
	close(fd);
out:
	free(namepath);
	free(dirpath);
	free(lfm);
	return rc;
}

int llapi_dir_create_pool(const char *name, int mode, int stripe_offset,
			  int stripe_count, enum lov_pattern stripe_pattern,
			  const char *pool_name)
{
	const struct llapi_stripe_param param = {
		.lsp_stripe_count = stripe_count,
		.lsp_stripe_offset = stripe_offset,
		.lsp_stripe_pattern = stripe_pattern,
		.lsp_pool = (char *)pool_name
	};

	return llapi_dir_create(name, mode, &param);
}

static int cb_migrate_mdt_init(char *path, int p, int *dp,
			       struct find_param *param, struct dirent64 *de)
{
	struct lmv_user_md *lmu = param->fp_lmv_md;
	int tmp_p = p;
	char raw[MAX_IOC_BUFLEN] = {'\0'};
	char *rawbuf = raw;
	struct obd_ioctl_data data = { 0 };
	int ret;
	char *path_copy;
	char *filename;
	bool had_open_fd;
	bool retry = false;

	if (p == -1 && dp == NULL)
		return -EINVAL;

	if (!lmu)
		return -EINVAL;

	had_open_fd = dp && *dp != -1;
	if (had_open_fd)
		close(*dp);

	if (p == -1) {
		tmp_p = open_parent(path);
		if (tmp_p == -1) {
			*dp = -1;
			ret = -errno;
			llapi_error(LLAPI_MSG_ERROR, ret,
				    "can not open %s", path);
			return ret;
		}
	}

	path_copy = strdup(path);
	filename = basename(path_copy);

	data.ioc_inlbuf1 = (char *)filename;
	data.ioc_inllen1 = strlen(filename) + 1;
	data.ioc_inlbuf2 = (char *)lmu;
	data.ioc_inllen2 = lmv_user_md_size(lmu->lum_stripe_count,
					    lmu->lum_magic);
	/* reach bottom? */
	if (param->fp_depth == param->fp_max_depth)
		data.ioc_type = MDS_MIGRATE_NSONLY;
	ret = llapi_ioctl_pack(&data, &rawbuf, sizeof(raw));
	if (ret != 0) {
		llapi_error(LLAPI_MSG_ERROR, ret,
			    "%s: error packing ioctl data", __func__);
		goto out;
	}

migrate:
	ret = ioctl(tmp_p, LL_IOC_MIGRATE, rawbuf);
	if (ret != 0) {
		if (errno == EBUSY && !retry) {
			/*
			 * because migrate may not be able to lock all involved
			 * objects in order, for some of them it try lock, while
			 * there may be conflicting COS locks and cause migrate
			 * fail with EBUSY, hope a sync() could cause
			 * transaction commit and release these COS locks.
			 */
			sync();
			retry = true;
			goto migrate;
		} else if (errno == EALREADY) {
			if (param->fp_verbose & VERBOSE_DETAIL)
				llapi_printf(LLAPI_MSG_NORMAL,
					     "%s migrated to MDT%d already\n",
					     path, lmu->lum_stripe_offset);
			ret = 0;
		} else {
			ret = -errno;
			llapi_error(LLAPI_MSG_ERROR, ret, "%s migrate failed",
				    path);
			goto out;
		}
	} else if (param->fp_verbose & VERBOSE_DETAIL) {
		llapi_printf(LLAPI_MSG_NORMAL,
			     "migrate %s to MDT%d stripe count %d\n",
			     path, lmu->lum_stripe_offset,
			     lmu->lum_stripe_count);
	}

out:
	/* Do not get down anymore? */
	if (param->fp_depth == param->fp_max_depth) {
		/* keep a real error rather than the depth marker */
		if (ret == 0)
			ret = 1;
	} else {
		param->fp_depth++;
	}

	if (had_open_fd) {
		/*
		 * If the directory is being migration, we need
		 * close the directory after migration,
		 * so the old directory cache will be cleanup
		 * on the client side, and re-open to get the
		 * new directory handle
		 */
		*dp = open(path, O_RDONLY|O_NDELAY|O_DIRECTORY);
		if (*dp == -1) {
			ret = -errno;
			llapi_error(LLAPI_MSG_ERROR, ret,
				    "%s: Failed to open '%s'", __func__, path);
		}
	}

	if (p == -1)
		close(tmp_p);

	free(path_copy);

	return ret;
}

/*
 * The MDT finishes a migration only with the stripe count it created for the
 * target.  That can be smaller than asked for, if an MDT is inactive or not
 * accepting new directories, or if an MDS without LU-21256 shrank the count
 * to fit the MDTs.  Return that count if it is smaller than @count, else
 * @count.
 */
static __u32 migrate_mdt_fini_count(const char *path, __u32 count)
{
	struct lmv_mds_md_v1 *lmv;
	ssize_t size;

	size = getxattr(path, XATTR_NAME_LMV, NULL, 0);
	if (size < (ssize_t)sizeof(*lmv))
		return count;

	lmv = malloc(size);
	if (!lmv)
		return count;

	size = getxattr(path, XATTR_NAME_LMV, lmv, size);
	if (size >= (ssize_t)sizeof(*lmv) &&
	    __le32_to_cpu(lmv->lmv_magic) == LMV_MAGIC_V1 &&
	    lmv_hash_is_migrating(__le32_to_cpu(lmv->lmv_hash_type))) {
		__u32 offset = __le32_to_cpu(lmv->lmv_migrate_offset);

		if (offset > 0 && offset < count)
			count = offset;
	}
	free(lmv);

	return count;
}

/* dir migration finished, shrink its stripes */
static int cb_migrate_mdt_fini(char *path, int p, int *dp,
			       struct find_param *param, struct dirent64 *de)
{
	struct lmv_user_md *lmu = param->fp_lmv_md;
	int lmulen = lmv_user_md_size(lmu->lum_stripe_count, lmu->lum_magic);
	__u32 stripe_count = lmu->lum_stripe_count;
	__u32 hash_type = lmu->lum_hash_type;
	__u32 magic = lmu->lum_magic;
	int ret = 0;

	if ((de && de->d_type != DT_DIR) || (!de && *dp == -1))
		goto out;

	if (*dp != -1) {
		/*
		 * close it before setxattr because the latter may destroy the
		 * original object, and cause close fail.
		 */
		ret = close(*dp);
		*dp = -1;
		if (ret) {
			ret = -errno;
			llapi_error(LLAPI_MSG_ERROR, ret,
				    "%s: error closing '%s' before shrink",
				    __func__, path);
			goto out;
		}
	}

	lmu->lum_hash_type &= LMV_HASH_TYPE_MASK;
	ret = setxattr(path, XATTR_NAME_LMV, lmu, lmulen, 0);
	if (ret == -1 && errno == EINVAL &&
	    (lmu->lum_magic == LMV_USER_MAGIC ||
	     lmu->lum_magic == LMV_USER_MAGIC_SPECIFIC)) {
		lmu->lum_stripe_count = migrate_mdt_fini_count(path,
							       stripe_count);
		if (lmu->lum_stripe_count != stripe_count) {
			/* the MDT checks only the stripe count and hash */
			lmu->lum_magic = LMV_USER_MAGIC;
			ret = setxattr(path, XATTR_NAME_LMV, lmu,
				       sizeof(*lmu), 0);
		} else {
			errno = EINVAL;
		}
	}
	lmu->lum_magic = magic;
	lmu->lum_hash_type = hash_type;
	lmu->lum_stripe_count = stripe_count;
	if (ret == -1) {
		if (errno == EALREADY) {
			ret = 0;
		} else {
			llapi_error(LLAPI_MSG_ERROR, errno,
				    "%s: error completing migration of %s",
				    __func__, path);
			ret = -errno;
		}
	}

out:
	cb_common_fini(path, p, dp, param, de);
	return ret;
}

/*
 * The client finishes a directory migration with the stripe count it asked
 * for, and the MDT checks it against the stripes it created, so resolve -N
 * (N stripes per MDT) to a stripe count before migrating (LU-21256).
 */
static int migrate_mdt_stripe_count(const char *path, struct lmv_user_md *lmu)
{
	__s32 count = lmu->lum_stripe_count;
	int mdt_count = 0;
	int fd;
	int rc;

	if (lmu->lum_magic != LMV_USER_MAGIC ||
	    (count >= 0 && count <= LMV_MAX_STRIPES_PER_MDT))
		return 0;

	if (count < LMV_OVERSTRIPE_COUNT_MAX) {
		llapi_error(LLAPI_MSG_ERROR, -EFBIG,
			    "%s: %lld stripes per MDT is more than %d",
			    path, -(long long)count, LMV_MAX_STRIPES_PER_MDT);
		return -EFBIG;
	}

	fd = open_parent(path);
	if (fd < 0) {
		rc = -errno;
		llapi_error(LLAPI_MSG_ERROR, rc, "cannot open parent of '%s'",
			    path);
		return rc;
	}
	rc = llapi_lmv_get_uuids(fd, NULL, &mdt_count);
	close(fd);
	if (rc < 0 || mdt_count <= 0) {
		rc = rc < 0 ? rc : -ENODEV;
		llapi_error(LLAPI_MSG_ERROR, rc, "cannot get MDT count of '%s'",
			    path);
		return rc;
	}

	if (count < 0)
		count = -count * mdt_count;
	if (count > LMV_MAX_STRIPES_PER_MDT * mdt_count) {
		llapi_error(LLAPI_MSG_ERROR, -EFBIG,
			    "%s: stripe count %d is more than %d stripes per MDT on %d MDTs",
			    path, count, LMV_MAX_STRIPES_PER_MDT, mdt_count);
		return -EFBIG;
	}

	lmu->lum_stripe_count = count;
	return 0;
}

int llapi_migrate_mdt(char *path, struct find_param *param)
{
	struct lmv_user_md *lmu = param->fp_lmv_md;
	__u32 stripe_count;
	int rc;

	if (!lmu)
		return -EINVAL;

	stripe_count = lmu->lum_stripe_count;
	rc = migrate_mdt_stripe_count(path, lmu);
	if (rc)
		return rc;

	param->fp_stop_on_error = 1;
	rc = param_callback(path, cb_migrate_mdt_init, cb_migrate_mdt_fini,
			    param);
	lmu->lum_stripe_count = stripe_count;

	return rc;
}

int llapi_mv(char *path, struct find_param *param)
{
#if LUSTRE_VERSION_CODE > OBD_OCD_VERSION(2, 9, 59, 0)
	static bool printed;

	if (!printed) {
		llapi_error(LLAPI_MSG_ERROR, -ESTALE,
			  "%s() is deprecated, use llapi_migrate_mdt() instead",
			  __func__);
		printed = true;
	}
#endif
	return llapi_migrate_mdt(path, param);
}
