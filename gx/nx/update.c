/*
 * Updates of Chromium NX from the fork's releases on GitHub, offered at the
 * menu. Ported from shodowlo's launcher (gx/launcher/update.c there), for
 * one console and one program that is its own menu.
 *
 * Each release (scripts/release.py) has, besides its files, manifest.txt:
 *
 *	version=0.3.0
 *	tag=v0.3.0
 *	file=chromium-nx.nro <size> <sha-256>
 *	file=chromium-full.sqfs <size> <sha-256>
 *	file=profile.ext4.gz <size> <sha-256>
 *	file=programs.txt <size> <sha-256>
 *
 * When the menu comes, the newest release's is read (GitHub sends
 * releases/latest/download/<name> to it) and, if that is not this version,
 * this version's own, to know what goes with this program. A file is
 * downloaded only when the release's differs from the card's: an update of
 * the program alone does not bring the image again. The image on the card is
 * known by its SHA-256, worked out once and kept next to it
 * (chromium-full.sqfs.sha256, with its size and date).
 *
 * What is taken from a newer release: the program, and whatever of the rest
 * differs. programs.txt is the user's: it is replaced only when it is
 * missing, or when it is still the one of this version's release; one the
 * user changed is left alone, and the release's is put next to it as
 * programs.txt.new. From this version's own release (no newer one): the image
 * when it is missing or not the release's, and programs.txt and the profile's
 * package when they are missing.
 *
 * A download goes into <name>.<start of its SHA-256>.part, which a later try
 * goes on from, and takes the file's place only once all of the files are
 * there and each has the SHA-256 the manifest says: an update cut short
 * leaves the card as it was. The previous program is kept as
 * chromium-nx.nro.old. The profile, apps.txt and the downloads are never
 * touched.
 *
 * curl does HTTPS with the console's own TLS (libnx). Everything runs on a
 * thread of its own; the browser is never kept waiting by it but for the time
 * update_exit() takes to stop it.
 */
#include <switch.h>
#include <curl/curl.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "update.h"
#include "version.h"

/* Where the releases are: <repository>/releases/ on github.com. A test
 * build is given a server of its own (build-nx.sh, UPDATE_RELEASES; a folder
 * laid out by scripts/release.py --local). */
#ifndef UPDATE_RELEASES
#define UPDATE_RELEASES "https://github.com/" UPDATE_REPO "/releases/"
#endif
#define MAX_FILES 8
/* Files at least this large have their SHA-256 kept next to them. */
#define HASH_KEPT_FROM (8 << 20)

enum {
	UPDATE_IDLE,
	UPDATE_CHECKING,
	UPDATE_CHECKED,      /* what is offered is known */
	UPDATE_DOWNLOADING,
	UPDATE_DONE,         /* installed, nothing to start again */
	UPDATE_RESTART,      /* the program or programs.txt was replaced */
	UPDATE_FAILED,       /* error says why */
};

enum { IMAGE_UNKNOWN, IMAGE_OK, IMAGE_MISSING, IMAGE_OTHER };

struct entry {
	char name[64];
	uint64_t size;
	char sha[65];
};

struct manifest {
	int ok;
	char version[16], tag[32];
	int count;
	struct entry files[MAX_FILES];
};

/* A file to download, and the name it takes on the card. */
struct pick {
	const struct entry *e;
	char target[48];
};

static Mutex lock;
static struct {
	int state;
	int newer;              /* the offer is a newer release */
	char latest[16];        /* its version */
	int image;              /* IMAGE_* */
	int offered;            /* files picked */
	uint64_t bytes;         /* what they weigh */
	uint64_t done;          /* downloaded so far, of bytes */
	char error[96];
} status;
static struct manifest latest, current;
static struct pick picks[MAX_FILES];
static int pick_count;
static const struct manifest *picked_from;
static Thread worker;
static int worker_started, cancel_wanted, net_ready;
static uint64_t done_before;   /* bytes of the files already downloaded, this time */

static int cancelled(void)
{
	return __atomic_load_n(&cancel_wanted, __ATOMIC_SEQ_CST);
}

static void set_state(int state)
{
	mutexLock(&lock);
	status.state = state;
	mutexUnlock(&lock);
}

static void fail(const char *why)
{
	mutexLock(&lock);
	snprintf(status.error, sizeof(status.error), "%s", why);
	status.state = UPDATE_FAILED;
	mutexUnlock(&lock);
}

