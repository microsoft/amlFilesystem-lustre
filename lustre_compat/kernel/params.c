// SPDX-License-Identifier: GPL-2.0+

#include <linux/moduleparam.h>

#ifndef HAVE_PARAM_SET_UINT_MINMAX
int param_set_uint_minmax(const char *val,
			  const struct kernel_param *kp,
			  unsigned int min, unsigned int max)
{
	unsigned int num;
	int ret;

	if (!val)
		return -EINVAL;

	ret = kstrtouint(val, 0, &num);
	if (ret)
		return ret;
	if (num < min || num > max)
		return -EINVAL;

	*((unsigned int *)kp->arg) = num;
	return 0;
}
EXPORT_SYMBOL_GPL(param_set_uint_minmax);
#endif
