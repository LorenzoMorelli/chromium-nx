/*
 * cdp.c - a screen and inputs for a headless Chromium.
 *
 * chromium-headless-shell has no window, but it can be driven through the
 * Chrome DevTools Protocol: with --remote-debugging-pipe it reads commands on
 * its descriptor 3 and writes answers and events on 4, as JSON texts ended by
 * a zero byte. One host thread holds the other ends of those pipes (they are
 * the kernel's, so it talks through LKL like the guest), asks for a
 * "screencast" of the page, hands each picture to the host to show, and
 * turns what the user does into input events of the protocol.
 *
 * Only what is needed is read out of the JSON, by looking for the keys: the
 * messages are Chromium's own and their shape is known.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <lkl.h>
#include "gx.h"
#include "cdp.h"

#define MESSAGE_MAX (8UL << 20)
#define HOST_READ_FD 250    /* our ends, out of the way of the guest's */
#define HOST_WRITE_FD 251

static int next_id = 1;
static int window;          /* Chromium shows itself: see cdp_start() */
static unsigned pressure_sent;   /* see check_memory() */
static int pressure_id;          /* the id of the last one, for its answer */
static int ask, wanted, page_action;   /* between wl.c's thread and ours */
static int wanted_x, wanted_y;         /* where, for a CDP_CLICK wanted */
static int pointer_action;            /* 1: pictures for the mouse's pointer, 2: no more */
/* Who wants those pictures: the pointer moving (cdp_pointer()), the overlay
 * open (cdp_repaint()). */
static int pointer_wants, overlay_wants;
/* A page's file chooser (<input type=file>): Chromium has no dialog of its
 * own to show here, so it says when one is wanted (Page.fileChooserOpened)
 * and the file is given back to it (cdp_file_chosen()). From
 * shodowlo/chromium-nx. */
static char chooser_session[128], chosen[1100];
static int chooser_node, chooser_wanted, chosen_ready;
/* With a window there may be several pages, one per tab, each with a session
 * of its own; they come and go as tabs do. */
#define MAX_PAGES 16
static char pages[MAX_PAGES][128];
static int page_count;
static uint64_t ask_deadline;
#define ASK_WAIT_NS 500000000ULL   /* what the page has to answer A in */

/* How long the page took to answer A, with the diagnostics, the first
 * times: the page's thread answers, and a busy one makes A slow. */
static void ask_answered(const char *what)
{
	static int told;

	if (gx_diag && told++ < 30)
		host_log("gx: A: the page answered in %lu ms (%s)\n",
			 (unsigned long)((host_now_ns() + ASK_WAIT_NS - ask_deadline) / 1000000), what);
}
static uint64_t tap_check;   /* when to ask whether a touch was on text */

/*
 * What every page is given when Chromium has a window: a way to tell whether
 * what has the focus is text to edit, and a note of when the user touched such
 * text, which is when the keyboard should come up without being asked for: we
 * ask for that note after each touch (cdp_touched()). Not a binding: its calls
 * only come with Runtime.enable, which sites that look for robots can tell.
 */
static const char page_script[] =
	"(function(){if(window.__gx)return;window.__gx=1;"
	"function ed(e){if(!e)return false;if(e.isContentEditable)return true;"
	"if(e.readOnly||e.disabled)return false;if(e.tagName=='TEXTAREA')return true;"
	"if(e.tagName!='INPUT')return false;"
	"return['text','search','url','email','password','tel','number'].indexOf(e.type)>=0}"
	"window.__gxText=function(){var a=document.activeElement;"
	"while(a&&a.shadowRoot&&a.shadowRoot.activeElement)a=a.shadowRoot.activeElement;return ed(a)};"
	/* Where on the screen what has the focus is to be clicked, for A: the
	 * middle of it, the window's bar above the page if it has one; ''
	 * for nothing in particular, or what keys work better on (a list to
	 * choose from, a frame with a page of its own). A click, not Enter:
	 * Enter on the button of Netflix's player pressed it and was the
	 * player's key for the same, paused and played again. */
	"window.__gxPlace=function(){var a=document.activeElement;"
	"while(a&&a.shadowRoot&&a.shadowRoot.activeElement)a=a.shadowRoot.activeElement;"
	"if(!a||a==document.body||a==document.documentElement||a.tagName=='SELECT'||a.tagName=='IFRAME')return'';"
	"var r=a.getBoundingClientRect(),d=devicePixelRatio,x=(r.left+r.width/2)*d,y=(r.top+r.height/2)*d;"
	"if(r.width<1||r.height<1||x<0||y<0||x>=innerWidth*d||y>=innerHeight*d)return'';"
	"return Math.round(x)+','+Math.round(y+screen.height-innerHeight*d)};"
	"document.addEventListener('click',function(v){"
	"if(v.isTrusted&&(v.pointerType=='touch'||v.pointerType=='mouse')&&window.__gxText())window.__gxTap=Date.now()},true);"
	/* Video is decoded by the processor here, and VP9 and AV1 cost it far
	 * more than H.264: a page that asks is told they cannot be played, and
	 * serves H.264 instead (what the h264ify extension does). */
	"var no=/vp8|vp9|vp09|av01/i;"
	/* What is put in place of the browser's own functions looks like them
	 * to a page that checks (sites that look for robots do): the same name,
	 * and "[native code]" when its source is asked for. */
	"var W=new WeakMap(),T=Function.prototype.toString;"
	"Function.prototype.toString=function toString(){return W.has(this)?W.get(this):T.call(this)};"
	"W.set(Function.prototype.toString,T.call(T));"
	"function nat(g,f){W.set(g,T.call(f));Object.defineProperty(g,'name',{value:f.name});return g}"
	/* Nor anything taller than the screen: every picture is copied out of
	 * the decoder and into the GPU, for nothing if it is then shrunk (1080
	 * lines when the console is docked and draws at 1080, not before). Nor
	 * more than 30 pictures a second: the screen shows about 45, and a
	 * video at 60 drops some of them all the time. */
	"function tall(t,h){var m=/height=(\\d+)/.exec(t),r=/framerate=([\\d.]+)/.exec(t);"
	"return m&&+m[1]>(h||720)||r&&+r[1]>30}"
	"function not(o,f){var g=o&&o[f];if(g)o[f]=nat(function(t){return no.test(t)||tall(t)?"
	"(f=='canPlayType'?'':false):g.apply(this,arguments)},g)}"
	"not(window.MediaSource,'isTypeSupported');not(window.ManagedMediaSource,'isTypeSupported');"
	"not(HTMLMediaElement.prototype,'canPlayType');"
	/* A page's popup window opens as a tab: gx shows one window, a second
	 * one covers it whole (a page with no tabs or address of its own), a
	 * dialog in it holds every page of the browser (one process), and
	 * when it goes the first one had lost the input (run 126). Only
	 * noopener and noreferrer are kept of what the page asked. */
	"var wo=window.open;if(wo)window.open=nat(function open(u,n,f){var k=typeof f=='string'&&f.match(/noopener|noreferrer/g);"
	"return wo.call(this,u,n,k?k.join(','):undefined)},wo);"
	"var mc=navigator.mediaCapabilities,di=mc&&mc.decodingInfo;"
	"if(di)mc.decodingInfo=nat(function(c){var v=c&&c.video;"
	"if(v&&(no.test(v.contentType)||v.height>720||v.framerate>30))"
	"return Promise.resolve({supported:false,smooth:false,powerEfficient:false});"
	"return di.apply(this,arguments)},di)"
	/* And the same for video that is encrypted: a site with DRM asks for
	 * the formats it would use with requestMediaKeySystemAccess, which
	 * gets them with the others taken out, and refuses if none is left.
	 * There the limit is 720 lines whatever the screen: that video is
	 * decoded by the CDM itself, on the processor, not by the hardware. */
	";var ka=navigator.requestMediaKeySystemAccess;"
	"if(ka)navigator.requestMediaKeySystemAccess=nat(function(k,cs){var l=[].slice.call(cs||[]).map(function(c){"
	"var v=c.videoCapabilities;if(!v||!v.length)return c;"
	"v=v.filter(function(x){return!no.test(x.contentType||'')&&!tall(x.contentType||'',720)});"
	"return v.length?Object.assign({},c,{videoCapabilities:v}):null}).filter(Boolean);"
	"return l.length?ka.call(this,k,l):Promise.reject(new DOMException('Unsupported keySystem or supportedConfigurations.','NotSupportedError'))},ka)"
	/* With -P (cdp_no_previews, the apps' entry) the sites' previews are
	 * not played: play() is refused as when autoplay is blocked, and what
	 * starts by itself is paused. Each is video the processor decodes, or
	 * decrypts, and the page drives; the user found Netflix better so (run
	 * 168, plan item C). On Netflix a video plays only in its player
	 * (/watch/), whose play() comes long after the click. Elsewhere a
	 * video plays within 15 s of a touch, a click or Enter (A clicks; the
	 * d-pad's arrows do not count, nor does the pointer passing over), or
	 * when it fills most of the window; once played so, the same element
	 * plays freely (the next video of a list in the same player). Not
	 * <audio>: music goes on from one track to the next by itself. */
	";var np=0;if(np){var nf=location.host=='www.netflix.com',ui=-1e9,ok=new WeakSet(),"
	"mk=function(e){if(e.type!='keydown'||e.key=='Enter'||e.key==' ')ui=performance.now()};"
	"['pointerdown','click','keydown'].forEach(function(t){addEventListener(t,mk,true)});"
	"var pv=function(v){if(nf)return!/^\\/watch\\//.test(location.pathname);"
	"if(v.tagName!='VIDEO'||ok.has(v))return false;var r=v.getBoundingClientRect();"
	"if(performance.now()-ui<15000||document.fullscreenElement||r.width*r.height>=innerWidth*innerHeight*.6){ok.add(v);return false}return true},"
	"nr=0,np2=0,pl=HTMLMediaElement.prototype.play;HTMLMediaElement.prototype.play=nat(function play(){"
	"if(pv(this)){nr++;return Promise.reject(new DOMException('play() can only be initiated by a user gesture.','NotAllowedError'))}return pl.apply(this,arguments)},pl);"
	"document.addEventListener('play',function(v){if(v.target.pause&&pv(v.target)){np2++;v.target.pause()}},true);"
	/* For the diagnostics (buffered_script): play() refused, videos paused. */
	"window.__gxNP=function(){return nr+'/'+np2}}"
	/* The Chrome Web Store installs through an API of its own
	 * (webstorePrivate), which Chromium in one process does not give its
	 * pages: "Add to Chrome" stays greyed. The button is given back and
	 * fetches the extension's package from Google, which Chromium installs
	 * after asking (the policy made in build-chromium.sh allows it, coming
	 * from the store). The extension is the one of the page at the time. */
	";if(location.host=='chromewebstore.google.com'){"
	"var xi=function(){var m=/\\/detail\\/(?:[^\\/]+\\/)?([a-p]{32})/.exec(location.pathname);return m&&m[1]};"
	"new MutationObserver(function(){if(xi())document.querySelectorAll('button[disabled]').forEach(function(b){"
	"if(/Chrome/.test(b.textContent)){b.disabled=false;b.__gx=1}})})"
	".observe(document,{subtree:true,childList:true,attributes:true,attributeFilter:['disabled']});"
	"document.addEventListener('click',function(v){var b=v.target.closest&&v.target.closest('button'),i=xi();"
	"if(!b||!b.__gx||!i)return;v.preventDefault();v.stopImmediatePropagation();"
	"location.href='https://clients2.google.com/service/update2/crx?response=redirect&prodversion='"
	"+(/Chrome\\/([\\d.]+)/.exec(navigator.userAgent)||[0,'154.0.0.0'])[1]"
	"+'&acceptformat=crx3&x=id%3D'+i+'%26installsource%3Dondemand%26uc'},true)}"
	/* Our names on the window are not listed (Object.keys, for..in):
	 * sites that look for robots look for such things. */
	";window.__gxTap=0;['__gx','__gxText','__gxPlace','__gxTap','__gxNP'].forEach(function(n){"
	"if(n in window)Object.defineProperty(window,n,{value:window[n],writable:true,configurable:true,enumerable:false})})"
	"})()";