int update_files_missing(void)
{
	return access(UPDATE_DIR "/" UPDATE_IMAGE, F_OK) || access(UPDATE_DIR "/" UPDATE_MENU, F_OK);
}

/* Whether the console says it is on the internet: without it nothing is
 * tried, so that a console offline is not kept waiting on a name to
 * resolve. */
static int online(void)
{
	NifmInternetConnectionType type;
	NifmInternetConnectionStatus state = 0;
	u32 strength;
	int on = 0;

	if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
		on = R_SUCCEEDED(nifmGetInternetConnectionStatus(&type, &strength, &state)) &&
		     state == NifmInternetConnectionStatus_Connected;
		nifmExit();
	}
	return on;
}

static int net(void)
{
	if (!net_ready) {
		if (R_FAILED(socketInitializeDefault()))
			return 0;
		curl_global_init(CURL_GLOBAL_DEFAULT);
		net_ready = 1;
	}
	return 1;
}

static CURL *easy(const char *url)
{
	CURL *c = curl_easy_init();

	if (!c)
		return NULL;
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);   /* GitHub sends files elsewhere */
	curl_easy_setopt(c, CURLOPT_USERAGENT, "chromium-nx/" GX_VERSION);
	curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
	return c;
}

/* ---------- manifests ---------- */

struct text {
	char *data;
	size_t len, room;
};

static size_t to_text(void *p, size_t size, size_t n, void *arg)
{
	struct text *t = arg;

	if (t->len + size * n + 1 > t->room)
		return 0;
	memcpy(t->data + t->len, p, size * n);
	t->len += size * n;
	t->data[t->len] = 0;
	return size * n;
}

/* curl's own time limits were seen not to end a connection to a host that
 * does not answer (upstream): they are kept here, by the console's clock, in
 * curl's progress callback, which is called every second or so whatever
 * happens. */
static u64 deadline;   /* system ticks; 0: none */

static int stop_wanted(void *arg, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
	(void)arg, (void)a, (void)b, (void)c, (void)d;
	return cancelled() || (deadline && armGetSystemTick() > deadline);
}

static int fetch_manifest(const char *url, struct manifest *m)
{
	char data[4096];
	struct text t = { data, 0, sizeof(data) };
	CURL *c = easy(url);
	CURLcode rc;

	memset(m, 0, sizeof(*m));
	data[0] = 0;
	if (!c)
		return 0;
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, stop_wanted);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, to_text);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &t);
	deadline = armGetSystemTick() + armNsToTicks(10000000000ULL);
	rc = curl_easy_perform(c);
	deadline = 0;
	if (rc != CURLE_OK) {
		long code = 0;

		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		mutexLock(&lock);
		if (rc == CURLE_HTTP_RETURNED_ERROR)
			snprintf(status.error, sizeof(status.error), "HTTP %ld", code);
		else if (rc == CURLE_ABORTED_BY_CALLBACK)
			snprintf(status.error, sizeof(status.error), "no answer");
		else
			snprintf(status.error, sizeof(status.error), "%s", curl_easy_strerror(rc));
		mutexUnlock(&lock);
	}
	curl_easy_cleanup(c);
	if (rc != CURLE_OK)
		return 0;
	for (char *line = strtok(data, "\r\n"); line; line = strtok(NULL, "\r\n")) {
		if (!strncmp(line, "version=", 8)) {
			snprintf(m->version, sizeof(m->version), "%s", line + 8);
		} else if (!strncmp(line, "tag=", 4)) {
			snprintf(m->tag, sizeof(m->tag), "%s", line + 4);
		} else if (!strncmp(line, "file=", 5) && m->count < MAX_FILES) {
			struct entry *e = &m->files[m->count];
			unsigned long long size;

			if (sscanf(line + 5, "%63s %llu %64s", e->name, &size, e->sha) == 3 &&
			    !strchr(e->name, '/') && strlen(e->sha) == 64) {
				e->size = size;
				m->count++;
			}
		}
	}
	m->ok = m->version[0] && m->tag[0];
	return m->ok;
}

static const struct entry *find(const struct manifest *m, const char *name)
{
	for (int i = 0; m->ok && i < m->count; i++)
		if (!strcmp(m->files[i].name, name))
			return &m->files[i];
	return NULL;
}

