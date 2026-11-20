// SPDX-License-Identifier: GPL-2.0

/*
 * This file is part of Lustre, http://www.lustre.org/
 */

#ifndef _LINUX_MODULEPARAM_LUSTRE_H
#define _LINUX_MODULEPARAM_LUSTRE_H

#include_next <linux/moduleparam.h>

#ifndef HAVE_PARAM_SET_UINT_MINMAX
int param_set_uint_minmax(const char *val,
			  const struct kernel_param *kp,
			  unsigned int min, unsigned int max);
#endif

#endif /* _LINUX_MODULEPARAM_LUSTRE_H */