/* The same refusals in a page's workers: a player can make its MediaSource
 * there (YouTube does, on its desktop site), where the page's script does not
 * reach, and then plays AV1 or VP9, which the processor decodes at a few
 * pictures a second. Each worker is held at its start until this has run.
 * From shodowlo/chromium-nx. */
static const char worker_script[] =
	"(function(){if(self.__gx)return;self.__gx=1;"
	"var no=/vp8|vp9|vp09|av01/i;"
	"var W=new WeakMap(),T=Function.prototype.toString;"
	"Function.prototype.toString=function toString(){return W.has(this)?W.get(this):T.call(this)};"
	"W.set(Function.prototype.toString,T.call(T));"
	"function nat(g,f){W.set(g,T.call(f));Object.defineProperty(g,'name',{value:f.name});return g}"
	"function tall(t){var m=/height=(\\d+)/.exec(t),r=/framerate=([\\d.]+)/.exec(t);"
	"return m&&+m[1]>720||r&&+r[1]>30}"
	"function not(o,f){var g=o&&o[f];if(g)o[f]=nat(function(t){return no.test(t)||tall(t)?false:"
	"g.apply(this,arguments)},g)}"
	"not(self.MediaSource,'isTypeSupported');not(self.ManagedMediaSource,'isTypeSupported');"
	"var mc=self.navigator&&navigator.mediaCapabilities,di=mc&&mc.decodingInfo;"
	"if(di)mc.decodingInfo=nat(function(c){var v=c&&c.video;"
	"if(v&&(no.test(v.contentType)||v.height>720||v.framerate>30))"
	"return Promise.resolve({supported:false,smooth:false,powerEfficient:false});"
	"return di.apply(this,arguments)},di)"
	"})()";
static char session[128];   /* the page we are attached to, once we are */

int cdp_no_previews;
int cdp_test_no_script, cdp_test_no_attach, cdp_test_errors;   /* -Xs, -Xa, -Xe (host_nx.c) */
const char *cdp_app_url;

/*
 * The last page closed (the X of the last tab) was the end of the browser,
 * with nothing on the screen but black (the user). The browser of the
 * Chromium entry is kept alive without windows (--keep-alive-for-test)
 * and a window opened again when no page has been left for a second (a page
 * that is only replaced is gone for less), with a new tab or the app's
 * address. Not while the session ends (gx_end_session()).
 */
static volatile int session_ending;
static uint64_t pageless_since, reopened_at;
static void send_command(const char *to, const char *method, const char *params);

void cdp_session_ends(void)
{
	session_ending = 1;
}

/*
 * -Z<percent>: the app's site (--app=) zoomed so much, as the browser's menu
 * does it: an entry of the profile's per-site zooms (Preferences), written
 * before the browser starts. Netflix at 125% has a narrower layout, fewer
 * titles a row, a quarter fewer elements for its page's thread (plan item C,
 * run 171). A zoom the user set for the site is kept: only a site with none
 * is given one. Chromium writes Preferences as JSON with no spaces.
 */
/* ln(x), for the zooms there are (0.25-5): 2 atanh((x-1)/(x+1)) as a
 * series, without libm, which the bench's gx does not link. */
static double ln(double x)
{
	double y = (x - 1) / (x + 1), term = y, sum = 0;

	for (int k = 1; k < 200; k += 2, term *= y * y)
		sum += term / k;
	return 2 * sum;
}