/* -1, 0 or 1, as a is older, the same or newer than b ("0.10.0" > "0.9.2"). */
static int version_compare(const char *a, const char *b)
{
	for (;;) {
		char *end_a, *end_b;
		long x = strtol(a, &end_a, 10), y = strtol(b, &end_b, 10);

		if (x != y)
			return x < y ? -1 : 1;
		if (*end_a != '.' && *end_b != '.')
			return 0;
		a = *end_a == '.' ? end_a + 1 : end_a;
		b = *end_b == '.' ? end_b + 1 : end_b;
	}
}

/* ---------- SHA-256 of files ---------- */

static int hash_file(const char *path, char out[65])
{
	static const char hex[] = "0123456789abcdef";
	FILE *f = fopen(path, "rb");
	Sha256Context ctx;
	u8 hash[SHA256_HASH_SIZE];
	unsigned char *buf = malloc(1 << 20);
	size_t n;

	if (!f || !buf) {
		if (f)
			fclose(f);
		free(buf);
		return 0;
	}
	sha256ContextCreate(&ctx);
	while ((n = fread(buf, 1, 1 << 20, f)) > 0 && !cancelled())
		sha256ContextUpdate(&ctx, buf, n);
	fclose(f);
	free(buf);
	if (cancelled())
		return 0;   /* the browser is starting */
	sha256ContextGetHash(&ctx, hash);
	for (int i = 0; i < SHA256_HASH_SIZE; i++) {
		out[i * 2] = hex[hash[i] >> 4];
		out[i * 2 + 1] = hex[hash[i] & 15];
	}
	out[64] = 0;
	return 1;
}

static void remember_hash(const char *path, const char *sha)
{
	char kept[300];
	struct stat st;
	FILE *f;

	if (stat(path, &st) || st.st_size < HASH_KEPT_FROM)
		return;
	snprintf(kept, sizeof(kept), "%s.sha256", path);
	if (!(f = fopen(kept, "w")))
		return;
	fprintf(f, "%llu %lld %s\n", (unsigned long long)st.st_size, (long long)st.st_mtime, sha);
	fclose(f);
}

/* The SHA-256 of a file of the card, from what was kept of it if the file
 * has not changed since. 0 if there is no such file. */
static int file_hash(const char *path, char out[65])
{
	char kept[300], sha[65];
	unsigned long long size;
	long long mtime;
	struct stat st;
	FILE *f;

	if (stat(path, &st))
		return 0;
	snprintf(kept, sizeof(kept), "%s.sha256", path);
	if (st.st_size >= HASH_KEPT_FROM && (f = fopen(kept, "r"))) {
		int known = fscanf(f, "%llu %lld %64s", &size, &mtime, sha) == 3 &&
			    size == (unsigned long long)st.st_size && mtime == (long long)st.st_mtime;

		fclose(f);
		if (known) {
			memcpy(out, sha, 65);
			return 1;
		}
	}
	if (!hash_file(path, out))
		return 0;
	remember_hash(path, out);
	return 1;
}

/* ---------- checking ---------- */

static void start(void (*fn)(void *))
{
	if (worker_started) {
		threadWaitForExit(&worker);
		threadClose(&worker);
		worker_started = 0;
	}
	/* Below the menu's priority: hashing the image must not take the
	 * menu's processor (Horizon does not share a core between threads of
	 * one priority, and a higher one always comes first). */
	if (R_SUCCEEDED(threadCreate(&worker, fn, NULL, NULL, 0x40000, 0x30, -2)) &&
	    R_SUCCEEDED(threadStart(&worker)))
		worker_started = 1;
	else
		fail("The update could not start");
}

/* Adds e, to go to the card as target, if what the card has differs. */
static void pick(const struct entry *e, const char *target)
{
	struct pick *p = &picks[pick_count++];

	p->e = e;
	snprintf(p->target, sizeof(p->target), "%s", target);
}

