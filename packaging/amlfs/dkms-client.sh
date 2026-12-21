#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
set -euo pipefail
module=amlfs-lustre-client
tree=/var/lib/dkms/$module
source_dir=/usr/share/amlfs-lustre/dkms
version=${1:?native package version or remove required}
action=${2:-install}

fail()
{
	echo "AMLFS DKMS: $*" >&2
	exit 1
}

verify_kernel()
{
	local status
	status=$(dkms status -m "$module" -v "$version" -k "$1")
	[[ $status == *": installed" ]] ||
		fail "$module/$version is not installed for $1: $status"
}

has_image()
{
	[[ -f /boot/vmlinuz-$1 || -f /lib/modules/$1/vmlinuz ||
	   -f /lib/modules/$1/modules.builtin ]]
}

retired_kernel()
{
	local old=$1 k=$2 dir=/lib/modules/$2 phase=$3
	local build=$tree/$1/$2/x86_64 link=$tree/kernel-$2-x86_64
	local cached file

	if [[ $(readlink -f "$link") == "$build" ]]; then
		[[ ! -L $dir && ! -L $dir/updates &&
		   ! -L $dir/updates/amlfs-lustre ]] ||
			fail "unexpected module directory for $k"
		# A missing cache entry must not hide an installed module.
		for file in "$dir/updates/amlfs-lustre"/*.ko*; do
			[[ -e $file || -L $file ]] || continue
			cached=$build/module/${file##*/}
			[[ $file == *.ko.xz && -f $file && ! -L $file &&
			   -f $cached && ! -L $cached ]] ||
				fail "unexpected retired module: $file"
			cmp -s -- "$cached" "$file" ||
				fail "modified retired module: $file"
		done
	fi
	[[ $phase != check ]] || return 0
	# AL3 DKMS 3.0.11 infers compression from the now-removed modules.dep.
	dkms remove -m "$module" -v "$old" -k "$k" --no-depmod \
		--directive=module_compressed_suffix=.xz
	[[ ! -d $build ]] || fail "DKMS did not remove $old for $k"
}

if [[ $action == kernel ]]; then
	# Drain the RPM file list, ignoring unrelated module installations.
	grep -E '^/lib/modules/[^/]+/(modules\.builtin|build)$' >/dev/null ||
		exit 0
fi

kernels=()
for dir in /lib/modules/*; do
	k=${dir##*/}
	has_image "$k" || continue
	kernels+=("$k")
	if [[ $action == verify ]]; then
		verify_kernel "$k"
	elif [[ $version != remove ]]; then
		# AL3 can replace kernel-devel while keeping a fallback kernel.
		# Only a registration for this exact DKMS version can reuse it.
		if [[ $action == kernel && -L $tree/$version/source ]]; then
			status=$(dkms status -m "$module" -v "$version" -k "$k")
			[[ $status != *": installed" ]] || continue
		fi
		headers=$dir/build/include/generated/utsrelease.h
		grep -Fxq "#define UTS_RELEASE \"$k\"" "$headers" ||
			fail "missing or mismatched headers for $k"
	fi
done

running=$(uname -r)
if [[ $version != remove ]]; then
	((${#kernels[@]})) || fail "no installed kernel found"
	[[ $action != verify ]] || exit 0
	# DKMS copies this tree to /usr/src. Retain the previous copy across
	# package unpack, including when a later build fails.
	if [[ ! -L $tree/$version/source ]]; then
		# Azure Linux's dkms RPM does not create the default tree.
		mkdir -p /var/lib/dkms
		dkms add "$source_dir"
	fi
	for k in "${kernels[@]}"; do
		status=$(dkms status -m "$module" -v "$version" -k "$k")
		case "$status" in
		*": installed"|*": built") continue ;;
		esac
		dkms build -m "$module" -v "$version" -k "$k"
	done
	# Do not replace even one kernel's files until all builds succeeded.
	for k in "${kernels[@]}"; do
		status=$(dkms status -m "$module" -v "$version" -k "$k")
		if [[ $status != *": installed" ]]; then
			dkms install --force -m "$module" -v "$version" -k "$k"
		fi
		verify_kernel "$k"
	done
fi

cleanup_registration()
{
	local registration=$1 phase=$2 old copy abi k
	old=$(basename "$(dirname "$registration")")
	[[ $old != "$version" ]] || return 0
	copy=/usr/src/$module-$old
	[[ ! -L $tree/$old && $(readlink "$registration") == "$copy" &&
	   -f $copy/amlfs-compile.sh ]] || fail "unknown source: $registration"
	if [[ $old == *.azl3 ]]; then
		for abi in "$tree/$old"/[0-9]*.azl3; do
			[[ -d $abi ]] || continue
			[[ ! -L $abi && ! -L $abi/x86_64 &&
			   ! -L $abi/x86_64/module ]] ||
				fail "unexpected build: $abi"
			k=${abi##*/}
			has_image "$k" && continue
			if [[ ! -d $abi/x86_64/module ]]; then
				[[ $tree/kernel-$k-x86_64 -ef $abi/x86_64 ]] ||
					continue
				fail "missing retired module cache for $k"
			fi
			if [[ $k == "$running" ]]; then
				[[ $version != remove ]] ||
					fail "boot a retained kernel" \
						"before removing $module"
				echo "AMLFS DKMS: retaining $old" \
					"for running kernel $k" >&2
				return 0
			fi
			retired_kernel "$old" "$k" "$phase"
		done
	fi
	[[ $phase != check ]] || return 0
	if [[ -L $registration ]]; then
		dkms remove -m "$module" -v "$old" --all
	fi
	[[ ! -L $registration ]] || fail "DKMS still references $copy"
	rm -r -- "$copy"
}

# Refuse a final erase before unregistering any version, regardless of
# directory order. Recheck each registration when actually removing it.
for phase in check remove; do
	[[ $phase != check || $version == remove ]] || continue
	for registration in "$tree"/*/source; do
		[[ -L $registration ]] || continue
		cleanup_registration "$registration" "$phase"
	done
done
for k in "${kernels[@]}"; do
	/usr/lib/amlfs-lustre/refresh-kernel "$k"
done
