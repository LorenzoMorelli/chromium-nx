# Chromium NX: cosa resta da fare

Aggiornato il 21 ottobre 2026. Quello che è stato imparato strada facendo (misure, scelte, cose provate e scartate) sta in [`lezioni.md`](lezioni.md); qui solo il lavoro aperto.

## Stato

- **Netflix con Widevine**: funziona da Atmosphère con la patch di Mesosphere (46 minuti senza crash nella run 121). Restano blocchi di 1-2 s del thread della pagina: è JavaScript di Netflix a 1 GHz, non gx.
- **YouTube**: fluido a sufficienza (checkpoint `f97bb7d`), video limitato a 720 righe.
- **Avvio**: finestra a ~4 s, prima pagina a ~7 s (run 147-149).
- **Estensioni dal Web Store, download, estensioni e file temporanei sulla SD**, chiusura pulita da HOME: fatti.
- **Firmware 23.0.1 / Atmosphère 1.12.1 (21 ottobre)**: l'aggiornamento aveva tolto la patch di Mesosphere (run 149: Widevine caduto alla prima svc, Netflix bloccato). Patch rifatta per la 1.12.1 (`gx/nx/mesosphere-1.12.1-gx.bin`, package3 in `patched/atmosphere/`): **provata dall'utente, Netflix riproduce di nuovo i contenuti DRM**.

## Pulizia e voci del menu

A. **`programs.txt` ridotto a quello che serve**: oggi `patched/switch/chromium-nx/programs.txt` ha, oltre alla voce di Chromium, i test `videostress`, `stackgrow`, `fpfault` e il blocco `#menu` con `hello`, `threads`, `dl`, `timers`, `rawsvc`, `gles`, `net`, `curl`, `-t hello`. I test hanno risposto alle loro domande (run 96-111, 13 ottobre per `rawsvc`): togliere le voci dal `programs.txt` di `patched/` e da quello che `build-nx.sh` scrive con `DEV=1`, e il `sysroot/` che serve solo a loro dalla SD (`patched/switch/chromium-nx/sysroot/`). I sorgenti in `gx/tests/` e il banco del PC restano: servono ancora per verificare le modifiche sul PC. Da decidere con l'utente se tenere `rawsvc` (prova della patch di Mesosphere dopo un aggiornamento di Atmosphère: utile proprio ora) dietro `DEV=1`. Anche il nome della voce di Chromium va accorciato (oggi elenca i flag).

B. **Modalità "app Netflix"**: una seconda voce del menu (o un secondo NRO/forwarder, da valutare con Sphaira) che apre direttamente `https://www.netflix.com/` a schermo intero, senza barra degli indirizzi né schede. Da provare sul banco, in ordine: `--app=https://www.netflix.com/` (finestra senza interfaccia del browser), `--kiosk` (schermo intero vero; attenzione: gx tiene già lo stato fullscreen in `wl.c` e il tasto − è F11), oppure F11 mandato da gx all'avvio. Stesso profilo della voce normale (login e Widevine condivisi; un solo processo, quindi le due voci non girano insieme). Da verificare: che B/X/A e la tastiera funzionino senza la barra, che l'uscita da HOME resti pulita, che il riquadro "Premi Esc" non faccia uscire dal fullscreen. Eventualmente lo user agent e la scala della pagina adatti allo schermo da 720 righe.

C. **Valutare una versione "leggera" per Netflix, come l'app YouTube ufficiale per Switch.** Quell'app, a quanto risulta, è un guscio sopra il browser di sistema della console che carica l'interfaccia TV di YouTube (youtube.com/tv), pensata per telecomandi e hardware debole: è questo che la rende leggera, non un motore diverso. Per Netflix il punto da verificare per primo è se esiste un'interfaccia web "TV" equivalente: le app Netflix per TV e console sono native (non una pagina servita da netflix.com), quindi probabilmente non c'è un equivalente diretto. Alternative da misurare: la pagina desktop con anteprime automatiche spente, la versione mobile con uno user agent Android (più leggera, ma su Android Netflix spinge verso l'app), Chromium con meno funzioni accese (`--disable-features`, cache più piccole) solo nella voce "app". Il browser di sistema della Switch non va bene come base: non ha Widevine. Esito atteso: una nota con misure (CPU del thread della pagina, memoria, tempo alla riproduzione) e una raccomandazione, prima di scrivere codice.

## Comportamento del browser