/* What to download: from the newer release, or this version's own. */
static void choose(void)
{
	int newer = latest.ok && version_compare(latest.version, GX_VERSION) > 0;
	const struct manifest *m = newer ? &latest : current.ok ? &current : NULL;
	const struct entry *mine;
	char path[300], sha[65], menu_sha[65], other_sha[65];
	int image = IMAGE_UNKNOWN, have, menu_have;
	uint64_t bytes = 0;

	pick_count = 0;
	picked_from = m;
	have = file_hash(UPDATE_DIR "/" UPDATE_IMAGE, sha);
	if (!have)
		image = cancelled() ? IMAGE_UNKNOWN : IMAGE_MISSING;
	else if ((mine = find(&current, UPDATE_IMAGE)))
		image = strcmp(sha, mine->sha) ? IMAGE_OTHER : IMAGE_OK;
	menu_have = file_hash(UPDATE_DIR "/" UPDATE_MENU, menu_sha);
	for (int i = 0; m && i < m->count && !cancelled(); i++) {
		const struct entry *e = &m->files[i];
		int same;

		if (!strcmp(e->name, UPDATE_PROGRAM)) {
			if (newer)
				pick(e, e->name);
			continue;
		}
		if (!strcmp(e->name, UPDATE_MENU)) {
			/* The user's: see the top of this file. */
			if (!menu_have)
				pick(e, e->name);
			else if (newer && strcmp(menu_sha, e->sha))
				pick(e, (mine = find(&current, UPDATE_MENU)) && !strcmp(menu_sha, mine->sha) ?
					UPDATE_MENU : UPDATE_MENU ".new");
			continue;
		}
		if (strcmp(e->name, UPDATE_IMAGE) && strcmp(e->name, UPDATE_PROFILE))
			continue;   /* a file this version knows nothing of */
		snprintf(path, sizeof(path), UPDATE_DIR "/%s", e->name);
		/* The profile's package is only of use while there is no
		 * profile: from this version's release only then. */
		if (!strcmp(e->name, UPDATE_IMAGE))
			same = have && !strcmp(sha, e->sha);
		else if (newer)
			same = file_hash(path, other_sha) && !strcmp(other_sha, e->sha);
		else
			same = !access(path, F_OK) || !access(UPDATE_DIR "/profile.ext4", F_OK);
		if (!same)
			pick(e, e->name);
	}
	for (int i = 0; i < pick_count; i++)
		bytes += picks[i].e->size;
	mutexLock(&lock);
	status.newer = newer;
	snprintf(status.latest, sizeof(status.latest), "%s", m ? m->version : "");
	status.image = image;
	status.offered = pick_count;
	status.bytes = bytes;
	status.state = UPDATE_CHECKED;
	mutexUnlock(&lock);
}

static void check(void *unused)
{
	(void)unused;
	if (!online()) {
		mutexLock(&lock);
		snprintf(status.error, sizeof(status.error), "the console is offline");
		mutexUnlock(&lock);
	} else if (net() && fetch_manifest(UPDATE_RELEASES "latest/download/manifest.txt", &latest) &&
		   !strcmp(latest.version, GX_VERSION)) {
		current = latest;
	} else if (net_ready) {
		fetch_manifest(UPDATE_RELEASES "download/v" GX_VERSION "/manifest.txt", &current);
	}
	choose();
}

void update_check(void)
{
	__atomic_store_n(&cancel_wanted, 0, __ATOMIC_SEQ_CST);
	mutexLock(&lock);
	memset(&status, 0, sizeof(status));
	status.state = UPDATE_CHECKING;
	mutexUnlock(&lock);
	start(check);
}

/* ---------- downloading ---------- */

static int stalled;       /* the last download stopped for want of data */
static curl_off_t last;
static u64 last_change;   /* when the download last moved; 0: not yet */

static int progress(void *arg, curl_off_t total, curl_off_t now, curl_off_t up_total, curl_off_t up_now)
{
	uint64_t resumed = *(uint64_t *)arg;
	u64 tick = armGetSystemTick();

	(void)total, (void)up_total, (void)up_now;
	mutexLock(&lock);
	status.done = done_before + resumed + (uint64_t)now;
	mutexUnlock(&lock);
	/* Nothing received for 30 s: given up (it goes on from there next
	 * time). */
	if (now != last || !last_change) {
		last = now;
		last_change = tick;
	} else if (armTicksToNs(tick - last_change) > 30000000000ULL) {
		last_change = 0;
		stalled = 1;
		return 1;
	}
	return cancelled();
}

/* Where a file of a release is downloaded to: <name>.<start of its
 * SHA-256>.part, so that what is left of a download is only ever continued
 * with the same file, not another version's. */
static void part_path(const struct entry *e, char *out, size_t room)
{
	snprintf(out, room, UPDATE_DIR "/%s.%.12s.part", e->name, e->sha);
}

