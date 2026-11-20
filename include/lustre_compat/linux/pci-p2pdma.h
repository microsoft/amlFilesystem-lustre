// SPDX-License-Identifier: GPL-2.0

/* This file is part of Lustre, http://www.lustre.org/ */

#ifndef _LINUX_PCI_P2PDMA_LUSTRE_H
#define _LINUX_PCI_P2PDMA_LUSTRE_H

#ifdef HAVE_IS_PCI_P2PDMA_PAGE
#include_next <linux/pci-p2pdma.h>
#else
#include <linux/mm.h>
#endif

#endif /* _LINUX_PCI_P2PDMA_LUSTRE_H */
