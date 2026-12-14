FROM debian:12
# The archive as it was on one day, so that the same Chromium comes every time:
# libgxvideo.so knows where things are in its FFmpeg (guest/video.c), and that
# changes from one version to the next. This day has 154.0.8037.92.
ARG SNAPSHOT=20261011T000000Z
RUN rm -f /etc/apt/sources.list.d/debian.sources && printf '%s\n' \
    "deb http://snapshot.debian.org/archive/debian/$SNAPSHOT bookworm main" \
    "deb http://snapshot.debian.org/archive/debian/$SNAPSHOT bookworm-updates main" \
    "deb http://snapshot.debian.org/archive/debian-security/$SNAPSHOT bookworm-security main" \
    >/etc/apt/sources.list && echo 'Acquire::Check-Valid-Until "false";' >/etc/apt/apt.conf.d/99snapshot
# arm64 packages give the tests real programs to run (curl and its libraries),
# and gx itself the libraries it loads at run time (Mesa for EGL and GLES).
RUN dpkg --add-architecture arm64
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential gcc-aarch64-linux-gnu libc6-dev-arm64-cross qemu-user-static \
    flex bison bc libelf-dev python3 git make rsync cpio ca-certificates file gdb-multiarch curl:arm64 \
    libegl1:arm64 libgles2:arm64 libegl-mesa0:arm64 libgl1-mesa-dri:arm64 libegl-dev:arm64 libgles-dev:arm64 \
    libavcodec-dev:arm64 libavutil-dev:arm64 \
    chromium:arm64 chromium-headless-shell:arm64 chromium-shell:arm64 fonts-dejavu-core tzdata e2fsprogs squashfs-tools \
    libxkbcommon-tools xkb-data \
    && rm -rf /var/lib/apt/lists/*
# qemu-user from Debian 13 in place of Debian 12's 7.2: that one keeps a record
# for every page of what the guest reserves, and gx reserves hundreds of
# gigabytes; Chromium took 6 GB of the machine in a minute. Static, so it runs
# here as it is.
ARG QEMU_DEB=http://snapshot.debian.org/archive/debian/$SNAPSHOT/pool/main/q/qemu/qemu-user_10.0.13+ds-0+deb13u1_amd64.deb
RUN cd /tmp && python3 -c "import sys,urllib.request; urllib.request.urlretrieve(sys.argv[1], 'qemu.deb')" "$QEMU_DEB" \
    && ar x qemu.deb data.tar.xz \
    && tar xf data.tar.xz ./usr/bin/qemu-aarch64 \
    && install -m 755 usr/bin/qemu-aarch64 /usr/local/bin/qemu-aarch64-static \
    && rm -rf /tmp/qemu.deb /tmp/data.tar.xz /tmp/usr \
    && qemu-aarch64-static --version
WORKDIR /project