/* What other versions left of this file, half downloaded, goes. */
static void forget_other_parts(const struct entry *e)
{
	char mine[300], path[600];
	size_t len = strlen(e->name);
	struct dirent *d;
	DIR *dir = opendir(UPDATE_DIR);

	part_path(e, mine, sizeof(mine));
	while (dir && (d = readdir(dir))) {
		size_t n = strlen(d->d_name);

		if (!strncmp(d->d_name, e->name, len) && d->d_name[len] == '.' && n > 5 &&
		    !strcmp(d->d_name + n - 5, ".part")) {
			snprintf(path, sizeof(path), UPDATE_DIR "/%s", d->d_name);
			if (strcmp(path, mine))
				remove(path);
		}
	}
	if (dir)
		closedir(dir);
}

/* One file of a release into its .part, checked. */
static int download(const struct manifest *m, const struct entry *e)
{
	char url[300], part[300], sha[65];
	struct stat st;
	uint64_t resumed = 0;
	CURLcode rc = CURLE_OK;

	snprintf(url, sizeof(url), UPDATE_RELEASES "download/%s/%s", m->tag, e->name);
	part_path(e, part, sizeof(part));
	forget_other_parts(e);
	if (!stat(part, &st))
		resumed = (uint64_t)st.st_size;
	if (resumed > e->size) {
		remove(part);
		resumed = 0;
	}
	if (resumed < e->size) {
		char *buffer = malloc(1 << 20);
		FILE *f = fopen(part, "ab");
		CURL *c = f ? easy(url) : NULL;

		if (!c) {
			if (f)
				fclose(f);
			free(buffer);
			fail("Cannot write to the SD card");
			return 0;
		}
		if (buffer)
			setvbuf(f, buffer, _IOFBF, 1 << 20);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, fwrite);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
		curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)resumed);
		curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progress);
		curl_easy_setopt(c, CURLOPT_XFERINFODATA, &resumed);
		/* A connection that stalls for 30 s is given up. */
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
		stalled = 0;
		last = 0;
		last_change = 0;
		rc = curl_easy_perform(c);
		curl_easy_cleanup(c);
		if (fclose(f) && rc == CURLE_OK)
			rc = CURLE_WRITE_ERROR;
		free(buffer);
	}
	if (rc != CURLE_OK) {
		fail(rc == CURLE_ABORTED_BY_CALLBACK && stalled ? "The connection stopped" :
		     rc == CURLE_ABORTED_BY_CALLBACK ? "The download stopped" :
		     rc == CURLE_WRITE_ERROR ? "Cannot write to the SD card (is it full?)" :
		     "The download failed");
		return 0;
	}
	if (!hash_file(part, sha) || strcmp(sha, e->sha)) {
		if (!cancelled())
			remove(part);
		fail(cancelled() ? "The download stopped" : "The downloaded file was damaged");
		return 0;
	}
	done_before += e->size;
	return 1;
}

/* The checked .part takes its target's place (the card's renames do not
 * replace a file: it goes first). */
static int install(const struct pick *p)
{
	char final[300], part[300], old[300];

	snprintf(final, sizeof(final), UPDATE_DIR "/%s", p->target);
	part_path(p->e, part, sizeof(part));
	snprintf(old, sizeof(old), UPDATE_DIR "/%s.old", p->target);
	remove(old);
	if (!strcmp(p->target, UPDATE_PROGRAM))
		rename(final, old);   /* the previous program is kept */
	else
		remove(final);
	if (rename(part, final)) {
		rename(old, final);
		return 0;
	}
	remember_hash(final, p->e->sha);
	return 1;
}

static void install_picks(void *unused)
{
	int restart = 0;

	(void)unused;
	done_before = 0;
	mutexLock(&lock);
	status.state = UPDATE_DOWNLOADING;
	status.done = 0;
	mutexUnlock(&lock);
	/* The console does not go to sleep in the middle of it. */
	appletSetAutoSleepDisabled(true);
	for (int i = 0; i < pick_count; i++)
		if (!net() || !download(picked_from, picks[i].e)) {
			if (!net_ready)
				fail("No network");
			appletSetAutoSleepDisabled(false);
			return;
		}
	for (int i = 0; i < pick_count; i++) {
		if (!install(&picks[i])) {
			appletSetAutoSleepDisabled(false);
			fail("Cannot replace the files on the SD card");
			return;
		}
		restart |= !strcmp(picks[i].target, UPDATE_PROGRAM) || !strcmp(picks[i].target, UPDATE_MENU);
	}
	appletSetAutoSleepDisabled(false);
	set_state(restart ? UPDATE_RESTART : UPDATE_DONE);
}

