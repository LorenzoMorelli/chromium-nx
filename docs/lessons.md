# Chromium NX: what we have learnt

A summary of runs 1-149 (13-21 October 2026): the measurements that matter, the choices made and why, the things tried and dropped (not to be redone), the crash classes already solved. The open work is in [`plan.md`](plan.md); the details of each change are in the commit messages.

## The big picture

- **Smooth Netflix at 1 GHz does not come from gx.** The 1-9 s stalls are JavaScript and Blink on the page's thread (`Chrome_InProcRe`); gx costs that thread ~3-5% (waits on the memory lock, JIT conversions); ~1-3% since 22 October (run 156: the lock 0.5-1.8%, the turns of compiled code 0.9-1.8%). The levers are outside gx: overclocking (the user's plugin: CPU 1963, GPU 998, memory 2133 MHz), Netflix's automatic previews off, the fourth core from Sphaira.
- **YouTube at 1 GHz**: the page's thread at 70-80% cannot keep the MSE buffer full with the desktop page (DEMUXER_UNDERFLOW). The full mobile user agent (Android) is the default of the first entry; `--use-mobile-user-agent` alone does not change the string on Linux.

## Horizon: things that are not as on Linux

- **Invalid svc**: Horizon zeroes x8-x17 (Mesosphere, `kern_svc_handlers_asm.s`, label 3). Widevine makes svcs of its own, which gx cannot patch (its integrity check would make it loop forever) and which reach gx as BadSVC (`nx/exception.S` → veneer). The patch `gx/nx/mesosphere-invalid-svc-regs.patch` is needed; it has to be redone at every Atmosphère update (run 149: firmware 23.0.1, Atmosphère 1.12.1), with `gx/build-mesosphere.sh`.
- **The scheduler is not fair.** A ready thread migrates only to an idle core and never preempts a lower-priority thread on another core; priorities 0x3B run in 10 ms time slices. A chain of threads at the same level (Viz's VSync → Compositor → Viz → GPU → swap) waits a slice at every hop when the cores are busy: 60-80 ms per hop while a page loads. The chain has to be expressed in levels.
- **Horizon's mutexes hand ownership to the woken thread** (svcArbitrateUnlock / SignalProcessWideKey). A global lock behind the guest's futexes became a convoy at every wake-up: the futexes now use the address arbiter (`svcWaitForAddress` / `svcSignalToAddress`).
- **Thread handles are recycled**: every table indexed by handle has to be cleared at `threadClose` (`nx_thread_forget`). A recycled handle had left browser threads at 0x2C for good: it skewed every priority test from run 31 to 56.
- **The TLS page of every 16 threads** is placed by the kernel anywhere in the ASLR space, even inside gx's arena: gx creates the threads in advance at startup and keeps one per TLS page (`pin_tls_pages`), and a piece already taken is marked as a hole and tried again elsewhere.
- **A read past the end of a file is an error on the card** (EIO), where Linux returns nothing; the kernel's FUSE writeback cache asks for such reads (run 158). gfuse answers them with nothing, and the bench refuses them as the card does.
- **A file open for writing cannot be reopened, renamed or deleted**, and libnx's `stat()` opens the file: gfuse keeps a single fd per file and does `fstat` on it.
- **`cntvct_el0` is refused** at EL0 and emulated by gx in an exception.
- **Exiting with a bare `svcExitProcess`** gives "the software was closed because an error occurred": it needs `appletLockExit`, then `appletUnlockExit` + `__appExit`. Exiting on one's own initiative (without HOME's request) gives "closed abnormally" even when everything is clean: that is why the window's buttons are disabled and the only way out is HOME.
- **No idle measure of a core** is readable by an application (`InfoType_IdleTickCount` only for the current core).
- **The kernel's memory records** (~8,500 per process) are a real limit: every mapping costs records, on the heap side too, where a piece of the pool comes from.
- **Atmosphère's crash reports** (`sdmc:/atmosphere/crash_reports/`) give registers and offsets when gx cannot write its own (run 52: a mistake of mine in `exception.S`).

## Thread priorities (the setup that works, runs 58-62)

Audio 0x2D; the drawing chain and the I/O threads (`Chrome_InProcGp`, `VizCompositorTh`, `Compositor`, `VideoFrameCompo`, the main thread, `Chrome_IOThread`, `Chrome_ChildIOT`) 0x3A, not in time slices; the page and the workers 0x3B in time slices; the thread that holds LKL's processor raised to 0x2C while it holds it, but lowered only after waking the next one (`cpu_handed_over`); the thread that decodes and copies a video frame at 0x30.

