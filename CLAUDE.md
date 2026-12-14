# Chromium NX: development

A travel browser for the Nintendo Switch: DRM streaming (Netflix), YouTube, downloads to the SD card (to watch with NXMP), TV output. Chromium is Debian's prebuilt arm64 package and is run by **gx**: an ELF loader with the Linux kernel as a library (LKL) inside a Horizon NRO. How we work (logs, `patched/`, runs on the Switch, commits) is in the `CLAUDE.md` of the folder above.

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
- After a build the outputs are copied into `patched/` (see the `CLAUDE.md` of the folder above).

## The PC bench

Chromium under qemu-user with the real gx and LKL: `build-chromium.sh full URL [flags]`, with `GX_TIMEOUT=60`, `GX_INPUT=<script>` (the simulated user, one line per action: `<ms> tap x y`, `down`/`up` for a long press, `nav <url>`, `text`, `quit`...; the syntax is in `host_input()` in `host_posix.c`), `GX_DIAG=1`, `GX_SD=` (SD folder), `GX_PRELOAD=`, `GX_NO_READAHEAD=1`. Media tests need `--autoplay-policy=no-user-gesture-required` or a tap (otherwise "audio opened, silence, closed" is autoplay being blocked). The bench does not see Widevine's svcs (qemu runs them: to watch them, `qemu -strace` through a wrapper in the PATH) and says nothing about scheduling, W^X, invalid svcs or the SD card's speed. It is CPU-bound: its absolute times do not hold for the Switch.

## Switch and Atmosphère

- OLED with a modchip, **Atmosphère 1.12.3** (since December 2026; 1.12.1 on firmware 23.0.1 before), started from Sphaira (39-bit address space, 4 cores).
- Widevine needs the **Mesosphere patch** `gx/nx/mesosphere-invalid-svc-regs.patch`: Horizon zeroes x8-x17 on an invalid svc. Without the patch Widevine falls at its first svc: `fault, exception 0x101` on `Chrome_InProcUt`, offset `0x4b65d4`, `far` = `x17` = the fd just opened (run 149). Every Atmosphère update removes it.
- Redoing it: `gx/build-mesosphere.sh` with the Atmosphère the console runs, as a version (`1.12.1`, the default; the system settings show it as "AMS 1.12.1") or as the official package3 copied from the SD card (its version is read from the header: 0x38 release, bytes 3.2.1; 0x34 the firmware it supports up to). It downloads the official release and the sources of the same tag into `/work`, applies the patch, builds Mesosphere and with `gx/nx/splice-mesosphere.py` replaces only 0x56000-0x100000 of the official package3; the output is `gx/dist-nx/atmosphere/package3` (for 1.12.1, byte for byte the one tested on 21 October). The patch applies as it is to 1.11.0-1.12.1. **Never Atmosphère's binaries or sources in the repository**: only the patch and the scripts.

## Plan and next steps

- **Plan**: [`docs/plan.md`](docs/plan.md), numbered; update it when an item is closed or a new one appears.
- **Lessons**: [`docs/lessons.md`](docs/lessons.md): measurements, choices, things tried and dropped (not to be redone), crash classes already seen, tools. Read it before proposing an approach.
- **Now** (14 December 2026): the console runs Atmosphère 1.12.3, so the Mesosphere patch is to be put on it again (`build-mesosphere.sh 1.12.3`). Then the ports from shodowlo/chromium-nx on the console (plan, "From shodowlo/chromium-nx": 1080p in the dock, the + overlay, portrait, the pad's modes, the file picker, the USB keyboard, the updates), and YouTube's stop at 60 s (item 1: not the time zone any more, now fixed, but YouTube's attestation, BotGuard, which never loads its second script under Chromium for arm64, gx or not). Netflix is no longer an entry of its own: apps are added from the menu (plan item A3).
