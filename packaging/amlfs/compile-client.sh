#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Run in a disposable export or DKMS build directory, never the checkout.
set -euo pipefail
kernel=${1:?kernel release required}
headers=$(realpath "/lib/modules/$kernel/build")
grep -Fx "#define UTS_RELEASE \"$kernel\"" \
	"$headers/include/generated/utsrelease.h" || exit 1
if command -v ofed_info >/dev/null; then
	echo "Only in-kernel RDMA is supported by this recipe" >&2
	exit 1
fi
args=(--enable-client --disable-server --disable-ldiskfs --without-zfs
	--disable-tests --disable-iokit --disable-mpitests --disable-doc
	--disable-gss --disable-gss-keyring --disable-dependency-tracking
	--enable-quota --with-o2ib=yes --with-systemdsystemunitdir=no
	--prefix=/usr --sbindir=/usr/sbin --sysconfdir=/etc
	--enable-modules --with-linux="$headers" --with-linux-obj="$headers"
	--with-kmp-moddir=updates/amlfs-lustre)
if [[ -f /etc/debian_version ]]; then
	args+=(--enable-crypto)
fi
if [[ -n ${2:-} ]]; then
	args+=(--enable-utils)
else
	args+=(--disable-utils)
fi
bash ./autogen.sh
./configure "${args[@]}"
make -j"${BUILD_JOBS:-$(nproc)}"
if [[ -n ${2:-} ]]; then
	make install DESTDIR="$2"
fi