1. **L'errore di YouTube "something went wrong"** dopo circa 60 s. Sospetto le pubblicità mid-roll, in VP9 o AV1, che il filtro della pagina rifiuta. Mai verificato; potrebbe essere migliorato dal riassetto delle priorità, che ha tolto la fame al thread della pagina.
2. **Front-end più leggero per YouTube** (m.youtube.com, o l'interfaccia TV con il suo user agent): idea mai provata, riduce il lavoro della pagina a 1 GHz.
3. **`DISK: Cannot write to disk ... FILE_ERROR_NOT_FOUND`** di Blink (`disk_data_allocator.cc`, sei righe nella run 149, una per thread): Blink non trova il file su cui scaricare dati, probabilmente nella `TMPDIR` sulla SD (gfuse). Da riprodurre sul banco.
4. Download: `chrome://downloads` vuoto e la X per annullare un download nel riquadro che non fa nulla (run 132). Mai guardati.
5. AdGuard (152 MB) installato sulla SD mai provato a fondo; gfuse ha i limiti `MAX_NODES` 4096 e `MAX_FILES` 64, e FAT32 rifiuta file oltre 4 GB (EFBIG).

## Senza DevTools

6. **Togliere la dipendenza da DevTools** (`--remote-debugging-pipe`, `cdp.c`): oggi serve per lo script iniettato (codec H.264/720p, formati DRM, popup come schede, Web Store), la tastiera sui campi di testo, i tasti B/X/A, la segnalazione di memoria scarsa e la diagnostica. Con DevTools collegato Chromium tratta ogni pagina come "sotto debugger" (run 126: "Debugger paused in another tab", corretto con `Runtime.runIfWaitingForDebugger`). Alternativa: lo script come estensione caricata all'avvio (content script nel mondo della pagina, a document_start), B/X come scorciatoie da tastiera (Alt+←, F5) mandate da `wl.c`, la tastiera con il protocollo Wayland text-input. Qualche giorno di lavoro; nessun problema noto oggi, serve ad avere un browser "normale" agli occhi dei siti.

## Supporto docked e 1080p

7. **Uscita a 1080 in modalità docked**, e con quella il video a 1080 righe, oggi fermo a 720 nel filtro della pagina (`cdp.c`, `tall()`). Il DRM resta a 720 in ogni caso: lo decodifica la CDM in software. (Il 1080p30 in portatile è stato provato e tolto: run 63-64.)

## Robustezza, dal code review

8. **NAT**: `nat_tx` nel contesto del kernel aspetta un lock tenuto durante le chiamate ai socket; tenute fino a 13 ms. Fix: ring con lock proprio (un primo tentativo ha rotto il test `net` del banco per una corsa: `nat.c` è quello committato). Solo se un log lo mostra negli scatti.
9. **Gli altri lock dell'host con consegna a mano** (semafori LKL, gmem, log): stessa classe del difetto dei futex, ma molto meno frequentati. Nessuna evidenza che pesino.
10. **Il contatore dei blocchi del kernel e la passata da 200 ms ogni 30 s** (`report_kernel_use`): priorità bassa, 0,7% di un core. Il fix "giusto" (contare in sottrazione alle smappature) rende il contatore una stima senza correzione: rischio di memoria rifiutata al browser in momenti casuali.
11. **Memoria del decoder in modalità applet** (48 MB tenuti): mai misurata.
12. **Il write-behind del disco del profilo** risponde subito ai FLUSH: l'ordine verso la scheda è mantenuto (copie fra un FLUSH e l'altro), ma un crash nella finestra di ritardo perde le ultime scritture.
13. **`clone() asks for a process`** dopo i download (run 135): qualcosa prova a lanciare un programma. Mai guardato.

## Avvio

14. Quello che resta prima della finestra è la velocità della SD (circa 67 MB/s: il binario di Chromium, 260 MB, si legge in ~2,6 s) e ~1,5 s di inizializzazione di Chromium. Idea non fatta: mappare il codice al primo uso con i siti delle svc precalcolati alla build (oggi `plan_svcs` legge tutto il file); guadagno stimato ≤ 1 s, rischio di scatti dopo.

## Shader e GPU

15. **Mesa ricompilato con la cache degli shader**: il Mesa di devkitPro (20.1.0-rc3) la vieta su Horizon (errore di meson) e disabilita pthread, zlib e zstd; servono patch a `util/disk_cache.c` (niente mmap di file su libnx), un backend di thread per `util/u_queue` e una directory sulla SD. Uno o due giorni più iterazioni sulla console; il guadagno è la sola fase GLSL→TGSI (nvc0 non mette in cache il codice finale), cioè forse metà dei ~1 s di compilazione al primo video. All'avvio non serve (30 shader in 46 ms).
16. **`--disable-gpu-rasterization`** come prova gratuita in `programs.txt`: meno shader da compilare e meno lavoro sul thread GPU durante il caricamento. Una run.

## Un ordine possibile

Prima A (pulizia, piccola) e B (la modalità app, quasi tutta sul banco); C è una valutazione da fare con B in mano. Poi la 1 decide se YouTube è usabile oltre il minuto; la 3 è piccola e si fa sul banco.
