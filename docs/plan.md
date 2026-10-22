# Chromium NX: what is left to do

Updated on 22 October 2026. What was learnt along the way (measurements, choices, things tried and dropped) is in [`lessons.md`](lessons.md); here only the open work.

## Status

- **Netflix with Widevine**: works on Atmosphère with the Mesosphere patch (46 minutes without a crash in run 121). The page's thread still stalls for 1-2 s: that is Netflix's JavaScript at 1 GHz, not gx.
- **YouTube**: smooth enough (checkpoint `f97bb7d`), video limited to 720 lines.
- **Startup**: a window at ~4 s, the first page at ~7 s (runs 147-149).
- **Extensions from the Web Store, downloads, extensions and temporary files on the SD card**, a clean exit from HOME: done.
- **Firmware 23.0.1 / Atmosphère 1.12.1 (21 October)**: the update had removed the Mesosphere patch (run 149: Widevine fell at its first svc, Netflix stuck). The patch was redone for 1.12.1 (`gx/build-mesosphere.sh`, the package3 in `patched/atmosphere/`): **tested by the user, Netflix plays DRM content again**.

## Cleanup and menu entries

A. **`programs.txt` cut down to what is needed**, B. **"Netflix app" mode**: done on the bench (22 October), waiting for a run on the console. The menu has two entries, `[Chromium]` and `[Netflix]` (`#menu`: it is always shown); `DEV=1` adds only `rawsvc`, the test of the Mesosphere patch after an Atmosphère update, and the `sysroot/` it needs. The Netflix entry is the same browser and profile with `--app=https://www.netflix.com/`: no address bar or tabs, the page on the whole screen, with no need for `--kiosk` or F11. Its `-A0,0,0,0` says there is no address bar: a touch at the top is the page's, and Y goes to the site's front page (`location.origin + '/'`, CDP_HOME) instead of the keyboard on the address; B back, X reload, A and touches on text fields as in the browser. In both entries (22 October) a mouse: the left stick moves the pointer, ZL is its left button and ZR its right one, the right stick scrolls; the pointer is a disc gx draws over the whole screen (`glwin.c` with the GPU, `compose()` without), shown by the left stick, ZL and ZR, hidden by the d-pad, A, B and a finger. With the GPU the screen is drawn only when the browser shows a picture: while the pointer moves, and for a second after, the page is asked for pictures (a 2-pixel speck whose opacity is animated, `cdp_pointer()`). A first try had the page draw it (run 150): it stopped at the edge of the address bar, which is not the page's. On the bench: the pointer over the page and the address bar (with and without the GPU), hidden by the d-pad, links show their address, ZL clicks (focus and keyboard on a text field) and ZR is the right button on a test page; on Netflix under qemu the clicks' effects come seconds late and are hard to read. Runs 150-151: the Netflix entry ran (the log says so now) and Chromium opened its browser window only (`a window says it is chromium-browser`, no app window): gx passed the program 32 words at most, and `--app` was the 33rd (see `lessons.md`). The pointer over the address bar worked in run 151 but lagged badly: the pictures asked for while it moves were taken back in the same turn of wl.c's loop (its clock taken before the move: an unsigned difference gone negative); fixed: run 152, 119 moves in 3.3 s and 254 pictures, about 59 a second (the line that said it is removed). Run 152 seemed slower than usual (the user thought the overclock was off, but the log has the CPU at 1963 MHz at the start of 152 and of 153); run 153 too, with the overclock: to be understood. Run 153: A on the player's button paused and played again (Enter pressed the button and was the player's own key too): A now clicks, a real click in the middle of what has the focus (`__gxPlace`), and keeps Enter for nothing focused, lists and frames; and the Netflix entry has `--hide-scrollbars` (the scroll bar stayed by a video out of full screen). The right stick scrolled 5 to 27 wheel units a picture (Chromium scrolls 12 pixels a unit, measured), the end of a page at a touch: now 60 to 1500 pixels a second. The menu now also takes a finger. Checked on the bench: the page on the whole screen, "Sign In" at the top touched, the keyboard on the email field, Y from the login page back to the front page. To see on the console: the menu, the login and DRM playback from the app, B/X/Y, exiting from HOME, the "Press Esc" box of a video in full screen. A screen for Netflix's profiles ("Who's watching?") on a button: only if it has a stable address. Found on the way: the Chromium entry was cut at 1024 characters (see `lessons.md`, the JS heap).

A2. **A graphical, touch-friendly menu** in place of libnx's text console (today small lines, d-pad and A only): large tiles touched with a finger or chosen with the d-pad and A, drawn in the framebuffer before EGL starts, with libnx's own bitmap font scaled (no third-party code or fonts). With a single entry it is skipped. More entries will come (YouTube, Disney+).

C. **Evaluate a "light" version for Netflix, like the official YouTube app for the Switch.** That app, as far as is known, is a shell over the console's system browser that loads YouTube's TV interface (youtube.com/tv), designed for remote controls and weak hardware: that is what makes it light, not a different engine. For Netflix the first thing to check is whether an equivalent web "TV" interface exists: Netflix's apps for TVs and consoles are native (not a page served by netflix.com), so there is probably no direct equivalent. Alternatives to measure: the desktop page with automatic previews off, the mobile version with an Android user agent (lighter, but on Android Netflix pushes towards the app), Chromium with fewer features on (`--disable-features`, smaller caches) only in the "app" entry. The Switch's system browser is no good as a base: it has no Widevine. Expected outcome: a note with measurements (CPU of the page's thread, memory, time to playback) and a recommendation, before writing code.

## Browser behaviour

1. **YouTube's "something went wrong" error** after about 60 s. Suspected: mid-roll ads, in VP9 or AV1, which the page's filter rejects. Never verified; it may have improved with the new priorities, which stopped starving the page's thread.
2. **A lighter front end for YouTube** (m.youtube.com, or the TV interface with its user agent): an idea never tried, it reduces the page's work at 1 GHz.
3. **Blink's `DISK: Cannot write to disk ... FILE_ERROR_NOT_FOUND`** (`disk_data_allocator.cc`, six lines in run 149, one per thread): Blink does not find the file it offloads data to, probably in the `TMPDIR` on the SD card (gfuse). The bench shows it too (22 October, Netflix's front page, six lines at once). Run 154 had it as `FILE_ERROR_IO`, with `gx: fuse: read /tmp/.org.chromium.Chromium.RAMPv8: I/O error` before each line: the file is there, and gfuse fails to read it back.
3b. **The keyboard on text that cannot be edited**: on Netflix in the desktop entry, A brought the keyboard up with "Netflix" in it, on no field (the user, before 22 October). The keyboard starts from Ctrl+A and Ctrl+C: with no field, the page's text, the logo first. On the bench A does not bring it up off a field. gx now logs why and on what the keyboard comes up (`the keyboard comes up: ...`, the first 20 times, in `cdp.c` and `wl.c`): to read in the next run, then removed.

4. Downloads: `chrome://downloads` empty, and the X to cancel a download in the box does nothing (run 132). Never looked at.
5. AdGuard (152 MB) installed on the SD card, never tested thoroughly; gfuse has the limits `MAX_NODES` 4096 and `MAX_FILES` 64, and FAT32 refuses files over 4 GB (EFBIG).

## Without DevTools

6. **Remove the dependency on DevTools** (`--remote-debugging-pipe`, `cdp.c`): today it is needed for the injected script (H.264/720p codecs, DRM formats, popups as tabs, Web Store), the keyboard on text fields, the B/X/A buttons, reporting low memory and diagnostics. With DevTools attached Chromium treats every page as "under a debugger" (run 126: "Debugger paused in another tab", fixed with `Runtime.runIfWaitingForDebugger`). Alternative: the script as an extension loaded at startup (a content script in the page's world, at document_start), B/X as keyboard shortcuts (Alt+←, F5) sent by `wl.c`, the keyboard through the Wayland text-input protocol. A few days of work, to have a "normal" browser in the sites' eyes. Two problems it may be behind, both suspected by the user and never verified: google.com asking often for a captcha, and YouTube's error after 60 s of video (item 1). `cdp.c` attaches to every page (`Target.setAutoAttach`) and injects its script (`Page.addScriptToEvaluateOnNewDocument`), and anti-bot scripts can tell a page under a debugger; but Google's captcha depends a lot on the address too, and YouTube's error has other suspects (the ads). Before the work, a measurement on the bench: the same search on google.com and the same YouTube video beyond 60 s, with and without `--remote-debugging-pipe`. If without the pipe the captcha goes away and YouTube holds, this item moves to the top.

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

A and B wait for a run on the console; then A2 (the menu); C is an evaluation to do with B in hand. Then 1 decides whether YouTube is usable beyond the first minute; 3 is small and done on the bench.
