#!/bin/bash
# Makes the two build containers from nothing, and the kernel they share:
#   lkl-gx     Debian 12 with arm64 packages (Dockerfile): the PC test bench
#              and Chromium's root images
#   lkl-gx-nx  devkitA64 (Dockerfile.nx): the NRO and the loader
# Both have this repository on /project and the "lklwork" volume on /work.
#
#   bash gx/docker/setup.sh
#
# Then the builds of the README, in its order.
set -eu

DOCKER=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$DOCKER/../.." && pwd)
# The LKL the project was made with (Linux 6.12, July 2026).
LKL_COMMIT=${LKL_COMMIT:-6bce81422a8a420389c1b100d7e0473e066638b6}

docker build -t lkl-gx -f "$DOCKER/Dockerfile" "$DOCKER"
docker build -t lkl-gx-nx -f "$DOCKER/Dockerfile.nx" "$DOCKER"
docker volume create lklwork >/dev/null

for name in lkl-gx lkl-gx-nx; do
	if docker container inspect "$name" >/dev/null 2>&1; then
		echo "$name exists already: left as it is (docker rm -f $name to make it again)"
	else
		docker run -d --name "$name" -v "$REPO:/project" -v lklwork:/work "$name" sleep infinity >/dev/null
	fi
done
# Chromium under qemu takes gigabytes: past this, it is what gets stopped,
# rather than the whole machine swapping.
docker update --memory="${BENCH_MEMORY:-6g}" --memory-swap="${BENCH_MEMORY:-6g}" \
	--cpus="${BENCH_CPUS:-12}" lkl-gx >/dev/null

# The kernel's sources, at that commit, on the volume.
docker exec lkl-gx bash -c "
	set -e
	if [ ! -d /work/linux ]; then
		git init -q /work/linux
		git -C /work/linux remote add origin https://github.com/lkl/linux.git
	fi
	git -C /work/linux fetch -q --depth 1 origin $LKL_COMMIT
	git -C /work/linux checkout -q $LKL_COMMIT
	git -C /work/linux log -1 --format='LKL at %h (%cd)'
"
# The Switch's libraries the NRO links against, if the image lacks them.
docker exec lkl-gx-nx bash -c '
	for lib in libavcodec.a libdav1d.a libEGL.a libdrm_nouveau.a libpng.a libturbojpeg.a; do
		[ -e /opt/devkitpro/portlibs/switch/lib/$lib ] || echo "missing: $lib"
	done
'
