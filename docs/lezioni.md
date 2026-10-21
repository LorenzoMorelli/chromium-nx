# Chromium NX: cosa abbiamo imparato

Sintesi delle run 1-149 (13-21 ottobre 2026): le misure che contano, le scelte fatte e perché, le cose provate e scartate (da non rifare), le classi di crash già risolte. Il lavoro aperto sta in [`piano.md`](piano.md); i dettagli di ogni modifica nei messaggi di commit.

## Il quadro

- **Netflix fluido a 1 GHz non si ottiene da gx.** I blocchi di 1-9 s sono JavaScript e Blink sul thread della pagina (`Chrome_InProcRe`); gx costa a quel thread ~3-5% (attese del lock della memoria, conversioni JIT). Le leve sono fuori da gx: overclock (il plugin dell'utente: CPU 1963, GPU 998, memoria 2133 MHz), anteprime automatiche di Netflix spente, il quarto core da Sphaira.
- **YouTube a 1 GHz**: il thread della pagina al 70-80% non riesce a tenere pieno il buffer MSE con la pagina desktop (DEMUXER_UNDERFLOW). Lo user agent mobile completo (Android) è il default della prima voce; `--use-mobile-user-agent` da solo su Linux non cambia la stringa.

## Horizon: cose che non sono come su Linux

- **Svc non valida**: Horizon azzera x8-x17 (Mesosphere, `kern_svc_handlers_asm.s`, etichetta 3). Widevine fa svc proprie, che gx non può patchare (il suo controllo di integrità lo farebbe girare all'infinito) e che arrivano a gx come BadSVC (`nx/exception.S` → veneer). Serve la patch `gx/nx/mesosphere-invalid-svc-regs.patch`; va rifatta a ogni aggiornamento di Atmosphère (run 149: firmware 23.0.1, Atmosphère 1.12.1).
- **Lo scheduler non è equo.** Un thread pronto migra solo su un core inattivo, non scavalca mai un thread di priorità più bassa su un altro core; le priorità 0x3B sono a fette da 10 ms. Una catena di thread allo stesso livello (VSync di Viz → Compositor → Viz → GPU → swap) aspetta una fetta per ogni salto quando i core sono pieni: 60-80 ms per salto durante il caricamento di una pagina. La catena va espressa in livelli.
- **I mutex di Horizon passano la proprietà al thread svegliato** (svcArbitrateUnlock / SignalProcessWideKey). Un lock globale dietro i futex del guest diventava un convoglio a ogni risveglio: i futex ora usano l'address arbiter (`svcWaitForAddress` / `svcSignalToAddress`).
- **Gli handle dei thread vengono riciclati**: ogni tabella indicizzata per handle va pulita alla `threadClose` (`nx_thread_forget`). Un handle riciclato aveva lasciato thread del browser a 0x2C per sempre: ha falsato tutte le prove sulle priorità dalla run 31 alla 56.
- **La pagina TLS di ogni 16 thread** viene messa dal kernel in un punto qualsiasi dello spazio ASLR, anche dentro l'arena di gx: gx pre-crea i thread all'avvio e ne tiene uno per pagina TLS (`pin_tls_pages`), e un pezzo occupato viene segnato come buco e si riprova altrove.
- **Un file aperto in scrittura non si riapre, non si rinomina, non si cancella**, e `stat()` di libnx apre il file: gfuse tiene un solo fd per file e fa `fstat` su quello.
- **`cntvct_el0` è rifiutato** a EL0 ed emulato da gx in un'eccezione.
- **Uscire con `svcExitProcess` nudo** dà "il software si è chiuso per un errore": serve `appletLockExit`, poi `appletUnlockExit` + `__appExit`. Uscire di propria iniziativa (senza la richiesta di HOME) dà "chiusa in modo anomalo" anche se tutto è pulito: per questo i pulsanti della finestra sono disattivati e si esce solo da HOME.
- **Nessuna dimensione di un core inattivo** leggibile da un'applicazione (`InfoType_IdleTickCount` solo per il core corrente).
- **I record di memoria del kernel** (~8.500 per processo) sono un limite reale: ogni mappatura costa record, anche sul lato heap da cui viene un pezzo del pool.
- **I report di crash di Atmosphère** (`sdmc:/atmosphere/crash_reports/`) danno registri e offset quando gx non riesce a scrivere il suo (run 52: un mio errore in `exception.S`).

## Priorità dei thread (l'assetto che funziona, run 58-62)

Audio 0x2D; catena di disegno e thread di I/O (`Chrome_InProcGp`, `VizCompositorTh`, `Compositor`, `VideoFrameCompo`, il thread principale, `Chrome_IOThread`, `Chrome_ChildIOT`) 0x3A, non a fette; pagina e worker 0x3B a fette; il thread che tiene il processore di LKL alzato a 0x2C finché lo tiene, ma abbassato solo dopo aver svegliato il successivo (`cpu_handed_over`); il thread che decodifica e copia un'immagine video a 0x30.

Provato e peggiore: pagina a 0x3A con disegno a 0x39 (run 61: Media, CompositorTileW e NetworkService restano a 0x3B e rimangono indietro); worker a 0x3C (inversione di priorità senza ereditarietà su allocatore); riserva di un core per il video (run 42: i thread aspettavano il kernel, non un core).

## LKL

- **`/dev/urandom` all'avvio**: con il generatore non pronto Linux 6.12 raccoglie entropia in un ciclo attorno a `schedule()` tenendo il processore del kernel ~10 s. gx lo inizializza (`RNDADDENTROPY`) a fine `populate_root`. Era la causa di quasi tutto l'avvio lento.
- **virtio_blk senza feature** → un segmento per richiesta: patch `lkl-disk-segments.patch` (seg_max 16). Ha ridotto le richieste da 35.337 a 2.840 senza cambiare il tempo: il costo è la velocità della SD.
- **Root in squashfs zstd** (146 MB invece di 405 MB ext4); lettura anticipata dell'immagine (`readahead.c`, finestre fino a 1 MB, un thread che legge avanti).
- **Disco del profilo in memoria** (letto in anticipo, scritto in differita da un thread), perché le letture e i `fdatasync` della cache di Chromium tenevano il kernel 20-60 ms durante l'avvio dei video. Cache di Chromium (`--disk-cache-dir`) sulla SD, fuori dal profilo da 256 MB.
- `mem=512M` per LKL; `drop_caches` solo sotto 48 MB liberi (sotto 160 MB il binario veniva riletto dalla SD in continuazione).
- Provato e tolto: dispositivo a blocchi asincrono (avvii bloccati, e la SD non era il collo di bottiglia), ring di trasmissione della NAT (corsa).

## Memoria

- **Principio** (concordato il 16 ottobre): niente quote fisse spostate fra le parti (si finirebbe tarati su Netflix e rotti altrove). Togliere sprechi e doppioni di gx, restituire quello che non si usa, ridurre la domanda di Chromium solo con limiti generali giustificati da misure.
- Sequenza delle run 86-91: ogni correzione toglieva la risorsa che cedeva per prima (memoria condivisa, cima dell'heap, frammentazione, record del kernel) e la run durava di più. Navigando la home di Netflix tutte le risorse sono al limite insieme; le anteprime aprono e chiudono decoder H.264 di continuo.
- **Cosa ha funzionato**: pool del guest elastico a pezzi da 16 MB presi e resi all'heap; area di 192 MB per le allocazioni da 128 KB a 32 MB (`nx/bigheap.c`, le chiamate di Mesa/ffmpeg/libnx deviate con `-Wl,--wrap`) contro la frammentazione che faceva perdere il contesto GL ("Skia OOM", schermo nero); `mmap(FIXED, PROT_NONE)` su dati tenuto come dati azzerati (meno record); `madvise(DONTNEED)` su codice sotto 256 KB ignorato; pile dei thread impegnate al primo uso (-65..-90 MB); tabella delle pagine sparsa (`.bss` da 110 a 27 MB); arena di 512 GB (ma sulla Switch resta in 21 tratti: 4-5 posti interi da 32 GB, Widevine e la CagedHeap di Oilpan ne vogliono uno); `sysinfo` che dice la memoria vera del guest; pressione di memoria a Chromium via CDP, "moderate" (le "critical" facevano esplodere la memoria condivisa).
- **Heap JS**: `--enable-low-end-device-mode` fa dichiarare 512 MB di RAM (tetto JS 272 MB, la run 92 è morta lì dopo 16 minuti); la voce in uso ha `--js-flags="--max-old-space-size=400 --no-memory-reducer"`. Il memory reducer di V8 faceva raccolte complete da 0,5-1 s liberando quasi nulla.
- **Provato e scartato**: file mappati caricati al primo accesso (Chromium tocca il codice sparso: a grana 64 KB-1 MB si carica comunque il 74-95%, con migliaia di record e fino a 20 s di caricamenti; resta spento con `GX_LAZY_FILES=1`); quarantena dei blocchi liberati per trovare scritture tardive (impedisce a malloc di riunire la memoria: guest senza memoria in pochi minuti); `DATA_UNIT` più piccolo di 1 MB (256 KB: -90 MB ma +85% di record, oltre il limite nelle sessioni pesanti); dump memory-infra via Tracing e `mincore` (avevano rotto il caricamento di Widevine nella run 93).
- Ripartizione di Chromium (run 93, home di Netflix): allocatori ~390 MB su 1.203 MB impegnati dal guest; il resto sono eseguibili caricati per intero (~300 MB), impegno anticipato, copie.

## Video e GPU

- Decoder H.264 dell'host (nvtegra) al posto di quello di FFmpeg del guest (`guest/video.c`, preload). Un solo contesto hardware condiviso fra i decoder più un lock unico: con un contesto per decoder l'heap dell'host si corrompeva (run 103-107, test `videostress`).
- Il video DRM lo decodifica la CDM in software. **Non riprovare** a fare decodifica hardware passando dall'interfaccia CDM (run del 13 ottobre: Chromium fermo a HAVE_METADATA).
- Mesa sulla Switch: ANGLE su nouveau NV120, Mesa 20.1.0-rc3, nessun formato di binario dei programmi (la cache GPU del profilo non può tenere shader compilati), nessun fence EGL, `GL_TIMESTAMP` rifiutato. gx nasconde le estensioni dei timer GPU: con quelle Chromium non vedeva mai un fotogramma presentato e il riquadro "Premi Esc" faceva uscire dal fullscreen dopo 1,5 s.
- Gli scatti nei primi secondi del primo video sono in parte compilazione degli shader (~1 s del thread GPU).

## Classi di crash risolte (riconoscerle)

- **Console di libnx e superficie EGL** in corsa: abort 0x2b59 da `framebufferBegin`, auto-stallo sul lock del log, schermo nero all'avvio.
- **Fault del thread della pagina in un blocco W^X** non riconosciuto (classe dell'eccezione diversa da quella attesa): instradamento anche per il descrittore del kernel in `exception.S`.
- **Codice JIT con i primi byte sbagliati** (run 86, 95: 19200000.0, la frequenza del timer): mai riprodotto da `fpfault`; la tabella delle pagine di gx sovrascritta da 16 byte tipo rapporto GPU (run 120, 127) → foglie da una riserva presa prima della GPU, copia e somma di controllo ogni 30 s.
- **Memoria condivisa finita** → CHECK in `SharedMemoryTracker` (run 87-88).
- **Chiusura**: CHECK `frame_nodes_.empty()` per le WebUI precaricate (flag `PreloadTopChromeWebUI` e popup WebUI della omnibox spenti) e crash in `ProcessManager` con uBlock Origin Lite → gx chiude come un SIGTERM (scrive 15 nella pipe del thread `CrShutdownDetector`): le preferenze vengono salvate e il resto della chiusura è saltato.
- **Bad IPC in processo singolo** uccideva tutto: `--disable-kill-after-bad-ipc`.
- **Popup in attesa del debugger** fermava tutte le pagine: `Runtime.runIfWaitingForDebugger`.
- **Widevine cade alla prima svc** (`fault, exception 0x101`, offset `0x4b65d4`, `far` = `x17` = il fd): manca la patch di Mesosphere.

## Strumenti

- **Log**: per default solo le righe essenziali ogni 30 s; `#diag` in `programs.txt` (Switch) / `GX_DIAG=1` (PC) accende il resto. Righe utili: `gx: start: ...` (fasi dell'avvio), `gx: memory:`, `gx: guest memory:`, `gx: kernel held ...`, `gx: card: ...`, `gx: fault` con catena dei chiamanti (offset da risolvere con `addr2line` su `gx.elf` nel container NX).
- **Banco sul PC** (qemu-user + LKL): `build-pc.sh hello threads dl timers gles net curl-http curl-https`, `build-chromium.sh full URL`; `GX_INPUT` per tocchi scritti, `GX_TIMEOUT`, `GX_SD`, `GX_PRELOAD=`, `GX_TOUCH=1`, `GX_RECORDS=<MB>`, `GX_NO_READAHEAD=1`. Il banco non vede le svc di Widevine (le esegue qemu): per quelle `qemu -strace` via un wrapper nel PATH. Non dice nulla su scheduling, W^X e svc non valide di Horizon.
- **Test sulla console** (voci del menu, sysroot in `switch/chromium-nx/sysroot/`): `rawsvc` (registri attraverso una svc non valida), `fpfault` (registri vettoriali attraverso i fault di codice), `stackgrow` (pile pigre), `videostress` (3 decoder hardware insieme).
- **Traccia di avvio di Chromium**: `--trace-startup ... --trace-startup-format=json --trace-startup-file=...`.