void cdp_zoom_profile(int percent)
{
	static const char path[] = "/root/profile/Default/Preferences", key[] = "\"per_host_zoom_levels\":{\"x\":{";
	char host[128], entry[300], *text, *out, *at;
	const char *from, *to, *add, *close = "";
	long n = 0, got, size = 4 << 20;
	time_t now = time(NULL);
	int fd;

	if (!percent || !cdp_app_url || !(from = strstr(cdp_app_url, "://")))
		return;
	from += 3;
	to = from + strcspn(from, "/:?#");
	if (to == from || to - from >= (long)sizeof(host))
		return;
	snprintf(host, sizeof(host), "%.*s", (int)(to - from), from);
	fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	if (fd < 0) {
		host_log("gx: zoom: the profile has no Preferences yet: %s at 100%%\n", host);
		return;
	}
	text = malloc(size);
	out = malloc(size + 1024);
	while (text && n < size - 1 && (got = lkl_sys_read(fd, text + n, size - 1 - n)) > 0)
		n += got;
	lkl_sys_close(fd);
	if (!text || !out || n <= 0 || n >= size - 1 || text[0] != '{') {
		free(text);
		free(out);
		return;
	}
	text[n] = 0;
	snprintf(entry, sizeof(entry), "\"%s\":{\"last_modified\":\"%lld\",\"zoom_level\":%.17g}", host,
		 (long long)(now > 1000000000 ? now + 11644473600LL : 13400000000LL) * 1000000,
		 ln(percent / 100.0) / ln(1.2));
	if ((at = strstr(text, key))) {
		char mine[160];

		snprintf(mine, sizeof(mine), "\"%s\":{", host);
		if (strstr(at, mine) && strstr(at, mine) < strstr(at, "}}}")) {
			host_log("gx: zoom: %s keeps the zoom it has\n", host);
			free(text);
			free(out);
			return;
		}
		at += strlen(key);
		add = entry;
	} else if ((at = strstr(text, "\"partition\":{"))) {
		at += strlen("\"partition\":{");
		add = "\"per_host_zoom_levels\":{\"x\":{";
		close = "}}";
	} else {
		at = text + 1;
		add = "\"partition\":{\"per_host_zoom_levels\":{\"x\":{";
		close = "}}}";
	}
	/* What comes in, and a comma if something follows it in its object. */
	n = snprintf(out, size + 1024, "%.*s%s%s%s%s%s", (int)(at - text), text, add,
		     add == entry ? "" : entry, close, *at == '}' ? "" : ",", at);
	fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_TRUNC, 0);
	if (fd >= 0 && lkl_sys_write(fd, out, n) == n)
		host_log("gx: zoom: %s at %d%% in the profile\n", host, percent);
	else
		host_log("gx: zoom: Preferences could not be written\n");
	if (fd >= 0)
		lkl_sys_close(fd);
	free(text);
	free(out);
}

static void reopen_check(void)
{
	char params[600];
	int left = 0;

	for (int i = 0; i < MAX_PAGES; i++)
		left += pages[i][0] != 0;
	if (left || !page_count || session_ending) {
		pageless_since = reopened_at = 0;
		return;
	}
	/* Once asked, the window may take a while: the bench took more than a
	 * second, and two came. */
	if (reopened_at && host_now_ns() - reopened_at < 30000000000ULL)
		return;
	if (!pageless_since) {
		pageless_since = host_now_ns();
		return;
	}
	if (host_now_ns() - pageless_since < 1000000000ULL)
		return;
	pageless_since = 0;
	reopened_at = host_now_ns();
	snprintf(params, sizeof(params), "{\"url\":\"%.500s\",\"newWindow\":true}",
		 cdp_app_url ? cdp_app_url : "chrome://newtab/");
	send_command("", "Target.createTarget", params);
	host_log("gx: the last page was closed: a window again, with %s\n", cdp_app_url ? cdp_app_url : "a new tab");
}

/*
 * How smooth it is, written to the log every few seconds: how many pictures
 * came, how large, and where the time of each went. "pipe" is from the first
 * byte of a picture to its last, "show" is the host decoding and displaying
 * it, and "wait" is from our acknowledgement (sent as soon as a picture is
 * complete) to the first byte of the next one, which is Chromium drawing and
 * compressing when the page is changing (and nothing at all when it is not:
 * the longest waits are the user reading).
 */
#define STATS_PERIOD_NS 5000000000ULL

int cdp_frames_per_second;

static struct {
	uint64_t since, second_since;
	uint64_t first_byte, acked;
	int frames, second_frames, inputs;
	uint64_t bytes, pipe_ns, show_ns, show_max, wait_ns, wait_max;
} stats;

static void stats_frame(size_t bytes, uint64_t complete, uint64_t shown)
{
	uint64_t wait = stats.acked && stats.first_byte > stats.acked ? stats.first_byte - stats.acked : 0;

	stats.frames++;
	stats.second_frames++;
	stats.bytes += bytes;
	stats.pipe_ns += complete - stats.first_byte;
	stats.show_ns += shown - complete;
	if (shown - complete > stats.show_max)
		stats.show_max = shown - complete;
	stats.wait_ns += wait;
	if (wait > stats.wait_max)
		stats.wait_max = wait;
	stats.acked = complete;
}

static void stats_tick(uint64_t now)
{
	if (!stats.since)
		stats.since = stats.second_since = now;
	if (now - stats.second_since >= 1000000000ULL) {
		cdp_frames_per_second = stats.second_frames;
		stats.second_frames = 0;
		stats.second_since = now;
	}
	if (now - stats.since < STATS_PERIOD_NS)
		return;
	if (stats.frames) {
		int n = stats.frames;

		host_log("gx: %d pictures in 5 s (%d.%d per second), %lu KB each; per picture: "
			 "pipe %lu ms, show %lu ms (%lu at most), wait %lu ms (%lu at most); %d inputs\n",
			 n, n / 5, n * 2 % 10, (unsigned long)(stats.bytes / n >> 10),
			 (unsigned long)(stats.pipe_ns / n / 1000000),
			 (unsigned long)(stats.show_ns / n / 1000000),
			 (unsigned long)(stats.show_max / 1000000),
			 (unsigned long)(stats.wait_ns / n / 1000000),
			 (unsigned long)(stats.wait_max / 1000000), stats.inputs);
	}
	stats.since = now;
	stats.frames = stats.inputs = 0;
	stats.bytes = stats.pipe_ns = stats.show_ns = stats.show_max = 0;
	stats.wait_ns = stats.wait_max = 0;
}

static void send_text(const char *text, size_t len)
{
	for (size_t done = 0; done < len + 1;) {   /* with its final zero */
		long n = lkl_sys_write(HOST_WRITE_FD, text + done, len + 1 - done);

		if (n <= 0)
			return;
		done += n;
	}
}

/* Sends a command to a session, or to the browser itself if to is "". */
static void send_command(const char *to, const char *method, const char *params)
{
	char text[9000];
	int n;

	if (to[0])
		n = snprintf(text, sizeof(text), "{\"id\":%d,\"sessionId\":\"%s\",\"method\":\"%s\",\"params\":%s}",
			     next_id++, to, method, params);
	else
		n = snprintf(text, sizeof(text), "{\"id\":%d,\"method\":\"%s\",\"params\":%s}",
			     next_id++, method, params);
	if (n > 0 && n < (int)sizeof(text))
		send_text(text, n);
	else
		host_log("gx: cdp: %s is too long to send, and was left out\n", method);
}

/* Sends a command to the page (or to the browser before there is a page). */
static void command(const char *method, const char *params_fmt, ...)
{
	char params[3072] = "{}";
	va_list ap;

	if (params_fmt) {
		va_start(ap, params_fmt);
		vsnprintf(params, sizeof(params), params_fmt, ap);
		va_end(ap);
	}
	send_command(session, method, params);
}

/* Sends a command to every page there is. */
static void page_command(const char *method, const char *params)
{
	for (int i = 0; i < MAX_PAGES; i++)
		if (pages[i][0])
			send_command(pages[i], method, params);
}

/* Copies the string value of "key" out of a message; returns its length, or
 * -1. Enough for values without escapes: identifiers, base64. */
