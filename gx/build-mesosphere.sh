#!/bin/bash
# Builds the package3 Widevine needs: Atmosphère's own, with Mesosphere patched
# so that an invalid SVC keeps x8-x17 (gx/nx/mesosphere-invalid-svc-regs.patch).
# Neither Atmosphère's sources nor its binaries are in this repository: the
# official release and the sources of the same tag are downloaded here, the
# patch is applied and only Mesosphere's region of the official package3 is
# replaced (gx/nx/splice-mesosphere.py). The result is
# gx/dist-nx/atmosphere/package3, for sdmc:/atmosphere/package3.
#
#   docker exec lkl-gx-nx bash -c "JOBS=4 nice -n 15 bash /project/gx/build-mesosphere.sh [VERSION | PACKAGE3]"
#
# The package3 must be of the Atmosphère the console runs: another version's
# does not boot with the rest of that Atmosphère on the SD card. Each
# Atmosphère release supports the firmware up to a given version, so the
# firmware decides which Atmosphère is installed, and that one is built here:
#   VERSION   an Atmosphère release, such as 1.12.1 (the default); the
#             system settings show it as "AMS 1.12.1".
#   PACKAGE3  the official package3 copied from the console's SD card
#             (sdmc:/atmosphere/package3): its version is read from its header
#             and nothing else is downloaded for it. It must not be a package3
#             patched already.
# The patch is written for 1.12.1; on another version it may not apply, and
# then the build stops.
set -eu

export DEVKITPRO=/opt/devkitpro
export PATH=$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH

SRC=$(cd "$(dirname "$0")" && pwd)
AMS=${AMS:-/work/atmosphere}
JOBS=${JOBS:-4}
DIST=$SRC/dist-nx/atmosphere

# The release (0x38, bytes 3.2.1) and the firmware it supports up to (0x34) in
# a package3's header.
header() {
	python3 -c 'import struct, sys
d = open(sys.argv[1], "rb").read(0x40)
assert d[:4] == b"PK31", "not a package3"
fw, rel = struct.unpack_from("<II", d, 0x34)
v = lambda x: "%d.%d.%d" % (x >> 24, (x >> 16) & 0xff, (x >> 8) & 0xff)
print(v(rel) if sys.argv[2] == "release" else v(fw))' "$1" "$2"
}

ARG=${1:-1.12.1}
if [ -f "$ARG" ]; then
	PACKAGE3=$(realpath "$ARG")
	VERSION=$(header "$PACKAGE3" release)
else
	VERSION=$ARG
	PACKAGE3=
fi
WORK=${WORK:-/work/mesosphere-$VERSION}
mkdir -p "$WORK" "$DIST"

echo "== official package3 of Atmosphère $VERSION"
if [ -z "$PACKAGE3" ]; then
	PACKAGE3=$WORK/package3
	if [ ! -f "$PACKAGE3" ]; then
		URL=$(curl -sSf "https://api.github.com/repos/Atmosphere-NX/Atmosphere/releases/tags/$VERSION" |
			python3 -c 'import json, sys
for a in json.load(sys.stdin)["assets"]:
    if a["name"].startswith("atmosphere-") and a["name"].endswith(".zip"):
        print(a["browser_download_url"])') || { echo "no Atmosphère release $VERSION"; exit 1; }
		[ -n "$URL" ] || { echo "no atmosphere zip in release $VERSION"; exit 1; }
		curl -sSfL -o "$WORK/release.zip" "$URL"
		unzip -p "$WORK/release.zip" atmosphere/package3 >"$PACKAGE3.tmp"
		mv "$PACKAGE3.tmp" "$PACKAGE3"
	fi
	FOUND=$(header "$PACKAGE3" release)
	[ "$FOUND" = "$VERSION" ] || { echo "$PACKAGE3 is Atmosphère $FOUND, not $VERSION"; exit 1; }
fi
echo "Atmosphère $VERSION, for the firmware up to $(header "$PACKAGE3" firmware)"

echo "== Mesosphere $VERSION with the patch"
[ -d "$AMS" ] || git clone -q https://github.com/Atmosphere-NX/Atmosphere.git "$AMS"
cd "$AMS"
if [ "$(git describe --tags --exact-match 2>/dev/null || true)" != "$VERSION" ]; then
	# Objects of another version give link errors: the build starts clean.
	git fetch -q --tags origin
	git reset -q --hard
	git clean -qfdx
	git checkout -q "$VERSION"
fi
# The patch is applied again on a clean tree each time, so the build is the
# patch as it is in this repository.
git checkout -q HEAD -- libraries/libmesosphere
git apply "$SRC/nx/mesosphere-invalid-svc-regs.patch" ||
	{ echo "the patch does not apply to Atmosphère $VERSION: it has to be redone for it"; exit 1; }
make -j"$JOBS" -C mesosphere >/dev/null 2>&1 || { make -j"$JOBS" -C mesosphere; exit 1; }

echo "== package3"
python3 "$SRC/nx/splice-mesosphere.py" "$PACKAGE3" mesosphere/out/nintendo_nx_arm64_armv8a/release/mesosphere.bin "$DIST/package3"
ls -la "$DIST/package3"