Tried and worse: the page at 0x3A with drawing at 0x39 (run 61: Media, CompositorTileW and NetworkService stay at 0x3B and fall behind); workers at 0x3C (priority inversion without inheritance on an allocator); a core reserved for video (run 42: the threads were waiting for the kernel, not for a core).

## LKL

- **`/dev/urandom` at startup**: with the generator not ready, Linux 6.12 collects entropy in a loop around `schedule()`, holding the kernel's processor for ~10 s. gx seeds it (`RNDADDENTROPY`) at the end of `populate_root`. It was the cause of almost all of the slow startup.
- **virtio_blk without features** → one segment per request: the patch `lkl-disk-segments.patch` (seg_max 16). It cut requests from 35,337 to 2,840 without changing the time: the cost is the SD card's speed.
- **The root in zstd squashfs** (146 MB instead of a 405 MB ext4); the image read ahead (`readahead.c`, windows up to 1 MB, a thread that reads ahead).
- **The profile disk in memory** (read in advance, written behind by a thread), because the reads and `fdatasync`s of Chromium's cache held the kernel for 20-60 ms while videos started. Chromium's cache (`--disk-cache-dir`) on the SD card, outside the 256 MB profile.
- `mem=512M` for LKL; `drop_caches` only below 48 MB free (below 160 MB the binary was read from the SD card again and again).
- Tried and removed: an asynchronous block device (startups stuck, and the SD card was not the bottleneck), a transmit ring in the NAT (a race).

## Memory

