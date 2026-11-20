// SPDX-License-Identifier: GPL-2.0

/* This file is part of Lustre, http://www.lustre.org/ */

#ifndef _LINUX_PANIC_NOTIFIER_LUSTRE_H
#define _LINUX_PANIC_NOTIFIER_LUSTRE_H

/* Items in kernel.h got moved into its own header */
#ifdef HAVE_PANIC_NOTIFIER_H
#include_next <linux/panic_notifier.h>
#else
#include <linux/kernel.h>
#endif

#endif