/* ---------- what the menu sees ---------- */

void update_line(char *line, size_t room)
{
	int missing = update_files_missing();

	mutexLock(&lock);
	switch (status.state) {
	case UPDATE_CHECKING:
		if (missing)
			snprintf(line, room, "Chromium's files are missing: looking for them");
		else
			line[0] = 0;
		break;
	case UPDATE_CHECKED:
		if (status.offered && status.newer)
			snprintf(line, room, "X: update to %s (%llu MB)", status.latest,
				 (unsigned long long)(status.bytes + (1 << 20) - 1) >> 20);
		else if (status.offered)
			snprintf(line, room, "X: %s Chromium's files (%llu MB)", missing ? "download" : "repair",
				 (unsigned long long)(status.bytes + (1 << 20) - 1) >> 20);
		else if (missing)
			snprintf(line, room, "Chromium's files are missing (%s)    X: look again",
				 status.error[0] ? status.error : "no release has them");
		else
			line[0] = 0;
		break;
	case UPDATE_DOWNLOADING:
		snprintf(line, room, "Downloading: %llu%% of %llu MB    X: stop",
			 (unsigned long long)(status.bytes ? status.done * 100 / status.bytes : 0),
			 (unsigned long long)(status.bytes + (1 << 20) - 1) >> 20);
		break;
	case UPDATE_DONE:
		snprintf(line, room, "Chromium's files are ready");
		break;
	case UPDATE_RESTART:
		snprintf(line, room, "Starting again");
		break;
	case UPDATE_FAILED:
		snprintf(line, room, "%s    X: try again", status.error);
		break;
	default:
		line[0] = 0;
	}
	mutexUnlock(&lock);
}

void update_act(void)
{
	int state, offered;

	mutexLock(&lock);
	state = status.state;
	offered = status.offered;
	mutexUnlock(&lock);
	if (state == UPDATE_DOWNLOADING) {
		__atomic_store_n(&cancel_wanted, 1, __ATOMIC_SEQ_CST);
	} else if (state == UPDATE_CHECKED && offered) {
		__atomic_store_n(&cancel_wanted, 0, __ATOMIC_SEQ_CST);
		set_state(UPDATE_DOWNLOADING);
		start(install_picks);
	} else if (state == UPDATE_FAILED || (state == UPDATE_CHECKED && update_files_missing())) {
		update_check();
	}
}

int update_restart_wanted(void)
{
	int state;

	mutexLock(&lock);
	state = status.state;
	mutexUnlock(&lock);
	return state == UPDATE_RESTART;
}

unsigned update_exit(void)
{
	u64 started = armGetSystemTick();

	/* What is under way stops (a download goes on from there next time),
	 * and the sockets are given back: the browser opens its own, with
	 * more room (host_nx.c). */
	__atomic_store_n(&cancel_wanted, 1, __ATOMIC_SEQ_CST);
	if (worker_started) {
		threadWaitForExit(&worker);
		threadClose(&worker);
		worker_started = 0;
	}
	if (net_ready) {
		curl_global_cleanup();
		socketExit();
		net_ready = 0;
	}
	return (unsigned)(armTicksToNs(armGetSystemTick() - started) / 1000000);
}

void update_restart(void)
{
	update_exit();
	/* Started as an application (a forwarder: what the 39-bit address
	 * space needs) the system starts it again, and with it the new
	 * program on the card. */
	if (appletGetAppletType() == AppletType_Application && R_SUCCEEDED(appletRestartProgram(NULL, 0)))
		while (appletMainLoop())
			svcSleepThread(16666666ULL);
	consoleInit(NULL);
	printf("Chromium NX\n\nThe update is installed: start Chromium NX again.\n\n"
	       "Close it from the HOME menu.\n");
	while (appletMainLoop()) {
		consoleUpdate(NULL);
		svcSleepThread(16666666ULL);
	}
	consoleExit(NULL);
	svcExitProcess();
	__builtin_unreachable();
}
