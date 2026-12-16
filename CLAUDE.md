# Chromium NX: development

A travel browser for the Nintendo Switch: DRM streaming (Netflix), YouTube, downloads to the SD card (to watch with NXMP), TV output. Chromium is Debian's prebuilt arm64 package and is run by **gx**: an ELF loader with the Linux kernel as a library (LKL) inside a Horizon NRO.

## Language

English is the project's language: code, comments, log messages, commit messages, documentation and these instructions. Always answer the user in the language they wrote in.

## Requirements (decided by the user)

- **Never modify Chromium**: no patches to its sources and no builds of our own. Its behaviour is changed with flags (`programs.txt`, `FULL_FLAGS` in `gx/build-chromium.sh`) or with gx's own mechanisms: libraries preloaded in the guest (`gx/guest/`, such as the video decoder), system call hooks (`gsys.c`), the injected script and the DevTools commands (`cdp.c`), the Wayland compositor (`wl.c`).
- **Widevine stays enabled and wired in**: the `openat` hook in `gsys.c`, its svcs left untouched (`gmem_leave_unpatched`), the BadSVC path in `gx/nx/exception.S`. Never remove them.
- **Forbidden**: disassembling or analysing Widevine's code, getting around its checks, emulating or interpreting it, and decoding DRM video in hardware through the CDM interface.
- **The browser does not run in debug mode**: no `--remote-debugging-port`, no open DevTools, no verbose logs. `--remote-debugging-pipe` is gx's channel and stays.
- **Memory: no fixed splits** between the parts (the host's heap, the guest's pool, shared memory, LKL). Measure first, remove gx's waste and duplicates, give back what is not used, and put general limits on Chromium only when measurements justify them; no patching the symptom run after run. A change that is a split has to be declared as one.
- **Light logs**: every line goes to the SD card under a lock and has already caused latency. Diagnostics are bounded (the first N lines, one line per report every 10/30 s, summarised counters), never per frame, packet or system call; everything that is not essential goes behind `#diag` (Switch) / `GX_DIAG=1` (PC); diagnostics are removed once they have answered.
- Code follows gx's style: comments and log messages in plain English, whole sentences ("the browser has a window at 3.9 s").
- **No third-party code or binaries in the repository**: what is not ours is downloaded and patched at build time (Atmosphère, LKL, nx-hbloader, Chromium). Only our patches and scripts are tracked.
- **General fixes, never a site's workaround**: the goal is a browser that works as on a PC. When a site misbehaves, find what the console's browser does differently and fix that in gx (the YouTube TV interface, another user agent or a site's own flags are not fixes).
- **Commits only when the user asks**, and no release unless asked (`scripts/release.py`). Copies to the console's SD card are approved by the user each time.

## How it is built

- `gx/gelf.c` loads the guest's ELFs and finds the svcs in their code; `gx/gsys.c` the system calls (most go to LKL, some gx does itself: futex, mmap, priorities, sysinfo...); `gx/gmem.c` the guest's memory (a 512 GB arena, W^X for the JIT, the pool); `gx/host_nx.c` and `nro/source/nx_host.c` the Horizon side; `gx/host_posix.c` the PC side; `gx/wl.c` the Wayland compositor; `gx/glwin.c` EGL/GL; `gx/video.c` + `gx/guest/` the host's H.264 decoder; `gx/nat.c` the network; `gx/gfuse.c` the SD card's folders in the guest; `gx/readahead.c` reading the system image ahead; `gx/cdp.c` DevTools; `gx/overlay.c` the + panel and the file picker (FreeType, the console's font); `gx/keys.h` the keyboard and mouse mode's bindings; `gx/nx/menu.c` the menu of tiles and `gx/nx/update.c` the updates from the fork's releases.
- On the SD card (`sdmc:/switch/chromium-nx/`): `chromium-nx.nro`, `chromium-full.sqfs` (the system, zstd squashfs), `profile.ext4` (a 256 MB profile, kept in memory and written behind), `programs.txt` (the menu: one entry per line, gx's options before the program; `#app` the entry of the apps added from the menu), `apps.txt` (those apps, written by gx), `downloads/`, `extensions/`, `cache/`, `tmp/` (on the card, through gfuse).
- Thread priorities, chosen after many runs: audio 0x2D, the drawing chain and the I/O threads 0x3A, the page and the workers 0x3B in time slices, whoever holds LKL's processor 0x2C. Read `docs/lessons.md` before touching them.

## Build

Two Docker containers that share the `lklwork` volume (`/work`) and mount the repository on `/project`; they are created with `bash gx/docker/setup.sh`.

- `lkl-gx` (Debian 12 arm64, qemu 10): the PC bench and Chromium's images.
- `lkl-gx-nx` (devkitA64): the NRO, LKL for the Switch, Atmosphère.

```sh
docker exec lkl-gx    bash -c "JOBS=4 nice -n 15 bash /project/gx/build-lkl.sh"   # LKL for the bench
docker exec lkl-gx    bash /project/gx/build-pc.sh [hello threads dl timers gles net curl-http curl-https]
docker exec lkl-gx    bash /project/gx/build-chromium.sh                          # system images (+ sqfs)
docker exec lkl-gx-nx bash -c "JOBS=4 nice -n 15 bash /project/gx/build-nx.sh"    # NRO -> gx/dist-nx
docker exec lkl-gx-nx bash -c "JOBS=4 nice -n 15 bash /project/gx/build-mesosphere.sh [VERSION | PACKAGE3]"  # package3 -> gx/dist-nx/atmosphere
```

- Releases: `python3 scripts/release.py [--dry-run]` publishes `gx/dist-nx` with `gh` to `LorenzoMorelli/chromium-nx` as `v<GX_VERSION>` (`gx/version.h`), with the `manifest.txt` the menu's updates read (`gx/nx/update.c`).
- Pinned versions: Debian snapshot `20261011T000000Z` = Chromium 154.0.8037.92, LKL `6bce814` (Linux 6.12), `devkitpro/devkita64:20260219`.
- Patches to LKL: `lkl-threads.patch` and `lkl-disk-segments.patch` in both kernels; `lkl-cpu-priority.patch` (hook in `nx_host.c`) only in the Switch's, so that part can only be tested on the console.
- Symbols for crashes: `gx.elf` in the NX container (`/work/gx-nx/`), `addr2line`/`nm` in `/opt/devkitpro/devkitA64/bin`; the offsets in reports are relative to the image.

## The PC bench

Chromium under qemu-user with the real gx and LKL: `build-chromium.sh full URL [flags]`, with `GX_TIMEOUT=60`, `GX_INPUT=<script>` (the simulated user, one line per action: `<ms> tap x y`, `down`/`up` for a long press, `nav <url>`, `text`, `quit`...; the syntax is in `host_input()` in `host_posix.c`), `GX_DIAG=1`, `GX_SD=` (SD folder), `GX_PRELOAD=`, `GX_NO_READAHEAD=1`. Media tests need `--autoplay-policy=no-user-gesture-required` or a tap (otherwise "audio opened, silence, closed" is autoplay being blocked). The bench does not see Widevine's svcs (qemu runs them: to watch them, `qemu -strace` through a wrapper in the PATH) and says nothing about scheduling, W^X, invalid svcs or the SD card's speed. It is CPU-bound: its absolute times do not hold for the Switch.

Without gx, for what a site sees: Debian's Chromium 154 for x86 in `/work/deb154`, run on Xvfb by `/work/yt/crun.sh SECONDS` (extra flags in `XF`), and driven over `--remote-debugging-pipe` by `/work/yt/yt.py` (a DevTools driver: a YouTube video past the minute, with switches for the console's values, the processor's slowdown, the network's log; read its head for them). The arm64 Chromium is `qemu-aarch64-static /usr/lib/chromium/chromium` in `lkl-gx`. These tools live in the container's volume, not in the repository.

## Switch and Atmosphère

- OLED with a modchip, Atmosphère started from Sphaira (39-bit address space, 4 cores). Ask the user which Atmosphère version the console runs when it matters.
- Widevine needs the **Mesosphere patch** `gx/nx/mesosphere-invalid-svc-regs.patch`: Horizon zeroes x8-x17 on an invalid svc. Without the patch Widevine falls at its first svc: `fault, exception 0x101` on `Chrome_InProcUt`, offset `0x4b65d4`, `far` = `x17` = the fd just opened (run 149). Every Atmosphère update removes it.
- Redoing it: `gx/build-mesosphere.sh` with the Atmosphère the console runs, as a version (`1.12.1`, the default; the system settings show it as "AMS 1.12.1") or as the official package3 copied from the SD card (its version is read from the header: 0x38 release, bytes 3.2.1; 0x34 the firmware it supports up to). It downloads the official release and the sources of the same tag into `/work`, applies the patch, builds Mesosphere and with `gx/nx/splice-mesosphere.py` replaces only 0x56000-0x100000 of the official package3; the output is `gx/dist-nx/atmosphere/package3` (for 1.12.1, byte for byte the one tested on 21 October). The patch applies as it is from 1.11.0 on (redone for 1.12.1 and 1.12.3). **Never Atmosphère's binaries or sources in the repository**: only the patch and the scripts.

## Runs on the console

- The SD card is reached either mounted on the PC (`/run/media/<user>/<label>/switch/chromium-nx/`) or over USB with DBI's MTP responder: `kioclient` with `mtp:/DBI MTP Responder/1: SD Card/switch/chromium-nx/`. MTP does not overwrite a file: copy the new one as `<name>.new`, read it back and compare it (`cmp`) with the build, remove the old one, then move the new one into place; on a mounted card copy as `.new`, `sync`, `cmp`, `mv`. Leave `programs.txt` and the user's files alone unless asked.
- The log of the last run is `chromium-nx.log`, the one before it `chromium-nx-prev.log`. `#diag` as a line of `programs.txt` turns the diagnostics on.
- Never stop programs you did not start.

## How a problem is found (learnt the hard way)

- **Reproduce it on the PC first, then change one thing at a time.** Debian's same Chromium 154 for x86, outside gx, played everything the console could not; giving it the console's values one by one (flags, cores, screen, client hints, heap limit, storage quota, time zone...) is what separates the causes. Debian's arm64 Chromium under qemu-aarch64 in `lkl-gx` is the same program as on the console without gx.
- **Slowness confounds everything under qemu**: the bench is tens of times slower than the console, and a site's timers (a check, a player's reload) then fail for that reason alone. Before blaming arm64 or gx, slow the x86 browser to match (DevTools' `Emulation.setCPUThrottlingRate`, 6 to 40 times) and see whether it fails the same way.
- **Sites judge, they do not fail deterministically**: run each variant at least two or three times; one run that passes or stops proves nothing (x86 Chromium with the console's values stopped once in about ten).
- **Compare on the same day**: what a site serves changes (YouTube's BotGuard scripts are renamed daily); a difference between a run today and one yesterday is not a lead until both are seen the same day. Say so when a lead was wrong, and correct the plan.
- **What LKL tells the guest about itself reaches the sites**: `uname` said the machine was "lkl" and Chromium told every site it was a 32-bit processor, which made YouTube stop every video at 60 s (fixed in `gsys.c`). Check what the guest reads of the kernel (`uname`, `/proc`, `/sys`, the time zone) against a real arm64 Linux.
- **A probe of what a page can read** (client hints, NaN bits, Math, WebAssembly, Intl, media and codecs, storage, heap, speed, frames, audio, canvas), evaluated on the console behind `#diag` and on the PC with the same script, finds what differs; then each difference is tried on the PC.
- **The diagnostics' lifecycle**: add them bounded and behind `#diag` / `GX_DIAG=1`, keep the findings in `docs/plan.md` and `docs/lessons.md` (what was ruled out too), and remove the diagnostics and the experiments' switches once they have answered; fixes found on the way stay.
- **Tools that outlive the session** go into the `lklwork` volume (`/work`), not the scratchpad, which a reboot empties. `docker exec` needs `-i` to pass a heredoc on stdin (without it, it silently does nothing). The `lkl-gx` container cannot `mount` (a tmpfs, for instance): `docker commit` it into a temporary container with `--tmpfs`, and remove both afterwards. gx on the bench only loads position-independent aarch64 programs (`-static-pie -fPIE` for a static one).

## Plan and lessons

- **Plan**: [`docs/plan.md`](docs/plan.md), numbered; update it when an item is closed or a new one appears.
- **Lessons**: [`docs/lessons.md`](docs/lessons.md): measurements, choices, things tried and dropped (not to be redone), crash classes already seen, tools. Read it before proposing an approach.
