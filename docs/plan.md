# Chromium NX: what is left to do

Updated on 21 October 2026. What was learnt along the way (measurements, choices, things tried and dropped) is in [`lessons.md`](lessons.md); here only the open work.

## Status

- **Netflix with Widevine**: works on Atmosphère with the Mesosphere patch (46 minutes without a crash in run 121). The page's thread still stalls for 1-2 s: that is Netflix's JavaScript at 1 GHz, not gx.
- **YouTube**: smooth enough (checkpoint `f97bb7d`), video limited to 720 lines.
- **Startup**: a window at ~4 s, the first page at ~7 s (runs 147-149).
- **Extensions from the Web Store, downloads, extensions and temporary files on the SD card**, a clean exit from HOME: done.
- **Firmware 23.0.1 / Atmosphère 1.12.1 (21 October)**: the update had removed the Mesosphere patch (run 149: Widevine fell at its first svc, Netflix stuck). The patch was redone for 1.12.1 (`gx/build-mesosphere.sh`, the package3 in `patched/atmosphere/`): **tested by the user, Netflix plays DRM content again**.

## Cleanup and menu entries

A. **`programs.txt` cut down to what is needed**: today `patched/switch/chromium-nx/programs.txt` has, besides Chromium's entry, the tests `videostress`, `stackgrow`, `fpfault` and the `#menu` block with `hello`, `threads`, `dl`, `timers`, `rawsvc`, `gles`, `net`, `curl`, `-t hello`. The tests have answered their questions (runs 96-111, 13 October for `rawsvc`): remove the entries from the `programs.txt` in `patched/` and from the one `build-nx.sh` writes with `DEV=1`, and the `sysroot/` that only they need from the SD card (`patched/switch/chromium-nx/sysroot/`). The sources in `gx/tests/` and the PC bench stay: they are still needed to check changes on the PC. To decide with the user whether to keep `rawsvc` (the test of the Mesosphere patch after an Atmosphère update: useful right now) behind `DEV=1`. Chromium's entry needs a shorter name too (today it lists the flags).

