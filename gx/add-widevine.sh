#!/bin/bash
# Puts Google's Widevine for Linux on arm64 into a browser profile image, where
# Chromium looks for what its component updater would have fetched: the
# Debian Chromium has that updater turned off for Widevine. Run after
# build-nx.sh, on the profile it laid out (or on another image given):
#
#   docker exec lkl-gx bash /project/gx/add-widevine.sh [profile.ext4 or .ext4.gz]
#
# The console unpacks profile.ext4.gz only when there is no profile.ext4 next
# to the program: remove that one from the SD card for a new profile to be used.
# Widevine is Google's and is not to be passed on: this is for one's own console.
set -eu

SRC=$(cd "$(dirname "$0")" && pwd)
IMAGE=${1:-$SRC/dist-nx/switch/chromium-nx/profile.ext4.gz}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

python3 "$SRC/fetch-widevine.py" "$WORK" >/dev/null
VERSION=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['version'])" "$WORK/manifest.json")

case $IMAGE in
*.gz) gunzip -c "$IMAGE" >"$WORK/profile.ext4" ;;
*) cp "$IMAGE" "$WORK/profile.ext4" ;;
esac
P=$WORK/profile.ext4
# The guest sees the image at /root; the browser's profile is /root/profile.
D=/profile/WidevineCdm
printf '{"Path":"/root/profile/WidevineCdm/%s"}' "$VERSION" >"$WORK/hint"
e2fsck -fy "$P" >/dev/null 2>&1 || true
for dir in /profile $D $D/$VERSION $D/$VERSION/_platform_specific $D/$VERSION/_platform_specific/linux_arm64; do
	debugfs -R "stat $dir" "$P" 2>/dev/null | grep -q "Type: directory" ||
		debugfs -w -R "mkdir $dir" "$P" >/dev/null 2>&1
done
for f in "$D/$VERSION/manifest.json:$WORK/manifest.json" \
	"$D/$VERSION/_platform_specific/linux_arm64/libwidevinecdm.so:$WORK/libwidevinecdm.so" \
	"$D/latest-component-updated-widevine-cdm:$WORK/hint"; do
	debugfs -w -R "rm ${f%%:*}" "$P" >/dev/null 2>&1 || true
	debugfs -w -R "write ${f#*:} ${f%%:*}" "$P" >/dev/null 2>&1
done
debugfs -R "stat $D/$VERSION/_platform_specific/linux_arm64/libwidevinecdm.so" "$P" 2>/dev/null |
	grep -q "Size: $(stat -c %s "$WORK/libwidevinecdm.so")" || { echo "Widevine did not make it into $IMAGE"; exit 1; }
e2fsck -fn "$P" >/dev/null 2>&1 || { echo "the profile image is not clean after the change"; exit 1; }

case $IMAGE in
*.gz) gzip -9 -c "$P" >"$IMAGE" ;;
*) cp "$P" "$IMAGE" ;;
esac
echo "Widevine $VERSION is in $IMAGE"
