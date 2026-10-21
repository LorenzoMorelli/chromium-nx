# Chromium NX: sviluppo

Un browser da viaggio per la Nintendo Switch: streaming DRM (Netflix), YouTube, download sulla SD (da guardare con NXMP), uscita TV. Chromium è il pacchetto Debian precompilato per arm64 ed è eseguito da **gx**: un caricatore ELF con il kernel Linux come libreria (LKL) dentro un NRO di Horizon. Il modo di lavorare (log, `patched/`, run sulla Switch, commit) è nel `CLAUDE.md` della cartella sopra.

## Requisiti (decisi dall'utente)

- **Mai modificare Chromium**: niente patch al sorgente né build proprie. Il comportamento si cambia con i flag (`programs.txt`, `FULL_FLAGS` in `gx/build-chromium.sh`) o con i meccanismi di gx: librerie in preload nel guest (`gx/guest/`, es. il decoder video), hook delle syscall (`gsys.c`), lo script iniettato e i comandi DevTools (`cdp.c`), il compositore Wayland (`wl.c`).
- **Widevine resta abilitato e collegato**: hook di `openat` in `gsys.c`, svc lasciate intatte (`gmem_leave_unpatched`), percorso BadSVC in `gx/nx/exception.S`. Mai rimuoverli.
- **Vietato** disassemblare o analizzare il codice di Widevine, aggirarne i controlli, emularlo o interpretarlo, e fare decodifica hardware del video DRM passando dall'interfaccia CDM.
- **Il browser non gira in modalità debug**: niente `--remote-debugging-port`, DevTools aperti, log verbosi. `--remote-debugging-pipe` è il canale di gx e resta.
- **Memoria: niente ripartizioni fisse** fra le parti (heap dell'host, pool del guest, memoria condivisa, LKL). Misurare prima, togliere sprechi e doppioni di gx, restituire quello che non si usa, limiti generali a Chromium solo se le misure li giustificano; niente toppe al sintomo run dopo run. Una modifica che è una ripartizione va dichiarata come tale.
- **Log leggeri**: ogni riga va sulla SD sotto un lock e ha già causato latenza. Diagnostica limitata (prime N righe, una riga per report da 10/30 s, contatori riassunti), mai per fotogramma, pacchetto o syscall; dietro `#diag` (Switch) / `GX_DIAG=1` (PC) tutto quello che non è essenziale; togliere la diagnostica quando ha risposto.
- Il codice segue lo stile di gx: commenti e messaggi di log in inglese semplice, frasi intere ("the browser has a window at 3.9 s").

## Come è fatto

- `gx/gelf.c` carica gli ELF del guest e trova le svc nel codice; `gx/gsys.c` le syscall (la maggior parte va a LKL, alcune le fa gx: futex, mmap, priorità, sysinfo...); `gx/gmem.c` la memoria del guest (arena di 512 GB, W^X per il JIT, pool); `gx/host_nx.c` e `nro/source/nx_host.c` il lato Horizon; `gx/host_posix.c` il lato PC; `gx/wl.c` il compositore Wayland; `gx/glwin.c` EGL/GL; `gx/video.c` + `gx/guest/` il decoder H.264 dell'host; `gx/nat.c` la rete; `gx/gfuse.c` le cartelle della SD nel guest; `gx/readahead.c` la lettura anticipata dell'immagine di sistema; `gx/cdp.c` DevTools.
- Sulla SD (`sdmc:/switch/chromium-nx/`): `chromium-nx.nro`, `chromium-full.sqfs` (sistema, squashfs zstd), `profile.ext4` (profilo da 256 MB, tenuto in memoria e scritto in differita), `programs.txt` (il menu: una voce per riga, opzioni di gx prima del programma), `downloads/`, `extensions/`, `cache/`, `tmp/` (sulla scheda, via gfuse).
- Priorità dei thread, scelta dopo molte run: audio 0x2D, catena di disegno e thread di I/O 0x3A, pagina e worker 0x3B a fette, chi tiene il processore di LKL 0x2C. Prima di toccarle leggere `docs/lezioni.md`.

## Build

Due container Docker che condividono il volume `lklwork` (`/work`) e montano il repo su `/project`; si creano con `bash gx/docker/setup.sh`.

- `lkl-gx` (Debian 12 arm64, qemu 10): banco del PC e immagini di Chromium.
- `lkl-gx-nx` (devkitA64): NRO, LKL per la Switch, Atmosphère.

```sh
docker exec lkl-gx    bash -c "JOBS=4 nice -n 15 bash /project/gx/build-lkl.sh"   # LKL per il banco
docker exec lkl-gx    bash /project/gx/build-pc.sh [hello threads dl timers gles net curl-http curl-https]
docker exec lkl-gx    bash /project/gx/build-chromium.sh                          # immagini di sistema (+ sqfs)
docker exec lkl-gx-nx bash -c "JOBS=4 nice -n 15 bash /project/gx/build-nx.sh"    # NRO -> gx/dist-nx
```

- Versioni fissate: snapshot Debian `20261011T000000Z` = Chromium 154.0.8037.92, LKL `6bce814` (Linux 6.12), `devkitpro/devkita64:20260219`.
- Patch a LKL: `lkl-threads.patch` e `lkl-disk-segments.patch` in entrambi i kernel; `lkl-cpu-priority.patch` (hook in `nx_host.c`) solo in quello della Switch, quindi quella parte si prova solo sulla console.
- Simboli per i crash: `gx.elf` nel container NX (`/work/gx-nx/`), `addr2line`/`nm` in `/opt/devkitpro/devkitA64/bin`; gli offset dei report sono relativi all'immagine.
- Dopo la build gli output vanno copiati in `patched/` (vedi il `CLAUDE.md` della cartella sopra).

## Banco del PC

Chromium sotto qemu-user con gx e LKL veri: `build-chromium.sh full URL [flag]`, con `GX_TIMEOUT=60`, `GX_INPUT=<script>` (l'utente simulato, una riga per azione: `<ms> tap x y`, `down`/`up` per la pressione lunga, `nav <url>`, `text`, `quit`...; sintassi in `host_input()` di `host_posix.c`), `GX_DIAG=1`, `GX_SD=` (cartella SD), `GX_PRELOAD=`, `GX_NO_READAHEAD=1`. I test di media vogliono `--autoplay-policy=no-user-gesture-required` o un tap (altrimenti "audio aperto, silenzio, chiuso" è l'autoplay bloccato). Il banco non vede le svc di Widevine (le esegue qemu: per osservarle `qemu -strace` con un wrapper nel PATH) e non dice nulla su scheduling, W^X, svc non valide, velocità della SD. È CPU-bound: i tempi assoluti non valgono per la Switch.

## Switch e Atmosphère

- OLED con modchip, firmware 23.0.1, **Atmosphère 1.12.1**, avvio da Sphaira (spazio a 39 bit, 4 core).
- Widevine richiede la **patch a Mesosphere** `gx/nx/mesosphere-invalid-svc-regs.patch`: Horizon azzera x8-x17 su una svc non valida. Senza la patch Widevine cade alla prima svc: `fault, exception 0x101` su `Chrome_InProcUt`, offset `0x4b65d4`, `far` = `x17` = il fd appena aperto (run 149). Ogni aggiornamento di Atmosphère la cancella.
- Rifarla: leggere la versione dall'header del package3 ufficiale (0x34 firmware, 0x38 release, byte 3.2.1; 0x3c git), nel clone di build `/work/atmosphere` (container `lkl-gx-nx`) fare checkout del tag, `git apply` della patch, `nice -n 15 make -j4 -C mesosphere` (da pulito se cambia versione: oggetti vecchi danno errori di link), poi `gx/nx/splice-mesosphere.py UFFICIALE mesosphere.bin USCITA` (sostituisce solo 0x56000-0x100000 e le due dimensioni). Binario attuale `gx/nx/mesosphere-1.12.1-gx.bin`.

## Piano e prossimi passi

- **Piano**: [`docs/piano.md`](docs/piano.md), numerato; aggiornarlo quando un punto si chiude o ne nasce uno.
- **Lezioni**: [`docs/lezioni.md`](docs/lezioni.md): misure, scelte, cose provate e scartate (da non rifare), classi di crash già viste, strumenti. Leggerlo prima di proporre un approccio.
- **Adesso** (la patch su Atmosphère 1.12.1 funziona: Netflix con DRM provato il 21 ottobre), in ordine: pulizia di `programs.txt` e dei test, modalità "app Netflix", l'errore di YouTube a 60 s, l'errore `DISK: Cannot write to disk` di Blink.
