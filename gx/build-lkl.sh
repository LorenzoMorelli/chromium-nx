#!/bin/bash
# Rebuilds the LKL kernel gx links against, with the options gx needs on top
# of LKL's defconfig.
#
#   docker exec lkl-gx bash /project/gx/build-lkl.sh
set -eu

SRC=$(cd "$(dirname "$0")" && pwd)
LINUX=${LINUX:-/work/linux}
CROSS=aarch64-linux-gnu-
# UNIX: AF_UNIX sockets and socketpair(), which curl's resolver thread needs.
# The others are what Chromium expects of any Linux: timerfd, signalfd, file
# locks, inotify, and fadvise/madvise. FUSE_FS: folders of the host's (the
# SD card's) in the guest, served by gfuse.c. SQUASHFS with zstd: the root
# image packed, half of what the card is read for at the start.
OPTIONS="UNIX TIMERFD SIGNALFD FILE_LOCKING INOTIFY_USER ADVISE_SYSCALLS FUSE_FS SQUASHFS SQUASHFS_ZSTD"
# What LKL's defconfig has and gx has no use for. Each of these keeps threads
# of the kernel waiting, every one of them a thread of the host, and Horizon
# gives an application 96 threads in all: a browser needs most of them.
WITHOUT="XFS_FS BTRFS_FS BLK_DEV_NVME NVME_CORE IPV6"

cd "$LINUX"
# Not all the processors (JOBS to say how many): a build at full width has
# frozen the PC it runs on.
build() { nice -n 15 make -C tools/lkl CROSS_COMPILE=$CROSS -j"${JOBS:-4}" >/tmp/lkl-build.log 2>&1 ||
	{ tail -n 40 /tmp/lkl-build.log; exit 1; }; }

# gx's changes to the kernel, once: fewer threads of its own (lkl-threads.patch).
if git apply --check "$SRC/lkl-threads.patch" 2>/dev/null; then
	git apply "$SRC/lkl-threads.patch"
fi
git apply --reverse --check "$SRC/lkl-threads.patch" 2>/dev/null ||
	{ echo "lkl-threads.patch is neither applied nor applicable"; exit 1; }
# And its disks read more than a page per request (lkl-disk-segments.patch).
if git apply --check "$SRC/lkl-disk-segments.patch" 2>/dev/null; then
	git apply "$SRC/lkl-disk-segments.patch"
fi
git apply --reverse --check "$SRC/lkl-disk-segments.patch" 2>/dev/null ||
	{ echo "lkl-disk-segments.patch is neither applied nor applicable"; exit 1; }

# The first build is what creates .config from the defconfig.
[ -e .config ] || build
for opt in $OPTIONS; do
	scripts/config --enable "$opt"
done
for opt in $WITHOUT; do
	scripts/config --disable "$opt"
done
make ARCH=lkl olddefconfig >/dev/null
for opt in $OPTIONS; do
	grep -q "^CONFIG_$opt=y" .config || { echo "CONFIG_$opt did not stick"; exit 1; }
done
build
ls -la tools/lkl/liblkl.a