- **Principle** (agreed on 16 October): no fixed quotas moved between the parts (we would end up tuned for Netflix and broken elsewhere). Remove gx's waste and duplicates, give back what is not used, reduce Chromium's demand only with general limits justified by measurements.
- The sequence of runs 86-91: each fix removed the resource that gave out first (shared memory, the top of the heap, fragmentation, the kernel's records) and the run lasted longer. Browsing Netflix's home page, all the resources are at their limit together; the previews open and close H.264 decoders all the time.
- **What worked**: an elastic guest pool in 16 MB pieces taken from and given back to the heap; a 192 MB area for allocations from 128 KB to 32 MB (`nx/bigheap.c`, Mesa's/ffmpeg's/libnx's calls redirected with `-Wl,--wrap`) against the fragmentation that lost the GL context ("Skia OOM", black screen); `mmap(FIXED, PROT_NONE)` over data kept as zeroed data (fewer records); `madvise(DONTNEED)` on code below 256 KB ignored; thread stacks committed on first use (-65..-90 MB); a sparse page table (`.bss` from 110 to 27 MB); a 512 GB arena (but on the Switch it stays in 21 stretches: 4-5 whole 32 GB places, Widevine and Oilpan's CagedHeap want one each); `sysinfo` telling the guest's real memory; memory pressure for Chromium through CDP, "moderate" (the "critical" ones made shared memory explode).
- **The JS heap**: `--enable-low-end-device-mode` makes Chromium declare 512 MB of RAM (a JS ceiling of 272 MB, run 92 died there after 16 minutes); the entry in use has `--js-flags="--max-old-space-size=400 --no-memory-reducer"`. V8's memory reducer ran 0.5-1 s full collections that freed almost nothing. But from `3f39bb4` (20 October) to 22 October the entry was longer than the 1024 characters gx read of a line of `programs.txt`: its end (`--js-flags`, `--force-gpu-mem-available-mb=64`, `--skia-resource-cache-limit-mb=32` and the address) became a command of its own, never run. The runs of those days, Netflix with DRM on 21 October among them, ran without those limits. gx now reads lines of up to 4 KB and logs the ones too long. And it passed the program at most 32 words: with the line whole, the 33rd, the page to open (`https://www.google.com/`, so the new tab page came) or the Netflix entry's `--app`, was dropped (runs 150-151: `a window says it is chromium-browser`). Now 128, and the words left out are logged.
- **Shared memory read whole at every first mapping** (until 22 October): `load_shared()` read only the last page of a memfd that was only sized, with `preadv2(RWF_NOWAIT)`, which the memory filesystem refuses (`EOPNOTSUPP`); every memfd was then read whole, 2 MB of zeroes through the kernel, the memory lock in hand: 1368 times in two minutes of Netflix (run 155), the page's thread waiting 0.3-0.7 s every 10 s for that lock. Now a plain `pread` of that page; on the bench 0 such reads instead of 80 a minute. On the console (run 156 against 155, the page loaded): the page's thread waits 55-183 ms every 10 s for the lock instead of 311-712, mmap holds it 0.23-0.39 s instead of 1.1-1.85, all threads wait 0.6-1.3 s instead of 1.9-4.1.
- **Tried and dropped**: mapped files loaded on first access (Chromium touches its code sparsely: at a 64 KB-1 MB grain 74-95% is loaded anyway, with thousands of records and up to 20 s of loading; it stays off behind `GX_LAZY_FILES=1`); a quarantine of freed blocks to catch late writes (it stops malloc from joining memory: a guest out of memory within minutes); a `DATA_UNIT` smaller than 1 MB (256 KB: -90 MB but +85% records, beyond the limit in heavy sessions); memory-infra dumps through Tracing and `mincore` (they had broken Widevine's loading in run 93).
- Chromium's breakdown (run 93, Netflix's home page): allocators ~390 MB out of 1,203 MB committed by the guest; the rest is executables loaded whole (~300 MB), early commitment, copies.

## Video and GPU

- The host's H.264 decoder (nvtegra) in place of the guest's FFmpeg one (`guest/video.c`, preloaded). A single hardware context shared by the decoders plus a single lock: with one context per decoder the host's heap got corrupted (runs 103-107, the `videostress` test).
- DRM video is decoded by the CDM in software. **Do not try again** to decode in hardware through the CDM interface (run of 13 October: Chromium stuck at HAVE_METADATA).
- Mesa on the Switch: ANGLE on nouveau NV120, Mesa 20.1.0-rc3, no program binary format (the profile's GPU cache cannot hold compiled shaders), no EGL fences, `GL_TIMESTAMP` refused. gx hides the GPU timer extensions: with them Chromium never saw a frame presented and the "Press Esc" box left full screen after 1.5 s.
- The stutters in the first seconds of the first video are partly shader compilation (~1 s of the GPU thread).

## Crash classes solved (to recognise them)

- **libnx's console and the EGL surface** racing: abort 0x2b59 from `framebufferBegin`, a self-deadlock on the log's lock, a black screen at startup.
- **A fault of the page's thread in a W^X block** not recognised (an exception class other than the expected one): routing for the kernel's descriptor too in `exception.S`.
- **JIT code with wrong first bytes** (runs 86, 95: 19200000.0, the timer's frequency): never reproduced by `fpfault`; gx's page table overwritten by 16 bytes like a GPU report (runs 120, 127) → leaves from a reserve taken before the GPU, a copy and a checksum every 30 s.
- **Shared memory exhausted** → a CHECK in `SharedMemoryTracker` (runs 87-88).
- **Exit**: CHECK `frame_nodes_.empty()` for the preloaded WebUIs (the `PreloadTopChromeWebUI` flag and the omnibox's WebUI popup off) and a crash in `ProcessManager` with uBlock Origin Lite → gx exits like a SIGTERM (it writes 15 into the pipe of the `CrShutdownDetector` thread): the preferences are saved and the rest of the shutdown is skipped.
- **A bad IPC in single-process mode** killed everything: `--disable-kill-after-bad-ipc`.
- **A popup waiting for the debugger** stopped every page: `Runtime.runIfWaitingForDebugger`.
- **Widevine falls at its first svc** (`fault, exception 0x101`, offset `0x4b65d4`, `far` = `x17` = the fd): the Mesosphere patch is missing.

## Tools

- **Log**: by default only the essential lines every 30 s; `#diag` in `programs.txt` (Switch) / `GX_DIAG=1` (PC) turns the rest on. Useful lines: `gx: start: ...` (the startup's phases), `gx: memory:`, `gx: guest memory:`, `gx: kernel held ...`, `gx: card: ...`, `gx: fault` with the chain of callers (offsets to resolve with `addr2line` on `gx.elf` in the NX container).
- **The PC bench** (qemu-user + LKL): `build-pc.sh hello threads dl timers gles net curl-http curl-https`, `build-chromium.sh full URL`; `GX_INPUT` for scripted taps, `GX_TIMEOUT`, `GX_SD`, `GX_PRELOAD=`, `GX_TOUCH=1`, `GX_RECORDS=<MB>`, `GX_NO_READAHEAD=1`. The bench does not see Widevine's svcs (qemu runs them): for those, `qemu -strace` through a wrapper in the PATH. It says nothing about Horizon's scheduling, W^X and invalid svcs.
- **Tests on the console** (menu entries, sysroot in `switch/chromium-nx/sysroot/`): `rawsvc` (registers through an invalid svc), `fpfault` (vector registers through code faults), `stackgrow` (lazy stacks), `videostress` (3 hardware decoders together).
- **Chromium's startup trace**: `--trace-startup ... --trace-startup-format=json --trace-startup-file=...`.