static long string_value(const char *message, const char *key, char *out, size_t room)
{
	char pattern[64];
	const char *start, *end;

	snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
	start = strstr(message, pattern);
	if (!start)
		return -1;
	start += strlen(pattern);
	end = strchr(start, '"');
	if (!end || (size_t)(end - start) >= room)
		return -1;
	memcpy(out, start, end - start);
	out[end - start] = 0;
	return end - start;
}

/* Decodes base64 in place; returns the number of bytes. */
static size_t base64_decode(char *text, size_t len)
{
	static signed char value[256];
	uint8_t *out = (uint8_t *)text;
	uint32_t bits = 0;
	int count = 0;

	if (!value['B']) {
		static const char alphabet[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

		memset(value, -1, sizeof(value));
		for (int i = 0; i < 64; i++)
			value[(unsigned char)alphabet[i]] = i;
	}
	for (size_t i = 0; i < len; i++) {
		int v = value[(unsigned char)text[i]];

		if (v < 0)
			continue;
		bits = bits << 6 | v;
		if (++count == 4) {
			*out++ = bits >> 16;
			*out++ = bits >> 8;
			*out++ = bits;
			count = 0;
		}
	}
	if (count == 3) {
		*out++ = bits >> 10;
		*out++ = bits >> 2;
	} else if (count == 2) {
		*out++ = bits >> 4;
	}
	return out - (uint8_t *)text;
}

/* Writes text as the inside of a JSON string. */
static void json_escape(char *out, size_t room, const char *text)
{
	size_t n = 0;

	for (; *text && n + 7 < room; text++) {
		unsigned char c = *text;

		if (c == '"' || c == '\\') {
			out[n++] = '\\';
			out[n++] = c;
		} else if (c < 0x20) {
			n += snprintf(out + n, room - n, "\\u%04x", c);
		} else {
			out[n++] = c;
		}
	}
	out[n] = 0;
}

/* The page's script as it is given (-P turns the previews' part on: "np=0"
 * is in it once), escaped for JSON. */
static void page_source(char *script, size_t room)
{
	static char source[sizeof(page_script)];
	char *np;

	memcpy(source, page_script, sizeof(page_script));
	if (cdp_no_previews && (np = strstr(source, "var np=0;")))
		np[7] = '1';
	json_escape(script, room, source);
}

/* With the diagnostics, what a page says of the browser that a site can
 * hold against it, as a robot check reads it: the time zone (UTC, from an
 * Italian address, stopped YouTube's videos after a minute:
 * console_time_zone() in host_nx.c), navigator.webdriver, the screen and the
 * window, touch and pointer, WebGL, a canvas's pixels, audio, plugins. To
 * compare the console with a PC where YouTube plays on. */
static const char probe_script[] =
	"(()=>{const r=[],t=(n,f)=>{try{r.push(n+' '+f())}catch(e){r.push(n+' !'+e.name)}};"
	"t('zone',()=>Intl.DateTimeFormat().resolvedOptions().timeZone+' '+(-new Date().getTimezoneOffset()));"
	"t('webdriver',()=>navigator.webdriver);"
	"t('screen',()=>[screen.width,screen.height,screen.availWidth,screen.availHeight,screen.colorDepth,devicePixelRatio].join(','));"
	"t('window',()=>[innerWidth,innerHeight,outerWidth,outerHeight,screenX,screenY].join(','));"
	"t('touch',()=>navigator.maxTouchPoints+' '+matchMedia('(pointer:coarse)').matches+' '+matchMedia('(hover:hover)').matches+' '+('ontouchstart' in window));"
	"t('cores',()=>navigator.hardwareConcurrency+' '+navigator.deviceMemory);"
	"t('plugins',()=>navigator.plugins.length+' '+navigator.mimeTypes.length+' '+navigator.pdfViewerEnabled);"
	"t('webgl',()=>{const g=document.createElement('canvas').getContext('webgl');if(!g)return 'none';"
	"const d=g.getExtension('WEBGL_debug_renderer_info');return (d?g.getParameter(d.UNMASKED_VENDOR_WEBGL)+' / '+g.getParameter(d.UNMASKED_RENDERER_WEBGL):'?')+' '+g.getSupportedExtensions().length});"
	"t('canvas',()=>{const c=document.createElement('canvas');c.width=64;c.height=16;const x=c.getContext('2d');"
	"x.fillStyle='#f60';x.fillRect(0,0,32,16);x.fillStyle='#069';x.font='11px sans-serif';x.fillText('gx 1.0',2,12);"
	"const d=x.getImageData(0,0,64,16).data;let h=0,n=0;for(let i=0;i<d.length;i++){h=(h*31+d[i])>>>0;n+=d[i]?1:0}return h.toString(16)+' '+n});"
	"t('audio',()=>{const a=new (self.AudioContext||self.webkitAudioContext)();const v=a.sampleRate+' '+a.baseLatency+' '+a.destination.maxChannelCount+' '+a.state;a.close();return v});"
	"t('connection',()=>navigator.connection?navigator.connection.effectiveType+' '+navigator.connection.rtt+' '+navigator.connection.downlink:'none');"
	"t('chrome',()=>typeof window.chrome+' '+Object.keys(window.chrome||{}).join('+'));"
	"t('timer',()=>{let a=performance.now(),b;do{b=performance.now()}while(b==a);return (b-a).toFixed(3)});"
	"t('visible',()=>document.visibilityState+' '+document.hasFocus());"
	"return 'gx-probe:'+location.host+': '+r.join('; ')})()";

static void probe(const char *sid)
{
	static char script[4096], params[4300];

	json_escape(script, sizeof(script), probe_script);
	snprintf(params, sizeof(params), "{\"expression\":\"%s\",\"returnByValue\":true}", script);
	send_command(sid, "Runtime.evaluate", params);
}

/*
 * The page's script once more, for the document it has now and those after
 * it: what was asked when the page was attached stops reaching its documents
 * once it goes from Chromium's own new tab page (chrome://) to a site, whose
 * frame is another; and YouTube, told it could play AV1, played it on the
 * processor. At its navigation and at its DOM, before a player is made; twice
 * in one document is nothing, the script looks for itself. From
 * shodowlo/chromium-nx.
 */
static void inject_again(const char *message)
{
	static char script[8192], params[8400];
	char sid[128];

	if (cdp_test_no_script || string_value(message, "sessionId", sid, sizeof(sid)) <= 0)
		return;
	page_source(script, sizeof(script));
	snprintf(params, sizeof(params), "{\"source\":\"%s\"}", script);
	send_command(sid, "Page.addScriptToEvaluateOnNewDocument", params);
	snprintf(params, sizeof(params), "{\"expression\":\"%s\"}", script);
	send_command(sid, "Runtime.evaluate", params);
	if (gx_diag && strstr(message, "Page.domContentEventFired"))
		probe(sid);
}

/* An experiment (-Xe): the page's uncaught exceptions, its console's errors
 * and warnings and the browser's own about it, the first 80, cut at 300
 * characters each. */
static void page_errors(const char *message)
{
	static int told;
	const char *what = strstr(message, "\"description\":\"");
	char line[301];
	size_t n = 0;

	if (told >= 80)
		return;
	if (strstr(message, "Runtime.consoleAPICalled") && !strstr(message, "\"type\":\"error\"") &&
	    !strstr(message, "\"type\":\"warning\""))
		return;
	if (strstr(message, "Log.entryAdded") && !strstr(message, "\"level\":\"error\"") &&
	    !strstr(message, "\"level\":\"warning\""))
		return;
	if (!what)
		what = strstr(message, "\"text\":\"");
	if (!what)
		what = strstr(message, "\"value\":\"");
	if (!what)
		return;
	what = strchr(what, ':') + 2;
	while (what[n] && n + 1 < sizeof(line) && !(what[n] == '"' && what[n - 1] != '\\'))
		n++;
	memcpy(line, what, n);
	line[n] = 0;
	told++;
	host_log("gx: page error (%s): %s\n",
		 strstr(message, "exceptionThrown") ? "exception" : strstr(message, "Log.entryAdded") ? "browser" : "console",
		 line);
}

/* The address of a response, without its query: host and path, cut at room
 * (YouTube's video addresses are longer than any buffer worth having). */
static void response_address(const char *message, char *out, size_t room)
{
	const char *start = strstr(message, "\"url\":\"");
	size_t n = 0;

	out[0] = 0;
	if (!start)
		return;
	start += 7;
	while (start[n] && start[n] != '"' && start[n] != '?' && n + 1 < room)
		n++;
	memcpy(out, start, n);
	out[n] = 0;
}

/* With the diagnostics: every address the pages and their workers ask for,
 * once each (host and path, without the query), the first 300: the way a
 * player goes, its checks included. */
static void requested(const char *message)
{
	static uint32_t seen[1024];
	static int told;
	const char *request = strstr(message, "\"request\":{");
	char url[120];
	uint32_t hash = 2166136261u;

	if (!request || told >= 600)
		return;
	response_address(request, url, sizeof(url));
	if (!url[0] || !strncmp(url, "data:", 5) || !strncmp(url, "blob:", 5) ||
	    !strncmp(url, "chrome:", 7) || !strncmp(url, "chrome-extension:", 17))
		return;
	for (const char *c = url; *c; c++)
		hash = (hash ^ (uint8_t)*c) * 16777619u;
	if (!hash)
		hash = 1;
	for (int i = 0; i < 1024; i++) {
		uint32_t *slot = &seen[(hash + i) % 1024];

		if (*slot == hash)
			return;
		if (!*slot) {
			*slot = hash;
			break;
		}
	}
	told++;
	host_log("gx: request: %s\n", url);
	/* What YouTube's player tells of its attestation (BotGuard), the
	 * first 800 characters of each. */
	if (strstr(url, "/youtubei/v1/att/")) {
		const char *body = strstr(message, "\"postData\":\"");

		if (body)
			host_log("gx: request: its body: %.800s\n", body + 12);
	}
}

/* With the diagnostics: what the network says to the pages, for YouTube's
 * video that stops after a minute of it: every refusal and failure, and the
 * answers of its video servers and of its checks (the player's, BotGuard's
 * attestation), the first 120 lines. */
static void network_said(const char *message)
{
	static int told, videos;
	static uint64_t first;
	const char *status = strstr(message, "\"status\":");
	char url[120], error[96] = "";
	int code = status ? atoi(status + 9) : 0, wanted;
	uint64_t now = host_now_ns();

	if (!first)
		first = now;
	if (told >= 120)
		return;
	if (strstr(message, "Network.loadingFailed")) {
		string_value(message, "errorText", error, sizeof(error));
		if (!strcmp(error, "net::ERR_ABORTED"))
			return;
		told++;
		host_log("gx: network: at %.1f s a request failed: %s\n", (now - first) / 1e9, error);
		return;
	}
	response_address(message, url, sizeof(url));
	wanted = code >= 400 ||
		 (strstr(url, "googlevideo.com") && (code != 200 || videos++ < 10 || videos % 20 == 0)) ||
		 strstr(url, "jnn-pa.googleapis.com") || strstr(url, "/youtubei/v1/player") ||
		 strstr(url, "/youtubei/v1/att/") || strstr(url, "/api/jnn/");
	if (!wanted)
		return;
	told++;
	host_log("gx: network: at %.1f s %d for %s\n", (now - first) / 1e9, code, url);
}

/* With a window: pages that appear are given the script, and what they say
 * is passed on to wl.c. */
static void handle_window_message(const char *message)
{
	static int loaded;
	char id[128];

	if (!loaded && strstr(message, "\"method\":\"Page.loadEventFired\"")) {
		loaded = 1;
		gx_first_page_loaded = 1;
		gx_mark("the first page is loaded");
		host_start_report();
	}

	if (strstr(message, "\"method\":\"Target.attachedToTarget\"")) {
		char script[8192], params[8400];
		int slot = -1;

		if (string_value(message, "sessionId", id, sizeof(id)) <= 0)
			return;
		if (!strstr(message, "\"type\":\"page\"")) {
			/* A page's worker, held at its start (below): the
			 * refusals, and it goes on. */
			if (strstr(message, "\"type\":\"worker\"") && !cdp_test_no_script) {
				static int said;

				if (said++ < 3)
					host_log("gx: a worker of a page: no VP9 or AV1 in it either\n");
				json_escape(script, sizeof(script), worker_script);
				snprintf(params, sizeof(params), "{\"expression\":\"%s\"}", script);
				send_command(id, "Runtime.evaluate", params);
			}
			/* Its requests too, with the diagnostics (requested()). */
			if (gx_diag && strstr(message, "\"type\":\"worker\""))
				send_command(id, "Network.enable", "{}");
			send_command(id, "Runtime.runIfWaitingForDebugger", "{}");
			return;
		}
		for (int i = 0; i < MAX_PAGES; i++) {
			if (!strcmp(pages[i], id))
				return;
			if (slot < 0 && !pages[i][0])
				slot = i;
		}
		if (slot < 0)
			return;
		strcpy(pages[slot], id);
		page_source(script, sizeof(script));
		send_command(id, "Page.enable", "{}");
		/* Its dedicated workers, each held at its start for
		 * worker_script; not service workers (an extension's, with a
		 * debugger on it, is kept alive by it: see cdp_thread()). */
		send_command(id, "Target.setAutoAttach", "{\"autoAttach\":true,"
			     "\"waitForDebuggerOnStart\":true,\"flatten\":true,"
			     "\"filter\":[{\"type\":\"worker\",\"exclude\":false},{\"exclude\":true}]}");
		send_command(id, "Page.setInterceptFileChooserDialog", "{\"enabled\":true}");
		/* An experiment: the page's errors, which only come with
		 * Runtime.enable (page_errors()). */
		if (cdp_test_errors) {
			send_command(id, "Runtime.enable", "{}");
			send_command(id, "Log.enable", "{}");
		}
		if (gx_diag) {
			send_command(id, "Performance.enable", "{}");
			/* For YouTube's videos that stop after a minute: what
			 * its servers answer (network_said()). */
			send_command(id, "Network.enable", "{}");
		}
		if (!cdp_test_no_script) {
			snprintf(params, sizeof(params), "{\"source\":\"%s\"}", script);
			send_command(id, "Page.addScriptToEvaluateOnNewDocument", params);
			snprintf(params, sizeof(params), "{\"expression\":\"%s\"}", script);
			send_command(id, "Runtime.evaluate", params);
		}
		/* A page that waits for its debugger goes on: one opened by
		 * another (window.open) did, though it said it did not, and
		 * with one process for all of them every page waited with it,
		 * "Debugger paused in another tab" on each (run 126; on the
		 * bench the new tab stayed at about:blank without this). */
		send_command(id, "Runtime.runIfWaitingForDebugger", "{}");
		/* The first page has the keyboard from the start, not the
		 * address above it. */
		if (!__atomic_fetch_add(&page_count, 1, __ATOMIC_SEQ_CST))
			send_command(id, "Page.bringToFront", "{}");
	} else if (strstr(message, "\"method\":\"Target.detachedFromTarget\"")) {
		if (string_value(message, "sessionId", id, sizeof(id)) <= 0)
			return;
		for (int i = 0; i < MAX_PAGES; i++)
			if (!strcmp(pages[i], id))
				pages[i][0] = 0;
	} else if ((strstr(message, "\"method\":\"Page.frameNavigated\"") && !strstr(message, "\"parentId\"")) ||
		   strstr(message, "\"method\":\"Page.domContentEventFired\"")) {
		inject_again(message);
	} else if (cdp_test_errors && (strstr(message, "\"method\":\"Runtime.exceptionThrown\"") ||
				       strstr(message, "\"method\":\"Runtime.consoleAPICalled\"") ||
				       strstr(message, "\"method\":\"Log.entryAdded\""))) {
		page_errors(message);
	} else if (gx_diag && strstr(message, "\"method\":\"Page.loadEventFired\"")) {
		/* And at the load: a first document may have had its DOM
		 * before the page was attached. */
		if (string_value(message, "sessionId", id, sizeof(id)) > 0)
			probe(id);
	} else if (gx_diag && strstr(message, "\"value\":\"gx-probe:")) {
		const char *at = strstr(message, "gx-probe:") + 9, *end = strchr(at, '"');

		int left = end ? (int)(end - at) : 400;

		/* In pieces: a line of the log holds 512 characters. */
		for (int i = 0; left > 0 && i < 4; i++, at += 400, left -= 400)
			host_log("gx: probe%s %.*s\n", i ? " (on):" : ":", left < 400 ? left : 400, at);
	} else if (gx_diag && strstr(message, "\"method\":\"Network.requestWillBeSent\"")) {
		requested(message);
	} else if (gx_diag && (strstr(message, "\"method\":\"Network.responseReceived\"") ||
				strstr(message, "\"method\":\"Network.loadingFailed\""))) {
		network_said(message);
	} else if (strstr(message, "\"method\":\"Page.fileChooserOpened\"")) {
		const char *node = strstr(message, "\"backendNodeId\":");

		if (node && string_value(message, "sessionId", chooser_session, sizeof(chooser_session)) > 0) {
			chooser_node = atoi(node + 16);
			__atomic_store_n(&chooser_wanted, 1, __ATOMIC_SEQ_CST);
		}
	} else if (strstr(message, "\"value\":\"gx-tap-text:")) {
		__atomic_store_n(&wanted, CDP_KEYBOARD, __ATOMIC_SEQ_CST);
	} else if (ask_deadline && strstr(message, "\"value\":\"gx-text:")) {
		/* Only while the question is open: an answer that comes after
		 * we stopped waiting has been acted on already. */
		ask_answered("text: the keyboard");
		ask_deadline = 0;
		__atomic_store_n(&wanted, CDP_KEYBOARD, __ATOMIC_SEQ_CST);
	} else if (ask_deadline && strstr(message, "\"value\":\"gx-click:")) {
		int x, y;

		ask_answered("a click");
		ask_deadline = 0;
		if (sscanf(strstr(message, "\"value\":\"gx-click:") + 18, "%d,%d", &x, &y) == 2) {
			wanted_x = x;
			wanted_y = y;
			__atomic_store_n(&wanted, CDP_CLICK, __ATOMIC_SEQ_CST);
		} else {
			__atomic_store_n(&wanted, CDP_ENTER, __ATOMIC_SEQ_CST);
		}
	} else if (ask_deadline && strstr(message, "\"value\":\"gx-other\"")) {
		ask_answered("Enter");
		ask_deadline = 0;
		__atomic_store_n(&wanted, CDP_ENTER, __ATOMIC_SEQ_CST);
	}
}

static void handle_metrics(const char *message);   /* below, with ask_metrics() */

static void handle_message(char *message, size_t len)
{
	static char frame_session[32];
	char *data;

	{
		static int errors;

		if (strstr(message, "\"error\":{") && errors++ < 4)
			host_log("gx: cdp: %.*s\n", len < 300 ? (int)len : 300, message);
		if (pressure_id && pressure_sent <= 2) {
			/* The first answers to the pressure notification: that
			 * the browser takes it (the method is of its own session). */
			char id[24];

			snprintf(id, sizeof(id), "{\"id\":%d,", pressure_id);
			if (!strncmp(message, id, strlen(id)))
				host_log("gx: cdp: the pressure notification was answered: %.*s\n",
					 len < 120 ? (int)len : 120, message);
		}
	}
	if (window) {
		handle_metrics(message);
		handle_window_message(message);
		return;
	}
	if (!session[0]) {
		/* The answer to Target.getTargets, or to Target.attachToTarget. */
		char target[128];
		const char *page = strstr(message, "\"type\":\"page\"");

		if (string_value(message, "sessionId", session, sizeof(session)) > 0) {
			command("Page.enable", NULL);
			command("Page.startScreencast",
				"{\"format\":\"jpeg\",\"quality\":70,\"maxWidth\":1280,\"maxHeight\":720}");
		} else if (page) {
			/* The identifier comes first in each description. */
			const char *start = page;

			while (start > message && strncmp(start, "\"targetId\":\"", 12))
				start--;
			if (string_value(start, "targetId", target, sizeof(target)) > 0)
				command("Target.attachToTarget", "{\"targetId\":\"%s\",\"flatten\":true}",
					target);
		}
		return;
	}
	if (!strstr(message, "\"method\":\"Page.screencastFrame\""))
		return;
	/* The picture, and the number to acknowledge it with (the "sessionId"
	 * inside the parameters, a number, unlike the page's which is text). */
	data = strstr(message, "\"data\":\"");
	if (data) {
		const char *number = strstr(message, "\"sessionId\":");
		char *end;

		while (number && number[12] == '"')
			number = strstr(number + 12, "\"sessionId\":");
		data += 8;
		end = strchr(data, '"');
		if (number)
			snprintf(frame_session, sizeof(frame_session), "%d", atoi(number + 12));
		if (end) {
			uint64_t complete = host_now_ns();
			size_t bytes;

			/* Acknowledged before it is shown: Chromium then draws the
			 * next picture while this one is decoded and displayed,
			 * instead of after. */
			command("Page.screencastFrameAck", "{\"sessionId\":%s}", frame_session);
			bytes = base64_decode(data, end - data);
			host_frame((const uint8_t *)data, bytes);
			stats_frame(bytes, complete, host_now_ns());
		}
	}
}

static void handle_input(const struct cdp_input *in)
{
	char text[768];

	switch (in->type) {
	case CDP_TOUCH_DOWN:
	case CDP_TOUCH_MOVE:
		command("Input.dispatchTouchEvent", "{\"type\":\"%s\",\"touchPoints\":[{\"x\":%d,\"y\":%d}]}",
			in->type == CDP_TOUCH_DOWN ? "touchStart" : "touchMove", in->x, in->y);
		break;
	case CDP_TOUCH_UP:
		command("Input.dispatchTouchEvent", "{\"type\":\"touchEnd\",\"touchPoints\":[]}");
		break;
	case CDP_SCROLL:
		command("Input.dispatchMouseEvent",
			"{\"type\":\"mouseWheel\",\"x\":640,\"y\":360,\"deltaX\":%d,\"deltaY\":%d}",
			in->x, in->y);
		break;
	case CDP_BACK:
		command("Runtime.evaluate", "{\"expression\":\"history.back()\"}");
		break;
	case CDP_RELOAD:
		command("Page.reload", NULL);
		break;
	case CDP_NAVIGATE:
		json_escape(text, sizeof(text), in->text);
		command("Page.navigate", "{\"url\":\"%s\"}", text);
		break;
	case CDP_TEXT:
		json_escape(text, sizeof(text), in->text);
		command("Input.insertText", "{\"text\":\"%s\"}", text);
		break;
	case CDP_ENTER:
		command("Input.dispatchKeyEvent",
			"{\"type\":\"keyDown\",\"key\":\"Enter\",\"code\":\"Enter\","
			"\"windowsVirtualKeyCode\":13,\"text\":\"\\r\"}");
		command("Input.dispatchKeyEvent",
			"{\"type\":\"keyUp\",\"key\":\"Enter\",\"code\":\"Enter\",\"windowsVirtualKeyCode\":13}");
		break;
	case CDP_BACKSPACE:
		command("Input.dispatchKeyEvent",
			"{\"type\":\"keyDown\",\"key\":\"Backspace\",\"code\":\"Backspace\","
			"\"windowsVirtualKeyCode\":8}");
		command("Input.dispatchKeyEvent",
			"{\"type\":\"keyUp\",\"key\":\"Backspace\",\"code\":\"Backspace\","
			"\"windowsVirtualKeyCode\":8}");
		break;
	case CDP_QUIT:
		session[0] = 0;   /* a command of the browser, not of the page */
		command("Browser.close", NULL);
		break;
	}
}

/* Once a second: if the host is short of memory, Chromium is told so
 * (Memory.simulatePressureNotification, to the browser: every process of it,
 * which here is the one), and not again for 15 s, the time to see the memory
 * come back through madvise() and munmap(). Said in the log each time. */
/*
 * Every 30 s, what each page holds by Chromium's own count: its JavaScript
 * heap, its DOM, and how much video its media elements keep ahead (MSE
 * buffers bytes in proportion), to know where the guest's memory goes.
 */
#define METRICS_EVERY 30000000000ULL
static int metrics_first_id, metrics_last_id;
static const char buffered_script[] =
	"(()=>{let s=0,n=0,p=0,t='';for(const v of document.querySelectorAll('video')){n++;p+=!v.paused;"
	"if(!t&&v.currentTime)t=' (played to '+v.currentTime.toFixed(0)+' s, ready '+v.readyState+')';"
	"for(let i=0;i<v.buffered.length;i++)s+=v.buffered.end(i)-v.buffered.start(i)}"
	"const m=performance.memory;"
	"return 'gx-buf:'+n+':'+s.toFixed(0)+':'+(m?m.jsHeapSizeLimit>>20:0)+':'+p+':'+innerWidth+':'+devicePixelRatio"
	"+':'+(window.__gxNP?__gxNP():'-')+':'+location.host+location.pathname.slice(0,24)+t})()";

static void ask_metrics(void)
{
	static uint64_t asked;
	uint64_t now = host_now_ns();
	char params[1200], script[1024];

	if (!gx_diag || !window || !page_count || now - asked < METRICS_EVERY)
		return;   /* DevTools asks take the page's thread too: diagnostics only */
	asked = now;
	json_escape(script, sizeof(script), buffered_script);
	snprintf(params, sizeof(params), "{\"expression\":\"%s\"}", script);
	metrics_first_id = next_id;
	page_command("Performance.getMetrics", "{}");
	page_command("Runtime.evaluate", params);
	metrics_last_id = next_id - 1;
}

/* The number after "name":"<name>","value": in a Performance.getMetrics answer. */
static double metric(const char *message, const char *name)
{
	char pattern[64];
	const char *at;

	snprintf(pattern, sizeof(pattern), "\"name\":\"%s\",\"value\":", name);
	at = strstr(message, pattern);
	return at ? strtod(at + strlen(pattern), NULL) : -1;
}

static void handle_metrics(const char *message)
{
	int id;
	const char *at;

	if (!metrics_first_id || sscanf(message, "{\"id\":%d,", &id) != 1 ||
	    id < metrics_first_id || id > metrics_last_id)
		return;
	if (strstr(message, "\"metrics\":[")) {
		host_log("gx: page: JS heap %.0f MB used of %.0f, %.0f nodes, %.0f documents, %.0f frames, "
			 "%.0f layout objects, %.0f listeners\n",
			 metric(message, "JSHeapUsedSize") / 1048576, metric(message, "JSHeapTotalSize") / 1048576,
			 metric(message, "Nodes"), metric(message, "Documents"), metric(message, "Frames"),
			 metric(message, "LayoutObjects"), metric(message, "JSEventListeners"));
	} else if ((at = strstr(message, "gx-buf:"))) {
		int videos = 0, seconds = 0, limit = 0, playing = 0, width = 0;
		double ratio = 0;
		char previews[24] = "-", page[64] = "";

		sscanf(at, "gx-buf:%d:%d:%d:%d:%d:%lf:%23[^:]:%63[^\"]", &videos, &seconds, &limit, &playing, &width,
		       &ratio, previews, page);
		/* The page as wide as it thinks it is, at so many pixels to its
		 * own (a zoom shows here: 1.50 at 150%), and with -P what was
		 * kept from playing: play() refused / videos paused. */
		host_log("gx: page: %s, %d wide at %.2f; %d video elements, %d playing, %d s of media buffered; "
			 "previews stopped %s\n", page, width, ratio, videos, playing, seconds, previews);
		{
			static int said_limit;

			/* V8's limit for the JS heap: it follows the RAM Chromium
			 * is told the machine has (sysinfo, gsys.c). */
			if (limit && limit != said_limit)
				host_log("gx: page: the JS heap may grow to %d MB\n", limit);
			said_limit = limit;
		}
	}
}

static void check_memory(void)
{
	static uint64_t checked, told;
	uint64_t now = host_now_ns();
	unsigned pool_mb = 0, heap_mb = 0;

	if (now - checked < 1000000000ULL)
		return;
	checked = now;
	if (!host_memory_low(&pool_mb, &heap_mb) || now - told < 15000000000ULL)
		return;
	told = now;
	pressure_sent++;
	pressure_id = next_id;
	/* Moderate first, critical only when nearly out: runs 87 and 88 ran
	 * out of shared memory within seconds of a critical one (16 pieces of
	 * 16 MB to 31 while Netflix played, the kernel's files 448 MB), as if
	 * what was shed were made again at once. */
	{
		int critical = pool_mb < 64 || heap_mb < 32;

		send_command("", "Memory.simulatePressureNotification",
			     critical ? "{\"level\":\"critical\"}" : "{\"level\":\"moderate\"}");
		host_log("gx: memory low (%u MB of the pool, %u MB of the heap in one piece): Chromium is told to shed "
			 "what it can, %s (%u times so far)\n", pool_mb, heap_mb, critical ? "critical" : "moderate",
			 pressure_sent);
	}
}

static void cdp_thread(void *arg)
{
	host_thread_call_me("cdp");
	char *message = malloc(MESSAGE_MAX);
	size_t len = 0;
	int waited = 0;

	if (!message)
		return;
	for (;;) {
		struct lkl_pollfd pfd = { .fd = HOST_READ_FD, .events = LKL_POLLIN };
		struct cdp_input in;

		/* Short waits: what the user does is looked at in between. */
		if (lkl_sys_poll(&pfd, 1, 10) > 0) {
			long n = lkl_sys_read(HOST_READ_FD, message + len, MESSAGE_MAX - 1 - len);

			if (n <= 0)
				break;   /* Chromium is gone */
			if (!len)
				stats.first_byte = host_now_ns();
			len += n;
			for (;;) {
				char *end = memchr(message, 0, len);
				size_t used;

				if (!end)
					break;
				used = end - message + 1;
				handle_message(message, used - 1);
				memmove(message, message + used, len - used);
				len -= used;
				if (len)
					stats.first_byte = host_now_ns();
			}
			if (len == MESSAGE_MAX - 1)
				len = 0;   /* not a message we can do anything with */
		}
		check_memory();
		ask_metrics();
		if (window)
			reopen_check();
		if (window) {
			/* The page that is on the screen is the one that acts:
			 * the others are told the same and know they are not it. */
			static const char seen[] = "document.visibilityState=='visible'";
			char params[512];
			int frames;

			/* Pages are handed to us as they appear, once the browser
			 * has heard that we want them. */
			if (!page_count && !cdp_test_no_attach && waited++ % 50 == 0) {
				send_command("", "Target.setAutoAttach", "{\"autoAttach\":true,"
					     "\"waitForDebuggerOnStart\":false,\"flatten\":true,"
					     /* Pages only: an extension's service worker with
					      * a debugger on it is kept alive by it, and the
					      * browser's extensions crashed at closing on that
					      * (a freed record in extensions' ProcessManager). */
					     "\"filter\":[{\"type\":\"page\",\"exclude\":false},{\"exclude\":true}]}");
				/* Every download goes straight to the card's downloads
				 * folder (gfuse.c): "Save link as" and "Save image as"
				 * ask where with a dialog Chromium has none of here,
				 * whatever the policy says, and nothing happened. From
				 * shodowlo/chromium-nx. */
				send_command("", "Browser.setDownloadBehavior", "{\"behavior\":\"allow\","
					     "\"downloadPath\":\"/root/Downloads\"}");
			}
			switch (__atomic_exchange_n(&page_action, CDP_NONE, __ATOMIC_SEQ_CST)) {
			case CDP_BACK:
				snprintf(params, sizeof(params), "{\"expression\":\"if(%s)history.back()\"}", seen);
				page_command("Runtime.evaluate", params);
				break;
			case CDP_RELOAD:
				snprintf(params, sizeof(params), "{\"expression\":\"if(%s)location.reload()\"}", seen);
				page_command("Runtime.evaluate", params);
				break;
			case CDP_HOME:
				snprintf(params, sizeof(params),
					 "{\"expression\":\"if(%s)location.assign(location.origin+'/')\"}", seen);
				page_command("Runtime.evaluate", params);
				break;
			case CDP_NAVIGATE:
				snprintf(params, sizeof(params), "{\"expression\":\"if(%s)window.focus()\"}", seen);
				page_command("Runtime.evaluate", params);
				page_command("Page.bringToFront", "{}");
				break;
			}
			if (__atomic_exchange_n(&chosen_ready, 0, __ATOMIC_SEQ_CST) && chooser_session[0]) {
				char file[1200], text[1400];

				json_escape(file, sizeof(file), chosen);
				snprintf(text, sizeof(text), "{\"files\":[\"%s\"],\"backendNodeId\":%d}", file,
					 chooser_node);
				send_command(chooser_session, "DOM.setFileInputFiles", text);
			}
			if ((frames = __atomic_exchange_n(&pointer_action, 0, __ATOMIC_SEQ_CST))) {
				/* Pictures while the mouse's pointer moves (wl.c), which
				 * gx draws over each: a pixel in a corner whose opacity
				 * changes all the time, in what is in full screen if
				 * anything is. A faint grey one: an almost transparent
				 * one may not be drawn at all (run 151 lagged with it). */
				char expression[1024];

				snprintf(expression, sizeof(expression),
					 "{\"expression\":\"if(%s){var e=window.__gxF;if(%d){if(!e){e=window.__gxF=document.createElement('div');"
					 "e.style.cssText='position:fixed;right:0;bottom:0;width:1px;height:1px;background:#000;"
					 "pointer-events:none;z-index:2147483647';e.animate([{opacity:.2},{opacity:.21}],"
					 "{duration:500,iterations:Infinity})}(document.fullscreenElement||document.body||"
					 "document.documentElement).appendChild(e)}else if(e){e.remove();window.__gxF=null}}\"}",
					 seen, frames == 1);
				page_command("Runtime.evaluate", expression);
			}
			if (__atomic_exchange_n(&ask, 0, __ATOMIC_SEQ_CST)) {
				/* A page that does not have the keys says nothing we
				 * act on: they are the window's then (its address),
				 * and no answer in half a second is Enter. */
				snprintf(params, sizeof(params), "{\"expression\":\"(%s&&document.hasFocus())?"
					 "(window.__gxText&&__gxText()?'gx-text:':"
					 "(window.__gxPlace&&__gxPlace()?'gx-click:'+__gxPlace():'gx-other')):'gx-away'\","
					 "\"returnByValue\":true}", seen);
				page_command("Runtime.evaluate", params);
				ask_deadline = host_now_ns() + ASK_WAIT_NS;
			}
			/* After a touch: was it on text? The page notes it when
			 * the click comes, a moment after the finger is lifted. */
			if (__atomic_load_n(&tap_check, __ATOMIC_SEQ_CST) &&
			    host_now_ns() > __atomic_load_n(&tap_check, __ATOMIC_SEQ_CST)) {
				__atomic_store_n(&tap_check, 0, __ATOMIC_SEQ_CST);
				snprintf(params, sizeof(params), "{\"expression\":\"(function(){var t=window.__gxTap;"
					 "window.__gxTap=0;return %s&&t&&Date.now()-t<3000?'gx-tap-text:':'gx-tap-none'})()\","
					 "\"returnByValue\":true}", seen);
				page_command("Runtime.evaluate", params);
			}
			if (ask_deadline && host_now_ns() > ask_deadline) {
				ask_answered("no answer: Enter");
				ask_deadline = 0;
				__atomic_store_n(&wanted, CDP_ENTER, __ATOMIC_SEQ_CST);
			}
			continue;
		}
		if (!session[0]) {
			/* Until the page exists, keep asking where it is. */
			if (waited++ % 50 == 0)
				command("Target.getTargets", NULL);
			continue;
		}
		while (host_input(&in)) {
			handle_input(&in);
			stats.inputs++;
		}
		stats_tick(host_now_ns());
	}
	free(message);
}

int cdp_activate(void)
{
	if (!window || !page_count)
		return 0;
	__atomic_store_n(&ask, 1, __ATOMIC_SEQ_CST);
	return 1;
}

void cdp_touched(void)
{
	if (window && page_count)
		__atomic_store_n(&tap_check, host_now_ns() + 400000000ULL, __ATOMIC_SEQ_CST);
}

int cdp_page(int what)
{
	if (!window || !page_count)
		return 0;
	__atomic_store_n(&page_action, what, __ATOMIC_SEQ_CST);
	return 1;
}

static void pictures_wanted(void)
{
	__atomic_store_n(&pointer_action,
			 __atomic_load_n(&pointer_wants, __ATOMIC_SEQ_CST) ||
			 __atomic_load_n(&overlay_wants, __ATOMIC_SEQ_CST) ? 1 : 2, __ATOMIC_SEQ_CST);
}

int cdp_pointer(int frames)
{
	if (!window || !page_count)
		return 0;
	__atomic_store_n(&pointer_wants, !!frames, __ATOMIC_SEQ_CST);
	pictures_wanted();
	return 1;
}

void cdp_repaint(int on)
{
	if (!window || __atomic_load_n(&overlay_wants, __ATOMIC_SEQ_CST) == !!on)
		return;
	__atomic_store_n(&overlay_wants, !!on, __ATOMIC_SEQ_CST);
	pictures_wanted();
}

int cdp_file_wanted(void)
{
	return __atomic_exchange_n(&chooser_wanted, 0, __ATOMIC_SEQ_CST);
}

void cdp_file_chosen(const char *guest_path)
{
	snprintf(chosen, sizeof(chosen), "%s", guest_path);
	__atomic_store_n(&chosen_ready, 1, __ATOMIC_SEQ_CST);
}

int cdp_wanted(int *x, int *y)
{
	int what = __atomic_exchange_n(&wanted, CDP_NONE, __ATOMIC_SEQ_CST);

	*x = wanted_x;
	*y = wanted_y;
	return what;
}

int cdp_start(int with_window)
{
	int to_guest[2], from_guest[2];
	long args[6] = { 0 };

	window = with_window;
	if (lkl_sys_pipe(to_guest) || lkl_sys_pipe(from_guest))
		return -1;
	/* Chromium reads commands on 3 and writes on 4; our ends go far away
	 * and the numbers the pipes were born with are given back. */
	static const int moves[4][2] = { { 0, 3 }, { 3, 4 }, { 1, HOST_WRITE_FD }, { 2, HOST_READ_FD } };
	int fds[4] = { to_guest[0], to_guest[1], from_guest[0], from_guest[1] };
	int moved[4];

	/* First out of the way, so that no move lands on a descriptor that is
	 * still to be moved. */
	for (int i = 0; i < 4; i++) {
		args[0] = fds[i];
		args[1] = 260 + i;
		args[2] = 0;
		if (lkl_syscall(__lkl__NR_dup3, args) < 0)
			return -1;
		lkl_sys_close(fds[i]);
		moved[i] = 260 + i;
	}
	for (int i = 0; i < 4; i++) {
		args[0] = moved[moves[i][0]];
		args[1] = moves[i][1];
		args[2] = 0;
		if (lkl_syscall(__lkl__NR_dup3, args) < 0)
			return -1;
	}
	for (int i = 0; i < 4; i++)
		lkl_sys_close(moved[i]);
	return host_thread_start(cdp_thread, NULL);
}
