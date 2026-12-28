/*
 * libhakios-sb13.dylib: minimal IconServices, wallpaper, scene-handle, and
 * MobileInstallation compatibility shims for plain-arm64 iOS 13.7 on karatep
 * (MSM8937).
 *
 * Under cigl_stub=1, CoreImage GL contexts return nil. IconServices drops icon
 * layers whenever -[ISCompositor canUseCoreImage] is YES because
 * createCGImage:fromRect: yields NULL; forcing NO selects the CoreGraphics
 * drawLayer:resourceProvider:inContext: fallback directly.
 *
 * Wallpapers~iphone.plist maps iPhone10,6 to Live wallpaper 1010, and
 * SBFWallpaperConfigurationManager returns type:4 with blackColor when no
 * image is present. Intercepting wallpaperConfigurationForVariant:... logs the
 * original type and supplies a slate-blue type:4 configuration instead.
 *
 * Swiping into Today/Spotlight triggers repeated Spotlight launch failures
 * (pid -1), which hits an assertion in
 * -[SBSceneManager _fetchOrCreateApplicationSceneHandleForApplication:withIdentity:orScene:]
 * when application is nil. Returning nil prevents the respring crash.
 *
 * MIGlobalConfiguration -_bundleIDMapForBundlesInDirectory:... enumerates
 * systemAppsDirectory (/Applications) with ignoreSymlinks:YES. On karatep,
 * /Applications is a symlink to /private/preboot/Cryptexes/OS/Applications, so
 * returning the real directory path lets MobileInstallation discover system
 * apps.
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef id (*fallback_fn)(id, SEL, long);
typedef id (*wall_cfg_fn)(id, SEL, long, unsigned long, long);
typedef id (*scene_handle_fn)(id, SEL, id, id, id);
typedef BOOL (*replace_item_fn)(id, SEL, id, id, id, unsigned long, id *, id *);
typedef id (*alloc_fn)(Class, SEL);
typedef id (*init_wall_fn)(id, SEL, long, long);
typedef id (*autorelease_fn)(id, SEL);
typedef id (*color_rgba_fn)(Class, SEL, double, double, double, double);
typedef void (*set_color_fn)(id, SEL, id);
typedef long (*get_long_fn)(id, SEL);
typedef unsigned long (*get_ulong_fn)(id, SEL);
typedef id (*get_id_fn)(id, SEL);
typedef id (*get_id_for_key_fn)(id, SEL, id);
typedef const char *(*get_cstr_fn)(id, SEL);
typedef id (*cls_get_id_fn)(Class, SEL);
typedef id (*str_utf8_fn)(Class, SEL, const char *);
typedef id (*file_url_fn)(Class, SEL, id, BOOL);
typedef BOOL (*responds_fn)(id, SEL, SEL);

#define MAX_CS_EVENTS 8

struct cs_replace_rec {
	int seq;
	int orig_ok;
	int fallback_tried;
	int fallback_rc;
	int fallback_errno;
	int ret_ok;
	long err_code;
	char err_domain[64];
	char under_desc[192];
	char orig_path[320];
	char new_path[320];
};

static const char *proc_name = "?";
static bool want_sb;
static bool want_icons;
static bool want_mi;
static bool want_lsd;
static int icons_done;
static int mi_done;
static int wall_done;
static int wall_cfg_done;
static int scene_done;
static int replace_done;
static int icons_hits;
static int mi_hits;
static int wall_fb_called;
static int wall_cfg_logged_mask;
static int wall_orig_type[2] = { -1, -1 };
static int wall_orig_img[2] = { -1, -1 };
static int wall_orig_vid[2] = { -1, -1 };
static int wall_replaced[2];
static int scene_nil_hits;
static fallback_fn orig_fallback;
static wall_cfg_fn orig_wall_cfg;
static scene_handle_fn orig_scene_handle;
static get_id_fn orig_sys_apps_dir;
static replace_item_fn orig_replace_item;
static pthread_mutex_t cs_lock = PTHREAD_MUTEX_INITIALIZER;
static int cs_event_count;
static int cs_event_total;
static struct cs_replace_rec cs_events[MAX_CS_EVENTS];
static char cs_saved_path[320];

static int
say_out(void)
{
	static int fd = -1;

	if (fd < 0) {
		struct stat err, null_st;

		fd = 2;
		if (fstat(2, &err) == 0 && stat("/dev/null", &null_st) == 0 &&
		    S_ISCHR(err.st_mode) && err.st_rdev == null_st.st_rdev) {
			int console = open("/dev/console", O_WRONLY | O_NOCTTY);

			if (console >= 0) {
				fd = console;
			}
		}
	}
	return fd;
}

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(say_out(), line, (size_t)n);
}

static bool
has_csstore(const char *s)
{
	static const char pat[] = "csstore";

	if (s == NULL) {
		return false;
	}
	for (size_t i = 0; s[i] != '\0'; i++) {
		size_t j = 0;

		while (pat[j] != '\0') {
			char c = s[i + j];

			if (c >= 'A' && c <= 'Z') {
				c = (char)(c - 'A' + 'a');
			}
			if (c != pat[j]) {
				break;
			}
			j++;
		}
		if (pat[j] == '\0') {
			return true;
		}
	}
	return false;
}

static const char *
ns_cstr(id obj)
{
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL desc_sel = sel_registerName("description");
	SEL utf8_sel = sel_registerName("UTF8String");
	id str = obj;

	if (obj == nil) {
		return "(nil)";
	}
	if (!((responds_fn)objc_msgSend)(str, resp_sel, utf8_sel)) {
		if (!((responds_fn)objc_msgSend)(obj, resp_sel, desc_sel)) {
			return "(obj)";
		}
		str = ((get_id_fn)objc_msgSend)(obj, desc_sel);
		if (str == nil || !((responds_fn)objc_msgSend)(str, resp_sel, utf8_sel)) {
			return "(obj)";
		}
	}
	const char *s = ((get_cstr_fn)objc_msgSend)(str, utf8_sel);

	return s != NULL ? s : "(null)";
}

static const char *
url_to_cpath(id url)
{
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL path_sel = sel_registerName("path");
	SEL utf8_sel = sel_registerName("UTF8String");

	if (url == nil || !((responds_fn)objc_msgSend)(url, resp_sel, path_sel)) {
		return NULL;
	}
	id path = ((get_id_fn)objc_msgSend)(url, path_sel);

	if (path == nil || !((responds_fn)objc_msgSend)(path, resp_sel, utf8_sel)) {
		return NULL;
	}
	return ((get_cstr_fn)objc_msgSend)(path, utf8_sel);
}

static void
log_nserror_chain(const char *tag, int seq, id err, struct cs_replace_rec *rec)
{
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL dom_sel = sel_registerName("domain");
	SEL code_sel = sel_registerName("code");
	SEL ui_sel = sel_registerName("userInfo");
	SEL desc_sel = sel_registerName("localizedDescription");
	SEL obj_sel = sel_registerName("objectForKey:");
	SEL str_sel = sel_registerName("stringWithUTF8String:");
	Class str_cls = objc_getClass("NSString");
	id under_key = nil;
	int depth = 0;

	if (str_cls != Nil && class_getClassMethod(str_cls, str_sel) != NULL) {
		under_key = ((str_utf8_fn)objc_msgSend)(str_cls, str_sel, "NSUnderlyingError");
	}
	if (err == nil) {
		say("hakios: sb13: [%s] %s #%d err=(nil)\n", proc_name, tag, seq);
		return;
	}
	while (err != nil && depth < 4) {
		const char *dom = "?";
		const char *ldesc = "?";
		const char *ui = "(nil)";
		long code = 0;
		id next_err = nil;

		if (((responds_fn)objc_msgSend)(err, resp_sel, dom_sel)) {
			dom = ns_cstr(((get_id_fn)objc_msgSend)(err, dom_sel));
		}
		if (((responds_fn)objc_msgSend)(err, resp_sel, code_sel)) {
			code = ((get_long_fn)objc_msgSend)(err, code_sel);
		}
		if (((responds_fn)objc_msgSend)(err, resp_sel, desc_sel)) {
			ldesc = ns_cstr(((get_id_fn)objc_msgSend)(err, desc_sel));
		}
		if (((responds_fn)objc_msgSend)(err, resp_sel, ui_sel)) {
			id dict = ((get_id_fn)objc_msgSend)(err, ui_sel);

			if (dict != nil) {
				ui = ns_cstr(dict);
				if (under_key != nil &&
				    ((responds_fn)objc_msgSend)(dict, resp_sel, obj_sel)) {
					next_err = ((get_id_for_key_fn)objc_msgSend)(
					    dict, obj_sel, under_key);
				}
			}
		}
		if (depth == 0 && rec != NULL) {
			rec->err_code = code;
			snprintf(rec->err_domain, sizeof(rec->err_domain), "%s", dom);
		} else if (depth == 1 && rec != NULL) {
			snprintf(rec->under_desc, sizeof(rec->under_desc),
			    "%s:%ld %s", dom, code, ldesc);
		}
		say("hakios: sb13: [%s] %s #%d err[d=%d] domain=%s code=%ld desc=[%s]\n",
		    proc_name, tag, seq, depth, dom, code, ldesc);
		say("hakios: sb13: [%s] %s #%d err[d=%d] userInfo=[%s]\n",
		    proc_name, tag, seq, depth, ui);
		err = next_err;
		depth++;
	}
}

static bool
scan_fd_for_bytes(int fd, const char *needle)
{
	char buf[4096];
	size_t nlen = strlen(needle);
	size_t carry = 0;

	if (nlen == 0 || nlen >= sizeof(buf) / 2) {
		return false;
	}
	if (lseek(fd, 0, SEEK_SET) < 0) {
		return false;
	}
	for (;;) {
		ssize_t got = read(fd, buf + carry, sizeof(buf) - carry);

		if (got <= 0) {
			break;
		}
		size_t total = carry + (size_t)got;

		if (total >= nlen) {
			for (size_t i = 0; i + nlen <= total; i++) {
				if (buf[i] == needle[0] &&
				    memcmp(buf + i, needle, nlen) == 0) {
					return true;
				}
			}
		}
		if (total >= nlen - 1) {
			carry = nlen - 1;
			memmove(buf, buf + total - carry, carry);
		} else {
			carry = total;
		}
	}
	return false;
}

static void
log_lsd_csstore_report(void)
{
	char path[320];
	int count;
	int total;
	struct cs_replace_rec recs[MAX_CS_EVENTS];

	pthread_mutex_lock(&cs_lock);
	snprintf(path, sizeof(path), "%s", cs_saved_path);
	count = cs_event_count;
	total = cs_event_total;
	memcpy(recs, cs_events, (size_t)count * sizeof(recs[0]));
	pthread_mutex_unlock(&cs_lock);

	say("hakios: sb13: [lsd t=150s] csstore replace_total=%d recorded=%d\n",
	    total, count);
	for (int i = 0; i < count; i++) {
		const struct cs_replace_rec *r = &recs[i];

		say("hakios: sb13: [lsd t=150s] rep#%d orig_ok=%d dom=%s code=%ld "
		    "under=[%s] fb_tried=%d fb_rc=%d fb_errno=%d ret_ok=%d\n",
		    r->seq, r->orig_ok, r->err_domain, r->err_code, r->under_desc,
		    r->fallback_tried, r->fallback_rc, r->fallback_errno, r->ret_ok);
	}
	if (path[0] == '\0') {
		say("hakios: sb13: [lsd t=150s] csstore path=(none)\n");
		return;
	}
	int fd = open(path, O_RDONLY);

	if (fd < 0) {
		say("hakios: sb13: [lsd t=150s] csstore open failed errno=%d path=[%s]\n",
		    errno, path);
		return;
	}
	struct stat st;
	long long fsize = (fstat(fd, &st) == 0) ? (long long)st.st_size : -1;
	bool has_safari = scan_fd_for_bytes(fd, "com.apple.mobilesafari");
	bool has_prefs = scan_fd_for_bytes(fd, "com.apple.Preferences");
	bool has_cam = scan_fd_for_bytes(fd, "com.apple.camera");

	close(fd);
	say("hakios: sb13: [lsd t=150s] csstore size=%lld safari=%s prefs=%s camera=%s path=[%s]\n",
	    fsize,
	    has_safari ? "YES" : "NO",
	    has_prefs ? "YES" : "NO",
	    has_cam ? "YES" : "NO",
	    path);
}

static BOOL
hk_replace_item(id self, SEL _cmd, id orig_url, id new_url, id backup_name,
    unsigned long opts, id *out_url, id *err_out)
{
	replace_item_fn orig = __atomic_load_n(&orig_replace_item, __ATOMIC_ACQUIRE);
	const char *orig_path = url_to_cpath(orig_url);
	const char *new_path = url_to_cpath(new_url);

	if (!has_csstore(orig_path) && !has_csstore(new_path)) {
		return orig != NULL ?
		    orig(self, _cmd, orig_url, new_url, backup_name, opts, out_url, err_out) : NO;
	}

	id local_err = nil;
	id local_out = nil;
	BOOL ok = orig != NULL ?
	    orig(self, _cmd, orig_url, new_url, backup_name, opts,
		out_url != NULL ? &local_out : NULL, &local_err) : NO;
	struct cs_replace_rec rec;
	int seq;

	memset(&rec, 0, sizeof(rec));
	snprintf(rec.err_domain, sizeof(rec.err_domain), "%s", "(none)");
	snprintf(rec.under_desc, sizeof(rec.under_desc), "%s", "(none)");
	snprintf(rec.orig_path, sizeof(rec.orig_path), "%s", orig_path != NULL ? orig_path : "");
	snprintf(rec.new_path, sizeof(rec.new_path), "%s", new_path != NULL ? new_path : "");
	rec.orig_ok = ok ? 1 : 0;
	rec.ret_ok = ok ? 1 : 0;

	pthread_mutex_lock(&cs_lock);
	seq = ++cs_event_total;
	if (orig_path != NULL && orig_path[0] != '\0') {
		snprintf(cs_saved_path, sizeof(cs_saved_path), "%s", orig_path);
	}
	pthread_mutex_unlock(&cs_lock);
	rec.seq = seq;

	say("hakios: sb13: [%s] replaceItem #%d ok=%s opts=%#lx new=[%s] orig=[%s]\n",
	    proc_name, seq, ok ? "YES" : "NO", opts, rec.new_path, rec.orig_path);
	if (!ok || local_err != nil) {
		log_nserror_chain("replaceItem", seq, local_err, &rec);
	}

	if (!ok && new_path != NULL && orig_path != NULL &&
	    new_path[0] != '\0' && orig_path[0] != '\0') {
		struct stat st;

		if (stat(new_path, &st) == 0) {
			rec.fallback_tried = 1;
			errno = 0;
			int rc = rename(new_path, orig_path);
			int saved_errno = (rc == 0) ? 0 : errno;

			rec.fallback_rc = rc;
			rec.fallback_errno = saved_errno;
			say("hakios: sb13: [%s] replaceItem #%d fallback rename rc=%d errno=%d (%s) temp_size=%lld\n",
			    proc_name, seq, rc, saved_errno, strerror(saved_errno),
			    (long long)st.st_size);
			if (rc == 0) {
				ok = YES;
				rec.ret_ok = 1;
				local_out = orig_url;
				local_err = nil;
			}
		} else {
			int saved_errno = errno;

			rec.fallback_tried = 0;
			rec.fallback_rc = -1;
			rec.fallback_errno = saved_errno;
			say("hakios: sb13: [%s] replaceItem #%d temp missing stat errno=%d (%s)\n",
			    proc_name, seq, saved_errno, strerror(saved_errno));
		}
	}

	if (out_url != NULL && ok) {
		*out_url = local_out != nil ? local_out : orig_url;
	}
	if (err_out != NULL) {
		*err_out = ok ? nil : local_err;
	}

	pthread_mutex_lock(&cs_lock);
	if (cs_event_count < MAX_CS_EVENTS) {
		cs_events[cs_event_count++] = rec;
	}
	pthread_mutex_unlock(&cs_lock);

	return ok;
}

static id
make_slate_blue_color(void)
{
	Class color_cls = objc_getClass("UIColor");
	SEL rgba_sel = sel_registerName("colorWithRed:green:blue:alpha:");

	if (color_cls == Nil || class_getClassMethod(color_cls, rgba_sel) == NULL) {
		return nil;
	}
	return ((color_rgba_fn)objc_msgSend)(color_cls, rgba_sel, 0.08, 0.20, 0.42, 1.0);
}

static void
apply_slate_blue_color(id cfg)
{
	SEL set_sel = sel_registerName("setWallpaperColor:");
	SEL resp_sel = sel_registerName("respondsToSelector:");

	if (cfg == nil || !((responds_fn)objc_msgSend)(cfg, resp_sel, set_sel)) {
		return;
	}
	id color = make_slate_blue_color();

	if (color != nil) {
		((set_color_fn)objc_msgSend)(cfg, set_sel, color);
	}
}

static id
make_slate_blue_config(long variant)
{
	Class cfg_cls = objc_getClass("SBFWallpaperConfiguration");
	SEL alloc_sel = sel_registerName("alloc");
	SEL init_sel = sel_registerName("initWithVariant:type:");
	SEL ar_sel = sel_registerName("autorelease");

	if (cfg_cls == Nil || class_getInstanceMethod(cfg_cls, init_sel) == NULL) {
		return nil;
	}
	id cfg = ((alloc_fn)objc_msgSend)(cfg_cls, alloc_sel);

	if (cfg == nil) {
		return nil;
	}
	cfg = ((init_wall_fn)objc_msgSend)(cfg, init_sel, variant, 4);
	if (cfg == nil) {
		return nil;
	}
	apply_slate_blue_color(cfg);
	return ((autorelease_fn)objc_msgSend)(cfg, ar_sel);
}

static long
collection_count(id obj, const char *getter)
{
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL get_sel = sel_registerName(getter);
	SEL count_sel = sel_registerName("count");

	if (obj == nil || !((responds_fn)objc_msgSend)(obj, resp_sel, get_sel)) {
		return -1;
	}
	id col = ((get_id_fn)objc_msgSend)(obj, get_sel);

	if (col == nil || !((responds_fn)objc_msgSend)(col, resp_sel, count_sel)) {
		return -1;
	}
	return (long)((get_ulong_fn)objc_msgSend)(col, count_sel);
}

static void
log_sb_snapshot(void *ctx)
{
	int secs = (int)(intptr_t)ctx;
	SEL resp_sel = sel_registerName("respondsToSelector:");
	long mi_sys = -1;
	long ws_all = -1;
	long ws_inst = -1;
	long model_leaf = -1;
	long model_leaf_ids = -1;
	long model_vis_ids = -1;
	long root_icons = -1;

	Class mi_cls = objc_getClass("MIGlobalConfiguration");
	SEL mi_shared_sel = sel_registerName("sharedInstance");
	if (mi_cls != Nil && class_getClassMethod(mi_cls, mi_shared_sel) != NULL) {
		id mi = ((cls_get_id_fn)objc_msgSend)(mi_cls, mi_shared_sel);

		mi_sys = collection_count(mi, "systemAppBundleIDToInfoMap");
	}

	Class ws_cls = objc_getClass("LSApplicationWorkspace");
	SEL def_ws_sel = sel_registerName("defaultWorkspace");
	if (ws_cls != Nil && class_getClassMethod(ws_cls, def_ws_sel) != NULL) {
		id ws = ((cls_get_id_fn)objc_msgSend)(ws_cls, def_ws_sel);

		ws_all = collection_count(ws, "allApplications");
		ws_inst = collection_count(ws, "allInstalledApplications");
	}

	Class ic_cls = objc_getClass("SBIconController");
	SEL shared_sel = sel_registerName("sharedInstanceIfExists");
	if (ic_cls != Nil && class_getClassMethod(ic_cls, shared_sel) != NULL) {
		id ic = ((cls_get_id_fn)objc_msgSend)(ic_cls, shared_sel);

		if (ic != nil) {
			SEL model_sel = sel_registerName("model");
			SEL root_sel = sel_registerName("rootFolder");

			if (((responds_fn)objc_msgSend)(ic, resp_sel, model_sel)) {
				id model = ((get_id_fn)objc_msgSend)(ic, model_sel);

				model_leaf = collection_count(model, "leafIcons");
				model_leaf_ids = collection_count(model, "leafIconIdentifiers");
				model_vis_ids = collection_count(model, "visibleIconIdentifiers");
			}
			if (((responds_fn)objc_msgSend)(ic, resp_sel, root_sel)) {
				id root = ((get_id_fn)objc_msgSend)(ic, root_sel);

				root_icons = collection_count(root, "icons");
			}
		}
	}

	say("hakios: sb13: [%s t=%ds] mi_sys=%ld ls_all=%ld ls_inst=%ld "
	    "leaf=%ld leaf_ids=%ld vis_ids=%ld root_icons=%ld "
	    "ci_hits=%d mi_hits=%d scene_nil=%d\n",
	    proc_name, secs, mi_sys, ws_all, ws_inst,
	    model_leaf, model_leaf_ids, model_vis_ids, root_icons,
	    __atomic_load_n(&icons_hits, __ATOMIC_RELAXED),
	    __atomic_load_n(&mi_hits, __ATOMIC_RELAXED),
	    __atomic_load_n(&scene_nil_hits, __ATOMIC_RELAXED));
	say("hakios: sb13: [%s t=%ds] wall lock(type=%d img=%d vid=%d rep=%d) "
	    "home(type=%d img=%d vid=%d rep=%d) fb_hit=%d\n",
	    proc_name, secs,
	    __atomic_load_n(&wall_orig_type[0], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_orig_img[0], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_orig_vid[0], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_replaced[0], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_orig_type[1], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_orig_img[1], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_orig_vid[1], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_replaced[1], __ATOMIC_RELAXED),
	    __atomic_load_n(&wall_fb_called, __ATOMIC_RELAXED));
}

static void *
status_thread(void *arg)
{
	static const int delays[2] = { 90, 60 };
	int elapsed = 0;

	for (int i = 0; i < 2; i++) {
		sleep((unsigned int)delays[i]);
		elapsed += delays[i];
		say("hakios: sb13: [%s t=%ds] pid=%d hooks(ic=%d mi=%d wf=%d wc=%d sc=%d ri=%d) "
		    "ci_hits=%d mi_hits=%d scene_nil=%d\n",
		    proc_name, elapsed, getpid(),
		    __atomic_load_n(&icons_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&mi_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&wall_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&wall_cfg_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&scene_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&replace_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&icons_hits, __ATOMIC_RELAXED),
		    __atomic_load_n(&mi_hits, __ATOMIC_RELAXED),
		    __atomic_load_n(&scene_nil_hits, __ATOMIC_RELAXED));
	}
	if (want_lsd) {
		log_lsd_csstore_report();
	}
	return NULL;
}

static id
hk_system_apps_dir(id self, SEL _cmd)
{
	Class str_cls = objc_getClass("NSString");
	Class url_cls = objc_getClass("NSURL");
	SEL str_sel = sel_registerName("stringWithUTF8String:");
	SEL url_sel = sel_registerName("fileURLWithPath:isDirectory:");

	if (str_cls != Nil && url_cls != Nil &&
	    class_getClassMethod(str_cls, str_sel) != NULL &&
	    class_getClassMethod(url_cls, url_sel) != NULL) {
		id path = ((str_utf8_fn)objc_msgSend)(str_cls, str_sel,
		    "/private/preboot/Cryptexes/OS/Applications");

		if (path != nil) {
			id url = ((file_url_fn)objc_msgSend)(url_cls, url_sel, path, YES);

			if (url != nil) {
				if (__atomic_add_fetch(&mi_hits, 1, __ATOMIC_RELAXED) == 1) {
					say("hakios: sb13: [%s] systemAppsDirectory -> "
					    "/private/preboot/Cryptexes/OS/Applications\n",
					    proc_name);
				}
				return url;
			}
		}
	}
	get_id_fn orig = __atomic_load_n(&orig_sys_apps_dir, __ATOMIC_ACQUIRE);
	return orig != NULL ? orig(self, _cmd) : nil;
}

static BOOL
hk_canUseCoreImage(id self, SEL _cmd)
{
	int hit = __atomic_add_fetch(&icons_hits, 1, __ATOMIC_RELAXED);

	if (hit == 1 || hit == 10 || hit == 50 || hit == 100 || hit == 500) {
		say("hakios: sb13: [%s] -[ISCompositor canUseCoreImage] hit #%d -> NO\n",
		    proc_name, hit);
	}
	return NO;
}

static id
hk_fallback_wallpaper(id self, SEL _cmd, long variant)
{
	fallback_fn orig = __atomic_load_n(&orig_fallback, __ATOMIC_ACQUIRE);
	id cfg = orig != NULL ? orig(self, _cmd, variant) : nil;

	if (cfg != nil) {
		apply_slate_blue_color(cfg);
		if (__atomic_exchange_n(&wall_fb_called, 1, __ATOMIC_RELAXED) == 0) {
			say("hakios: sb13: fallback wallpaper variant %ld -> slate blue\n",
			    variant);
		}
	}
	return cfg;
}

static id
hk_wallpaper_config(id self, SEL _cmd, long variant, unsigned long types, long mode)
{
	wall_cfg_fn orig = __atomic_load_n(&orig_wall_cfg, __ATOMIC_ACQUIRE);
	id cfg = orig != NULL ? orig(self, _cmd, variant, types, mode) : nil;
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL type_sel = sel_registerName("wallpaperType");
	SEL img_sel = sel_registerName("wallpaperImage");
	SEL vid_sel = sel_registerName("videoURL");
	long orig_type = -1;
	int has_img = 0;
	int has_vid = 0;

	if (cfg != nil) {
		if (((responds_fn)objc_msgSend)(cfg, resp_sel, type_sel)) {
			orig_type = ((get_long_fn)objc_msgSend)(cfg, type_sel);
		}
		if (((responds_fn)objc_msgSend)(cfg, resp_sel, img_sel)) {
			has_img = (((get_id_fn)objc_msgSend)(cfg, img_sel) != nil);
		}
		if (((responds_fn)objc_msgSend)(cfg, resp_sel, vid_sel)) {
			has_vid = (((get_id_fn)objc_msgSend)(cfg, vid_sel) != nil);
		}
	}

	bool replace = (cfg == nil || !has_img || orig_type != 4);
	id out = cfg;

	if (replace) {
		id blue = make_slate_blue_config(variant);

		if (blue != nil) {
			out = blue;
		}
	}

	if (variant == 0 || variant == 1) {
		__atomic_store_n(&wall_orig_type[variant], (int)orig_type, __ATOMIC_RELAXED);
		__atomic_store_n(&wall_orig_img[variant], has_img, __ATOMIC_RELAXED);
		__atomic_store_n(&wall_orig_vid[variant], has_vid, __ATOMIC_RELAXED);
		__atomic_store_n(&wall_replaced[variant], out != cfg ? 1 : 0, __ATOMIC_RELAXED);
	}

	int bit = (variant >= 0 && variant < 8) ? (1 << variant) : (1 << 8);
	if ((__atomic_fetch_or(&wall_cfg_logged_mask, bit, __ATOMIC_RELAXED) & bit) == 0) {
		say("hakios: sb13: wallpaper variant=%ld mode=%ld types=%#lx "
		    "orig=%s type=%ld img=%d vid=%d -> %s\n",
		    variant, mode, types, cfg != nil ? "ok" : "nil", orig_type,
		    has_img, has_vid, out != cfg ? "slate-blue(type4)" : "kept");
	}
	return out;
}

static id
hk_fetch_scene_handle(id self, SEL _cmd, id app, id identity, id scene)
{
	if (app == nil) {
		if (__atomic_add_fetch(&scene_nil_hits, 1, __ATOMIC_RELAXED) == 1) {
			say("hakios: sb13: guarded _fetchOrCreateApplicationSceneHandle "
			    "(application == nil) -> nil\n");
		}
		return nil;
	}
	scene_handle_fn orig = __atomic_load_n(&orig_scene_handle, __ATOMIC_ACQUIRE);
	return orig != NULL ? orig(self, _cmd, app, identity, scene) : nil;
}

static bool
all_hooks_done(void)
{
	if (want_icons && __atomic_load_n(&icons_done, __ATOMIC_ACQUIRE) == 0) {
		return false;
	}
	if (want_mi && __atomic_load_n(&mi_done, __ATOMIC_ACQUIRE) == 0) {
		return false;
	}
	if (want_lsd && __atomic_load_n(&replace_done, __ATOMIC_ACQUIRE) == 0) {
		return false;
	}
	if (!want_sb) {
		return true;
	}
	return __atomic_load_n(&wall_done, __ATOMIC_ACQUIRE) != 0 &&
	    __atomic_load_n(&wall_cfg_done, __ATOMIC_ACQUIRE) != 0 &&
	    __atomic_load_n(&scene_done, __ATOMIC_ACQUIRE) != 0;
}

static void
install_hooks(void)
{
	if (want_mi && __atomic_load_n(&mi_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("MIGlobalConfiguration");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls,
			    sel_registerName("systemAppsDirectory"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&mi_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_sys_apps_dir,
				    (get_id_fn)method_getImplementation(m),
				    __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_system_apps_dir);
				say("hakios: sb13: [%s] swizzled "
				    "-[MIGlobalConfiguration systemAppsDirectory]\n",
				    proc_name);
			}
		}
	}

	if (want_icons && __atomic_load_n(&icons_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("ISCompositor");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls, sel_registerName("canUseCoreImage"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&icons_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				method_setImplementation(m, (IMP)hk_canUseCoreImage);
				say("hakios: sb13: [%s] swizzled -[ISCompositor canUseCoreImage] -> NO\n",
				    proc_name);
			}
		}
	}

	if (want_lsd && __atomic_load_n(&replace_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("NSFileManager");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls, sel_registerName(
			    "replaceItemAtURL:withItemAtURL:backupItemName:options:resultingItemURL:error:"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&replace_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_replace_item,
				    (replace_item_fn)method_getImplementation(m),
				    __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_replace_item);
				say("hakios: sb13: [%s] swizzled "
				    "-[NSFileManager replaceItemAtURL:withItemAtURL:...]\n",
				    proc_name);
			}
		}
	}

	if (!want_sb) {
		return;
	}

	if (__atomic_load_n(&wall_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&wall_cfg_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("SBFWallpaperConfigurationManager");

		if (cls != Nil) {
			if (__atomic_load_n(&wall_done, __ATOMIC_ACQUIRE) == 0) {
				/* iOS 13.7 spells the selector with "Varient". */
				Method m = class_getInstanceMethod(cls,
				    sel_registerName("fallbackWallpaperConfigurationForVarient:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&wall_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_fallback,
					    (fallback_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_fallback_wallpaper);
					say("hakios: sb13: [%s] swizzled "
					    "fallbackWallpaperConfigurationForVarient: -> slate blue\n",
					    proc_name);
				}
			}

			if (__atomic_load_n(&wall_cfg_done, __ATOMIC_ACQUIRE) == 0) {
				Method m = class_getInstanceMethod(cls, sel_registerName(
				    "wallpaperConfigurationForVariant:includingValuesForTypes:wallpaperMode:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&wall_cfg_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_wall_cfg,
					    (wall_cfg_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_wallpaper_config);
					say("hakios: sb13: [%s] swizzled "
					    "wallpaperConfigurationForVariant:includingValuesForTypes:wallpaperMode:\n",
					    proc_name);
				}
			}
		}
	}

	if (__atomic_load_n(&scene_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("SBSceneManager");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls, sel_registerName(
			    "_fetchOrCreateApplicationSceneHandleForApplication:withIdentity:orScene:"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&scene_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_scene_handle,
				    (scene_handle_fn)method_getImplementation(m),
				    __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_fetch_scene_handle);
				say("hakios: sb13: [%s] swizzled "
				    "-[SBSceneManager _fetchOrCreateApplicationSceneHandle...]\n",
				    proc_name);
			}
		}
	}
}

static void
on_add_image(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	if (all_hooks_done()) {
		return;
	}
	install_hooks();
}

__attribute__((constructor))
static void
hakios_sb13_init(void)
{
	const char *name = getprogname();
	pthread_t thread;

	proc_name = (name != NULL && name[0] != '\0') ? name : "?";
	want_sb = (name != NULL && strcmp(name, "SpringBoard") == 0);
	want_icons = (name != NULL &&
	    (strcmp(name, "SpringBoard") == 0 || strcmp(name, "iconservicesagent") == 0));
	want_mi = (name != NULL && strcmp(name, "iconservicesagent") != 0);
	want_lsd = (name != NULL && strcmp(name, "lsd") == 0);
	say("hakios: sb13: loaded into %s (pid %d)\n", proc_name, getpid());
	install_hooks();
	if (!all_hooks_done()) {
		_dyld_register_func_for_add_image(on_add_image);
	}
	if (pthread_create(&thread, NULL, status_thread, NULL) == 0) {
		pthread_detach(thread);
	}
	if (want_sb) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 90LL * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(intptr_t)90, log_sb_snapshot);
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 150LL * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(intptr_t)150, log_sb_snapshot);
	}
}
