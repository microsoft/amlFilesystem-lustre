// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved. */

/* Client job statistics controls. */

#define DEBUG_SUBSYSTEM S_CLASS

#include <obd_class.h>
#include <lprocfs_status.h>

#ifdef CONFIG_PROC_FS

/**
 * lprocfs_cli_jobstats_init() - set up job_stats for a client device
 * @obd: osc or mdc device; without a debugfs directory it gets no job_stats
 * @cntr_num: number of counters per job
 * @init_fn: initializer for the counters of a new job
 * @reply_fn: counts a successful reply, see jobstats_reply_callback
 *
 * Creates job_stats under obd_debugfs_entry.  Counting starts once the
 * enable_job_stats attribute is set; until then the file contains only the
 * YAML header.
 * Without debugfs the device has no job_stats: the enable_job_stats
 * store returns -ENODEV and the show prints 0.
 *
 * Return:
 * * %0 - device setup can continue, with or without job statistics
 * * %-EINVAL - missing reply callback
 */
int lprocfs_cli_jobstats_init(struct obd_device *obd, int cntr_num,
			      cntr_init_callback init_fn,
			      jobstats_reply_callback reply_fn)
{
	struct client_obd *cli = &obd->u.cli;
	int rc;

	if (!reply_fn)
		return -EINVAL;

	if (IS_ERR_OR_NULL(obd->obd_debugfs_entry))
		return 0;

	rc = lprocfs_jobstats_init(&cli->cl_jobstats, obd->obd_name, NULL,
				   obd->obd_debugfs_entry, cntr_num, init_fn);
	/* Optional accounting must not prevent the device from mounting. */
	if (rc) {
		CERROR("%s: client job statistics unavailable: rc = %d\n",
		       obd->obd_name, rc);
		return 0;
	}

	obd->obd_jobstats_reply = reply_fn;

	return 0;
}
EXPORT_SYMBOL(lprocfs_cli_jobstats_init);

/**
 * lprocfs_cli_jobstats_fini() - tear down job_stats of a client device
 * @obd: device whose debugfs directory is removed and whose import is
 * invalidated, so that no reply can still be counted
 *
 * Does nothing when lprocfs_cli_jobstats_init() did not succeed.
 */
void lprocfs_cli_jobstats_fini(struct obd_device *obd)
{
	struct client_obd *cli = &obd->u.cli;

	if (!cli->cl_jobstats.ojs_cntr_num)
		return;

	WRITE_ONCE(cli->cl_enable_job_stats, false);
	obd->obd_jobstats_reply = NULL;
	lprocfs_jobstats_fini(&cli->cl_jobstats);
	cli->cl_jobstats.ojs_cntr_num = 0;
}
EXPORT_SYMBOL(lprocfs_cli_jobstats_fini);

/**
 * lprocfs_cli_jobstats_counter_init() - name the counters of a client job
 * @stats: counters of one job, at least @offset + @count of them
 * @offset: index of the first counter to initialize
 * @cntr_umask: configuration bits to leave out, see lprocfs_counter_config
 * @names: one name per counter, in enum lprocfs_jobstats_brw order first
 * @count: number of counters, more than LPROC_JS_BRW_LAST
 *
 * The two byte counters at the start of every client table are sized in
 * bytes, everything else is a latency in microseconds.
 */
void lprocfs_cli_jobstats_counter_init(struct lprocfs_stats *stats,
				       unsigned int offset,
				       enum lprocfs_counter_config cntr_umask,
				       const char * const *names,
				       unsigned int count)
{
	enum lprocfs_counter_config config;
	unsigned int i;

	for (i = 0; i < count; i++) {
		if (i == LPROC_JS_READ_BYTES || i == LPROC_JS_WRITE_BYTES)
			config = LPROCFS_TYPE_BYTES_FULL;
		else
			config = LPROCFS_TYPE_LATENCY;
		lprocfs_counter_init(stats, offset + i, config & ~cntr_umask,
				     names[i]);
	}
}
EXPORT_SYMBOL(lprocfs_cli_jobstats_counter_init);

/**
 * cli_enable_job_stats_show() - sysfs enable_job_stats of a client device
 * @kobj: kobject of the device
 * @attr: the sysfs attribute
 * @buf: PAGE_SIZE output buffer
 *
 * Return: number of bytes written
 */
ssize_t cli_enable_job_stats_show(struct kobject *kobj, struct attribute *attr,
				  char *buf)
{
	struct obd_device *obd = container_of(kobj, struct obd_device,
					      obd_kset.kobj);

	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 READ_ONCE(obd->u.cli.cl_enable_job_stats) ? 1 : 0);
}
EXPORT_SYMBOL(cli_enable_job_stats_show);

/**
 * cli_enable_job_stats_store() - switch per-job counting of a client device
 * @kobj: kobject of the device
 * @attr: the sysfs attribute
 * @buffer: 0 or 1
 * @count: length of @buffer
 *
 * Return: @count on success, %-ENODEV without job_stats, or a negative
 * errno if @buffer is not a boolean
 */
ssize_t cli_enable_job_stats_store(struct kobject *kobj, struct attribute *attr,
				   const char *buffer, size_t count)
{
	struct obd_device *obd = container_of(kobj, struct obd_device,
					      obd_kset.kobj);
	struct client_obd *cli = &obd->u.cli;
	bool val;
	int rc;

	if (!cli->cl_jobstats.ojs_cntr_num)
		return -ENODEV;

	rc = kstrtobool(buffer, &val);
	if (rc)
		return rc;

	WRITE_ONCE(cli->cl_enable_job_stats, val);

	return count;
}
EXPORT_SYMBOL(cli_enable_job_stats_store);

/**
 * cli_job_cleanup_interval_show() - sysfs job_cleanup_interval of a client
 * @kobj: kobject of the device
 * @attr: the sysfs attribute
 * @buf: PAGE_SIZE output buffer
 *
 * Return: see lprocfs_jobstats_cleanup_interval_show()
 */
ssize_t cli_job_cleanup_interval_show(struct kobject *kobj,
				      struct attribute *attr, char *buf)
{
	struct obd_device *obd = container_of(kobj, struct obd_device,
					      obd_kset.kobj);

	return lprocfs_jobstats_cleanup_interval_show(&obd->u.cli.cl_jobstats,
						      buf);
}
EXPORT_SYMBOL(cli_job_cleanup_interval_show);

/**
 * cli_job_cleanup_interval_store() - set job_cleanup_interval of a client
 * @kobj: kobject of the device
 * @attr: the sysfs attribute
 * @buffer: decimal number of seconds
 * @count: length of @buffer
 *
 * Return: see lprocfs_jobstats_cleanup_interval_store()
 */
ssize_t cli_job_cleanup_interval_store(struct kobject *kobj,
				       struct attribute *attr,
				       const char *buffer, size_t count)
{
	struct obd_device *obd = container_of(kobj, struct obd_device,
					      obd_kset.kobj);

	return lprocfs_jobstats_cleanup_interval_store(&obd->u.cli.cl_jobstats,
						       buffer, count);
}
EXPORT_SYMBOL(cli_job_cleanup_interval_store);

#endif /* CONFIG_PROC_FS */
