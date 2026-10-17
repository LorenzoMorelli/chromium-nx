#!/bin/bash
# Builds a Homebrew Loader whose programs get a 39-bit address space (512 GB)
# instead of the stock 36 bits (64 GB), which Chromium's allocators do not fit
# in, and all four cores (CORES=4, the default; CORES=3 for the stock three:
# the fourth is the system's, which gx shares with its services): it replaces
# atmosphere/hbl.nsp on the SD card. Keep the original.
#
#   docker exec lkl-gx-nx bash /project/gx/build-hbl.sh
set -eu

export DEVKITPRO=/opt/devkitpro
export PATH=$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH

SRC=$(cd "$(dirname "$0")" && pwd)
HBL=${HBL:-/work/nx-hbloader}
VERSION=v2.4.5

[ -d "$HBL" ] || git clone -q --depth 1 --branch $VERSION https://github.com/switchbrew/nx-hbloader.git "$HBL"
cd "$HBL"
git checkout -q hbl.json
# 3 is the 39-bit address space; the handle table is at its largest because
# every shared memory object and every thread of the guest takes a handle.
sed -i 's/"address_space_type": 1,/"address_space_type": 3,/' hbl.json
if [ "${CORES:-4}" = 4 ]; then
	sed -i 's/"highest_cpu_id": 2,/"highest_cpu_id": 3,/' hbl.json
	grep -q '"highest_cpu_id": 3,' hbl.json || { echo "highest_cpu_id not found in hbl.json"; exit 1; }
fi
python3 - <<'PY'
import re
s = open("hbl.json").read()
t = re.sub(r'("type": "handle_table_size",\s*"value": )512', r'\g<1>1023', s)
assert t != s and '"address_space_type": 3,' in t
open("hbl.json", "w").write(t)
PY
make clean >/dev/null
make >/dev/null 2>&1 || { make; exit 1; }
mkdir -p "$SRC/dist-hbl/atmosphere"
cp hbl.nsp "$SRC/dist-hbl/atmosphere/hbl${CORES:+-${CORES}cores}.nsp"
ls -la "$SRC/dist-hbl/atmosphere/"