B. **"Netflix app" mode**: a second menu entry (or a second NRO/forwarder, to evaluate with Sphaira) that opens `https://www.netflix.com/` directly in full screen, with no address bar or tabs. To try on the bench, in order: `--app=https://www.netflix.com/` (a window without the browser's interface), `--kiosk` (real full screen; careful: gx already keeps the fullscreen state in `wl.c` and the − button is F11), or F11 sent by gx at startup. The same profile as the normal entry (login and Widevine shared; a single process, so the two entries do not run together). To check: that B/X/A and the keyboard work without the bar, that exiting from HOME stays clean, that the "Press Esc" box does not leave full screen. Possibly a user agent and a page scale suited to the 720-line screen.

C. **Evaluate a "light" version for Netflix, like the official YouTube app for the Switch.** That app, as far as is known, is a shell over the console's system browser that loads YouTube's TV interface (youtube.com/tv), designed for remote controls and weak hardware: that is what makes it light, not a different engine. For Netflix the first thing to check is whether an equivalent web "TV" interface exists: Netflix's apps for TVs and consoles are native (not a page served by netflix.com), so there is probably no direct equivalent. Alternatives to measure: the desktop page with automatic previews off, the mobile version with an Android user agent (lighter, but on Android Netflix pushes towards the app), Chromium with fewer features on (`--disable-features`, smaller caches) only in the "app" entry. The Switch's system browser is no good as a base: it has no Widevine. Expected outcome: a note with measurements (CPU of the page's thread, memory, time to playback) and a recommendation, before writing code.

## Browser behaviour

1. **YouTube's "something went wrong" error** after about 60 s. Suspected: mid-roll ads, in VP9 or AV1, which the page's filter rejects. Never verified; it may have improved with the new priorities, which stopped starving the page's thread.
2. **A lighter front end for YouTube** (m.youtube.com, or the TV interface with its user agent): an idea never tried, it reduces the page's work at 1 GHz.
3. **Blink's `DISK: Cannot write to disk ... FILE_ERROR_NOT_FOUND`** (`disk_data_allocator.cc`, six lines in run 149, one per thread): Blink does not find the file it offloads data to, probably in the `TMPDIR` on the SD card (gfuse). To reproduce on the bench.
4. Downloads: `chrome://downloads` empty, and the X to cancel a download in the box does nothing (run 132). Never looked at.
5. AdGuard (152 MB) installed on the SD card, never tested thoroughly; gfuse has the limits `MAX_NODES` 4096 and `MAX_FILES` 64, and FAT32 refuses files over 4 GB (EFBIG).

## Without DevTools

6. **Remove the dependency on DevTools** (`--remote-debugging-pipe`, `cdp.c`): today it is needed for the injected script (H.264/720p codecs, DRM formats, popups as tabs, Web Store), the keyboard on text fields, the B/X/A buttons, reporting low memory and diagnostics. With DevTools attached Chromium treats every page as "under a debugger" (run 126: "Debugger paused in another tab", fixed with `Runtime.runIfWaitingForDebugger`). Alternative: the script as an extension loaded at startup (a content script in the page's world, at document_start), B/X as keyboard shortcuts (Alt+←, F5) sent by `wl.c`, the keyboard through the Wayland text-input protocol. A few days of work; no known problem today, it serves to have a "normal" browser in the sites' eyes.

## Docked support and 1080p

7. **1080-line output in docked mode**, and with it video at 1080 lines, today held at 720 by the page's filter (`cdp.c`, `tall()`). DRM stays at 720 anyway: the CDM decodes it in software. (1080p30 in handheld was tried and removed: runs 63-64.)

## Robustness, from the code review

8. **NAT**: `nat_tx` in the kernel's context waits for a lock held during the socket calls; held for up to 13 ms. Fix: a ring with its own lock (a first attempt broke the bench's `net` test with a race: `nat.c` is the committed one). Only if a log shows it in the stutters.
9. **The host's other locks with hand-off** (LKL semaphores, gmem, the log): the same class as the futex defect, but much less used. No evidence that they matter.
10. **The kernel's block counter and the 200 ms pass every 30 s** (`report_kernel_use`): low priority, 0.7% of a core. The "right" fix (counting down on unmaps) turns the counter into an estimate with no correction: a risk of memory refused to the browser at random moments.
11. **The decoder's memory in applet mode** (48 MB held): never measured.
12. **The profile disk's write-behind** answers FLUSHes at once: the order towards the card is kept (copies between one FLUSH and the next), but a crash within the delay loses the last writes.
13. **`clone() asks for a process`** after downloads (run 135): something tries to start a program. Never looked at.

## Startup

14. What is left before the window is the SD card's speed (about 67 MB/s: Chromium's binary, 260 MB, is read in ~2.6 s) and ~1.5 s of Chromium's initialisation. An idea not done: mapping the code on first use with the svc sites computed at build time (today `plan_svcs` reads the whole file); an estimated gain ≤ 1 s, with a risk of stutters later.

## Shaders and GPU

15. **Mesa rebuilt with the shader cache**: devkitPro's Mesa (20.1.0-rc3) forbids it on Horizon (a meson error) and disables pthread, zlib and zstd; it needs patches to `util/disk_cache.c` (no mmap of files on libnx), a thread backend for `util/u_queue` and a directory on the SD card. One or two days plus iterations on the console; the gain is only the GLSL→TGSI stage (nvc0 does not cache the final code), perhaps half of the ~1 s of compilation at the first video. Not needed at startup (30 shaders in 46 ms).
16. **`--disable-gpu-rasterization`** as a free try in `programs.txt`: fewer shaders to compile and less work on the GPU thread while loading. One run.

## A possible order

First A (cleanup, small) and B (the app mode, almost all on the bench); C is an evaluation to do with B in hand. Then 1 decides whether YouTube is usable beyond the first minute; 3 is small and done on the bench.
