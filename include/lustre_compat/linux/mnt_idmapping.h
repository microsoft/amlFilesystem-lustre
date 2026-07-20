/* SPDX-License-Identifier: GPL-2.0 */

/*
 * This file is part of Lustre, http://www.lustre.org/
 *
 * Compatibility for VFS idmapped mounts.
 *
 * Lustre is written against the current mainline API: a "struct mnt_idmap *"
 * is passed from the VFS method down to the wire packers, and uid/gid are
 * translated with the vfs{u,g}id_t helpers.  That API arrived in steps:
 *
 *   v5.11-rc4-1-ga6435940b62f   idmapped mounts; inode_operations members
 *                               gain a "struct user_namespace *";
 *                               kuid_from_mnt(), i_uid_into_mnt()
 *   v5.16-rc3-2-ga793d79ea3e0   <linux/mnt_idmapping.h>
 *   v5.16-rc3-4-g1ac2a4104968   mapped_kuid_user() replaces kuid_from_mnt()
 *   v5.19-rc3-1-g1e5267cd0895   vfsuid_t/vfsgid_t, from_vfsuid()
 *   v6.2-rc1-4-gb74d24f7a74f    "struct mnt_idmap *" replaces
 *                               "struct user_namespace *"; nop_mnt_idmap
 *
 * Lustre still builds against v4.18 (RHEL8), which has none of it, so the
 * helpers below provide the current names on top of what the kernel has.
 * On a kernel without idmapped mounts the idmap is always &nop_mnt_idmap
 * and each helper is the identity.
 *
 * The mnt_idmap() accessor cannot be provided: before v6.3 "mnt_idmap" is
 * an object-like macro that names the type, so it cannot also be a
 * function-like macro.  Take the idmap from the VFS method or from
 * file_mnt_idmap() instead of from a vfsmount.
 */

#ifndef __LUSTRE_COMPAT_LINUX_MNT_IDMAPPING_NEXT_H__
#define __LUSTRE_COMPAT_LINUX_MNT_IDMAPPING_NEXT_H__
#if __has_include_next("linux/mnt_idmapping.h")
#include_next <linux/mnt_idmapping.h>
#endif
#endif

/*
 * The kernel's <linux/fs.h> includes <linux/mnt_idmapping.h>, which is this
 * file, before struct inode is complete.  Define the helpers below only
 * after the kernel's fs.h is done: the compat <linux/fs.h> includes this
 * file again at that point.
 */
#include <linux/fs.h>

#if defined(__LUSTRE_COMPAT_LINUX_FS_H_READY__) && \
	!defined(__LUSTRE_COMPAT_LINUX_MNT_IDMAPPING_H__)
#define __LUSTRE_COMPAT_LINUX_MNT_IDMAPPING_H__

#include <linux/cred.h>
#include <linux/uidgid.h>

/*
 * Before v6.3 the VFS passed the idmap as a "struct user_namespace *".
 * Alias the type instead of declaring a new one: llite stores its methods
 * in inode_operations, so the prototypes must match the kernel's.
 */
#ifndef HAVE_MNT_IDMAP_ARG
#define mnt_idmap	user_namespace
#define nop_mnt_idmap	init_user_ns
#endif

/**
 * ll_kuid_from_idmap() - map a caller's kuid to the filesystem's kuid
 * @idmap: idmap of the mount the caller came through
 * @fs_userns: user namespace of the filesystem
 * @kuid: an id of the caller, e.g. current_fsuid()
 *
 * This is what mapped_fsuid() does for current_fsuid().  The kernel helper
 * is not used because its name and arguments changed in v5.13, v5.17 and
 * v6.3.
 *
 * Return: the kuid to store in the filesystem, or INVALID_UID if @kuid has
 * no mapping in @idmap
 */
static inline kuid_t ll_kuid_from_idmap(struct mnt_idmap *idmap,
					struct user_namespace *fs_userns,
					kuid_t kuid)
{
#if defined(HAVE_VFSUID_T)
	return from_vfsuid(idmap, fs_userns, VFSUIDT_INIT(kuid));
#elif defined(HAVE_MAPPED_KUID_USER)
	return mapped_kuid_user(idmap, fs_userns, kuid);
#elif defined(HAVE_KUID_FROM_MNT)
	return kuid_from_mnt(idmap, kuid);
#else
	return kuid;
#endif
}

/* ll_kgid_from_idmap() is ll_kuid_from_idmap() for a gid */
static inline kgid_t ll_kgid_from_idmap(struct mnt_idmap *idmap,
					struct user_namespace *fs_userns,
					kgid_t kgid)
{
#if defined(HAVE_VFSUID_T)
	return from_vfsgid(idmap, fs_userns, VFSGIDT_INIT(kgid));
#elif defined(HAVE_MAPPED_KUID_USER)
	return mapped_kgid_user(idmap, fs_userns, kgid);
#elif defined(HAVE_KUID_FROM_MNT)
	return kgid_from_mnt(idmap, kgid);
#else
	return kgid;
#endif
}

#endif /* __LUSTRE_COMPAT_LINUX_MNT_IDMAPPING_H__ */
