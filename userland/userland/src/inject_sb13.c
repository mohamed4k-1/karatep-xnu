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
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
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
typedef BOOL (*scan_bundle_fn)(id, SEL, id, id, id *);
typedef void (*err_occ_fn)(id, SEL, id);
typedef BOOL (*perform_gather_fn)(id, SEL, id *);
typedef id (*ls_dict_fn)(id, SEL, id *);
typedef void (*enum_apps_fn)(id, SEL, id, id);
typedef void (*enum_dict_fn)(id, SEL, id, id);
typedef void (*del_done_fn)(id, SEL, id);
typedef unsigned int (*reg_record_fn)(id, SEL, void *, id *);
typedef BOOL (*fs_scan_dir_fn)(id, SEL, id, id *);
typedef BOOL (*fs_perf_scan_fn)(id, SEL, id *);
typedef id (*bundle_for_url_fn)(Class, SEL, id, id *);
typedef id (*alloc_fn)(Class, SEL);
typedef id (*init_wall_fn)(id, SEL, long, long);
typedef id (*autorelease_fn)(id, SEL);
typedef id (*color_rgba_fn)(Class, SEL, double, double, double, double);
typedef void (*set_color_fn)(id, SEL, id);
typedef long (*get_long_fn)(id, SEL);
typedef unsigned long (*get_ulong_fn)(id, SEL);
typedef BOOL (*get_bool_fn)(id, SEL);
typedef void (*void_fn)(id, SEL);
typedef id (*real_path_fn)(id, SEL, id, id);
typedef struct {
	double width;
	double height;
} hk_cgsize;
typedef id (*cui_icon_fn)(id, SEL, id, double, long, unsigned long,
    long, long, long, long, hk_cgsize, id);
typedef id (*get_id_fn)(id, SEL);
typedef id (*get_id_for_key_fn)(id, SEL, id);
typedef const char *(*get_cstr_fn)(id, SEL);
typedef id (*cls_get_id_fn)(Class, SEL);
typedef id (*str_utf8_fn)(Class, SEL, const char *);
typedef id (*file_url_fn)(Class, SEL, id, BOOL);
typedef BOOL (*responds_fn)(id, SEL, SEL);

#define MAX_CS_EVENTS 8
#define MAX_LOG_ERRS 5
#define MAX_SCAN_DIRS 16

struct scan_dir_rec {
	int from_swz;
	int ret_ok;
	int readdir_tot;
	int readdir_dir;
	int readdir_lnk;
	int readdir_unk;
	int opendir_err;
	int apps_ok;
	int apps_fail;
	char path[160];
	char err[96];
};

struct err_rec {
	char tag[24];
	char who[64];
	char dom[40];
	long code;
	char desc[120];
};

struct track_rec {
	int scan_ok;
	int scan_fail;
	int sent_ok;
	int sent_fail;
	int rx;
	int rx_err;
	int reg_ok;
	int reg_fail;
	char reason[96];
};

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
static bool want_installd;
static int icons_done;
static int cui_done;
static int mi_done;
static int wall_done;
static int wall_cfg_done;
static int scene_done;
static int replace_done;
static int id_scan1_done;
static int id_scan2_done;
static int id_erroc_done;
static int id_gather_done;
static int id_lsdict_done;
static int id_enum_done;
static int lsd_rx_done;
static int lsd_done_done;
static int lsd_reg_done;
static int fs_dir_done;
static int fs_perf_done;
static int b4u_done;
static int rescan_sys_done;
static int rp_done;
static int icons_hits;
static int cui_hits;
static int cui_fixed;
static unsigned long cui_orig_st;
static unsigned long cui_new_st;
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
static scan_bundle_fn orig_scan_bundle;
static scan_bundle_fn orig_scan_exec;
static err_occ_fn orig_err_occurred;
static perform_gather_fn orig_perform_gather;
static ls_dict_fn orig_ls_dict;
static enum_apps_fn orig_enum_apps;
static enum_dict_fn orig_lsd_rx;
static del_done_fn orig_lsd_done;
static reg_record_fn orig_lsd_reg;
static fs_scan_dir_fn orig_fs_scan_dir;
static fs_perf_scan_fn orig_fs_perf_scan;
static bundle_for_url_fn orig_bundle_for_url;
static void_fn orig_rescan_sys;
static real_path_fn orig_real_path_if_child;
static cui_icon_fn orig_cui_icon;
static pthread_mutex_t cs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t stat_lock = PTHREAD_MUTEX_INITIALIZER;
static int cs_event_count;
static int cs_event_total;
static struct cs_replace_rec cs_events[MAX_CS_EVENTS];
static char cs_saved_path[320];

/* installd counters */
static int id_enum_calls;
static int id_gather_ok;
static int id_gather_fail;
static long id_sets[8];
static int id_scan_ok;
static int id_scan_fail;
static int id_scan_app_ok;
static int id_scan_app_fail;
static int id_scan_pk_ok;
static int id_scan_pk_fail;
static int id_err_cb;
static int id_sent_ok;
static int id_sent_fail;
static int id_sent_app;
static int id_sent_appex;
static int id_sent_other;
static int id_err_cnt;
static struct err_rec id_errs[MAX_LOG_ERRS];

/* lsd counters */
static int lsd_rx_total;
static int lsd_rx_app;
static int lsd_rx_appex;
static int lsd_rx_other;
static int lsd_rx_err;
static int lsd_done_calls;
static int lsd_done_err_flag;
static char lsd_done_err_str[96];
static int lsd_reg_ok;
static int lsd_reg_fail;
static int lsd_reg_app_ok;
static int lsd_reg_app_fail;
static int lsd_reg_pk_ok;
static int lsd_reg_pk_fail;
static int lsd_reg_oth_ok;
static int lsd_reg_oth_fail;
static int lsd_err_cnt;
static struct err_rec lsd_errs[MAX_LOG_ERRS];

/* per-app tracking: 0=Preferences, 1=Safari, 2=Camera */
static struct track_rec trk[3];

/* c88: MIFilesystemScanner directory & bundleForURL tracking */
static int fs_perf_calls;
static int fs_perf_ok;
static int fs_perf_fail;
static unsigned long fs_perf_opts;
static int scan_dir_count;
static int scan_dir_total;
static struct scan_dir_rec scan_dirs[MAX_SCAN_DIRS];
static int b4u_ok;
static int b4u_fail;
static int b4u_err_cnt;
static struct err_rec b4u_errs[3];

/* c88: reScanSystemApps observation (void method; log-only) */
static int id_gather_calls;
static int rescan_hook_at_gather = -1;
static int rescan_in_gather;
static int rescan_in_gather_calls;
static int rescan_sys_calls;

/* c89: MIFileManager realPathForURL:ifChildOfURL: /private/preboot rewrite */
static int rp_rw_calls;
static int rp_rw_ok;
static int rp_rw_fail;
static int rp_fail_cnt;
static char rp_fails[3][160];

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
str_has_ci(const char *s, const char *pat)
{
	if (s == NULL || pat == NULL || pat[0] == '\0') {
		return false;
	}
	for (size_t i = 0; s[i] != '\0'; i++) {
		size_t j = 0;

		while (pat[j] != '\0') {
			char a = s[i + j];
			char b = pat[j];

			if (a >= 'A' && a <= 'Z') {
				a = (char)(a - 'A' + 'a');
			}
			if (b >= 'A' && b <= 'Z') {
				b = (char)(b - 'A' + 'a');
			}
			if (a != b) {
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

static bool
has_csstore(const char *s)
{
	return str_has_ci(s, "csstore");
}

static int
tracked_idx(const char *bid, const char *path)
{
	if ((bid != NULL && strcmp(bid, "com.apple.Preferences") == 0) ||
	    (path != NULL && str_has_ci(path, "/Preferences.app"))) {
		return 0;
	}
	if ((bid != NULL && strcmp(bid, "com.apple.mobilesafari") == 0) ||
	    (path != NULL && str_has_ci(path, "/MobileSafari.app"))) {
		return 1;
	}
	if ((bid != NULL && strcmp(bid, "com.apple.camera") == 0) ||
	    (path != NULL && str_has_ci(path, "/Camera.app"))) {
		return 2;
	}
	return -1;
}

static int
classify_kind(const char *path, const char *app_type)
{
	if ((path != NULL && str_has_ci(path, ".appex")) ||
	    (app_type != NULL && str_has_ci(app_type, "Plugin"))) {
		return 1; /* appex / plugin */
	}
	if ((path != NULL && str_has_ci(path, ".app")) ||
	    (app_type != NULL &&
	    (strcmp(app_type, "System") == 0 || strcmp(app_type, "User") == 0 ||
	    strcmp(app_type, "Internal") == 0 || strcmp(app_type, "CoreServices") == 0))) {
		return 2; /* app */
	}
	return 0;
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
extract_err_short(id err, char *dom_out, size_t dom_sz, long *code_out,
    char *desc_out, size_t desc_sz)
{
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL dom_sel = sel_registerName("domain");
	SEL code_sel = sel_registerName("code");
	SEL desc_sel = sel_registerName("localizedDescription");

	snprintf(dom_out, dom_sz, "%s", "(none)");
	snprintf(desc_out, desc_sz, "%s", "(none)");
	*code_out = 0;
	if (err == nil) {
		return;
	}
	if (((responds_fn)objc_msgSend)(err, resp_sel, dom_sel)) {
		snprintf(dom_out, dom_sz, "%s", ns_cstr(((get_id_fn)objc_msgSend)(err, dom_sel)));
	}
	if (((responds_fn)objc_msgSend)(err, resp_sel, code_sel)) {
		*code_out = ((get_long_fn)objc_msgSend)(err, code_sel);
	}
	if (((responds_fn)objc_msgSend)(err, resp_sel, desc_sel)) {
		snprintf(desc_out, desc_sz, "%s", ns_cstr(((get_id_fn)objc_msgSend)(err, desc_sel)));
	}
	for (size_t i = 0; desc_out[i] != '\0'; i++) {
		if (desc_out[i] == '\n' || desc_out[i] == '\r') {
			desc_out[i] = ' ';
		}
	}
}

static void
record_err_locked(struct err_rec *arr, int *cnt, const char *tag, const char *who, id err)
{
	if (*cnt >= MAX_LOG_ERRS) {
		return;
	}
	struct err_rec *e = &arr[(*cnt)++];

	snprintf(e->tag, sizeof(e->tag), "%s", tag != NULL ? tag : "?");
	snprintf(e->who, sizeof(e->who), "%s", who != NULL ? who : "?");
	extract_err_short(err, e->dom, sizeof(e->dom), &e->code, e->desc, sizeof(e->desc));
}

static void
record_track_reason_locked(int idx, id err)
{
	if (idx < 0 || idx >= 3 || err == nil) {
		return;
	}
	if (trk[idx].reason[0] != '\0') {
		return;
	}
	char dom[40], desc[120];
	long code = 0;

	extract_err_short(err, dom, sizeof(dom), &code, desc, sizeof(desc));
	snprintf(trk[idx].reason, sizeof(trk[idx].reason), "%s:%ld %.50s", dom, code, desc);
}

static const char *
dict_str(id dict, const char *key)
{
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL obj_sel = sel_registerName("objectForKey:");
	SEL str_sel = sel_registerName("stringWithUTF8String:");
	SEL utf8_sel = sel_registerName("UTF8String");
	Class str_cls = objc_getClass("NSString");

	if (dict == nil || str_cls == Nil ||
	    !((responds_fn)objc_msgSend)(dict, resp_sel, obj_sel) ||
	    class_getClassMethod(str_cls, str_sel) == NULL) {
		return NULL;
	}
	id k = ((str_utf8_fn)objc_msgSend)(str_cls, str_sel, key);

	if (k == nil) {
		return NULL;
	}
	id v = ((get_id_for_key_fn)objc_msgSend)(dict, obj_sel, k);

	if (v == nil || !((responds_fn)objc_msgSend)(v, resp_sel, utf8_sel)) {
		return NULL;
	}
	return ((get_cstr_fn)objc_msgSend)(v, utf8_sel);
}

static void
bundle_info(id bundle, const char **bid_out, const char **path_out)
{
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL id_sel = sel_registerName("identifier");
	SEL url_sel = sel_registerName("bundleURL");
	SEL utf8_sel = sel_registerName("UTF8String");

	*bid_out = NULL;
	*path_out = NULL;
	if (bundle == nil) {
		return;
	}
	if (((responds_fn)objc_msgSend)(bundle, resp_sel, id_sel)) {
		id s = ((get_id_fn)objc_msgSend)(bundle, id_sel);

		if (s != nil && ((responds_fn)objc_msgSend)(s, resp_sel, utf8_sel)) {
			*bid_out = ((get_cstr_fn)objc_msgSend)(s, utf8_sel);
		}
	}
	if (((responds_fn)objc_msgSend)(bundle, resp_sel, url_sel)) {
		id u = ((get_id_fn)objc_msgSend)(bundle, url_sel);

		*path_out = url_to_cpath(u);
	}
}

static BOOL
hk_id_scan_common(scan_bundle_fn orig, const char *tag, id self, SEL _cmd,
    id bundle, id container, id *err_out)
{
	id local_err = nil;
	BOOL ok = orig != NULL ? orig(self, _cmd, bundle, container, &local_err) : NO;
	const char *bid = NULL;
	const char *path = NULL;

	if (err_out != NULL) {
		*err_out = local_err;
	}
	bundle_info(bundle, &bid, &path);
	int kind = classify_kind(path, NULL);
	int t = tracked_idx(bid, path);

	pthread_mutex_lock(&stat_lock);
	if (ok) {
		id_scan_ok++;
		if (kind == 1) {
			id_scan_pk_ok++;
		} else if (kind == 2) {
			id_scan_app_ok++;
		}
		if (t >= 0) {
			trk[t].scan_ok++;
		}
	} else {
		id_scan_fail++;
		if (kind == 1) {
			id_scan_pk_fail++;
		} else if (kind == 2) {
			id_scan_app_fail++;
		}
		if (t >= 0) {
			trk[t].scan_fail++;
			record_track_reason_locked(t, local_err);
		}
		record_err_locked(id_errs, &id_err_cnt, tag,
		    bid != NULL ? bid : (path != NULL ? path : "?"), local_err);
	}
	pthread_mutex_unlock(&stat_lock);
	return ok;
}

static BOOL
hk_id_scan_bundle(id self, SEL _cmd, id bundle, id container, id *err_out)
{
	return hk_id_scan_common(__atomic_load_n(&orig_scan_bundle, __ATOMIC_ACQUIRE),
	    "scanB", self, _cmd, bundle, container, err_out);
}

static BOOL
hk_id_scan_exec(id self, SEL _cmd, id bundle, id container, id *err_out)
{
	return hk_id_scan_common(__atomic_load_n(&orig_scan_exec, __ATOMIC_ACQUIRE),
	    "scanE", self, _cmd, bundle, container, err_out);
}

static void
hk_id_err_occurred(id self, SEL _cmd, id err)
{
	err_occ_fn orig = __atomic_load_n(&orig_err_occurred, __ATOMIC_ACQUIRE);

	pthread_mutex_lock(&stat_lock);
	id_err_cb++;
	record_err_locked(id_errs, &id_err_cnt, "errCb", "-", err);
	pthread_mutex_unlock(&stat_lock);
	if (orig != NULL) {
		orig(self, _cmd, err);
	}
}

static long collection_count(id obj, const char *getter);
static void install_hooks(void);

static void
hk_rescan_sys_apps(id self, SEL _cmd)
{
	void_fn orig = __atomic_load_n(&orig_rescan_sys, __ATOMIC_ACQUIRE);
	int call_no;
	int in_g;

	pthread_mutex_lock(&stat_lock);
	call_no = ++rescan_sys_calls;
	in_g = rescan_in_gather > 0 ? 1 : 0;
	if (in_g) {
		rescan_in_gather_calls++;
	}
	pthread_mutex_unlock(&stat_lock);
	if (call_no <= 4) {
		say("hakios: sb13: [%s] reScanSystemApps #%d (void) in_gather=%d\n",
		    proc_name, call_no, in_g);
	}
	if (orig != NULL) {
		orig(self, _cmd);
	}
}

static id
rewrite_apps_url(id url, bool *rewritten_out)
{
	static const char pfx[] = "/private/preboot/Cryptexes/OS/Applications";
	const size_t pfx_len = sizeof(pfx) - 1;
	const char *p = url_to_cpath(url);

	if (rewritten_out != NULL) {
		*rewritten_out = false;
	}
	if (p == NULL || strncmp(p, pfx, pfx_len) != 0 ||
	    (p[pfx_len] != '/' && p[pfx_len] != '\0')) {
		return url;
	}
	Class str_cls = objc_getClass("NSString");
	Class url_cls = objc_getClass("NSURL");
	SEL str_sel = sel_registerName("stringWithUTF8String:");
	SEL url_sel = sel_registerName("fileURLWithPath:isDirectory:");
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL has_dir_sel = sel_registerName("hasDirectoryPath");
	char buf[1024];
	int n = snprintf(buf, sizeof(buf), "/Applications%s", p + pfx_len);

	if (n <= 0 || n >= (int)sizeof(buf) || str_cls == Nil || url_cls == Nil ||
	    class_getClassMethod(str_cls, str_sel) == NULL ||
	    class_getClassMethod(url_cls, url_sel) == NULL) {
		return url;
	}
	id ns_path = ((str_utf8_fn)objc_msgSend)(str_cls, str_sel, buf);

	if (ns_path == nil) {
		return url;
	}
	BOOL is_dir = ((responds_fn)objc_msgSend)(url, resp_sel, has_dir_sel) ?
	    ((get_bool_fn)objc_msgSend)(url, has_dir_sel) : NO;
	id out = ((file_url_fn)objc_msgSend)(url_cls, url_sel, ns_path, is_dir);

	if (out != nil) {
		if (rewritten_out != NULL) {
			*rewritten_out = true;
		}
		return out;
	}
	return url;
}

static id
hk_real_path_if_child(id self, SEL _cmd, id url, id base_url)
{
	real_path_fn orig = __atomic_load_n(&orig_real_path_if_child, __ATOMIC_ACQUIRE);
	bool rw_u = false;
	bool rw_b = false;
	id u = rewrite_apps_url(url, &rw_u);
	id b = rewrite_apps_url(base_url, &rw_b);
	id res = orig != NULL ? orig(self, _cmd, u, b) : nil;

	if (rw_u || rw_b) {
		pthread_mutex_lock(&stat_lock);
		rp_rw_calls++;
		if (res != nil) {
			rp_rw_ok++;
		} else {
			rp_rw_fail++;
			if (rp_fail_cnt < 3) {
				const char *p = url_to_cpath(url);

				snprintf(rp_fails[rp_fail_cnt++], sizeof(rp_fails[0]),
				    "%s", p != NULL ? p : "(nil)");
			}
		}
		pthread_mutex_unlock(&stat_lock);
	}
	return res;
}

static BOOL
hk_id_perform_gather(id self, SEL _cmd, id *err_out)
{
	perform_gather_fn orig = __atomic_load_n(&orig_perform_gather, __ATOMIC_ACQUIRE);
	id local_err = nil;
	int hook_before;

	if (__atomic_load_n(&rescan_sys_done, __ATOMIC_ACQUIRE) == 0) {
		install_hooks();
	}
	hook_before = __atomic_load_n(&rescan_sys_done, __ATOMIC_ACQUIRE) != 0 ? 1 : 0;
	pthread_mutex_lock(&stat_lock);
	if (id_gather_calls == 0) {
		rescan_hook_at_gather = hook_before;
	}
	id_gather_calls++;
	rescan_in_gather++;
	pthread_mutex_unlock(&stat_lock);

	BOOL ok = orig != NULL ? orig(self, _cmd, &local_err) : NO;

	pthread_mutex_lock(&stat_lock);
	rescan_in_gather--;
	pthread_mutex_unlock(&stat_lock);

	if (err_out != NULL) {
		*err_out = local_err;
	}
	long cs = collection_count(self, "coreServices");
	long sys = collection_count(self, "systemApps");
	long usr = collection_count(self, "userApps");
	long intr = collection_count(self, "internalApps");
	long pk = collection_count(self, "pluginKitPlugins");
	long vpn = collection_count(self, "vpnPlugins");
	long fw = collection_count(self, "frameworks");
	long ph = collection_count(self, "systemAppPlaceholders");

	pthread_mutex_lock(&stat_lock);
	if (ok) {
		id_gather_ok++;
	} else {
		id_gather_fail++;
		record_err_locked(id_errs, &id_err_cnt, "gather", "-", local_err);
	}
	id_sets[0] = cs;
	id_sets[1] = sys;
	id_sets[2] = usr;
	id_sets[3] = intr;
	id_sets[4] = pk;
	id_sets[5] = vpn;
	id_sets[6] = fw;
	id_sets[7] = ph;
	pthread_mutex_unlock(&stat_lock);
	return ok;
}

static id
hk_id_ls_dict(id self, SEL _cmd, id *err_out)
{
	ls_dict_fn orig = __atomic_load_n(&orig_ls_dict, __ATOMIC_ACQUIRE);
	id local_err = nil;
	id dict = orig != NULL ? orig(self, _cmd, &local_err) : nil;

	if (err_out != NULL) {
		*err_out = local_err;
	}
	const char *bid = NULL;
	const char *path = NULL;
	const char *atype = NULL;

	if (dict != nil) {
		bid = dict_str(dict, "CFBundleIdentifier");
		path = dict_str(dict, "Path");
		atype = dict_str(dict, "ApplicationType");
	} else {
		SEL resp_sel = sel_registerName("respondsToSelector:");
		SEL b_sel = sel_registerName("bundle");

		if (((responds_fn)objc_msgSend)(self, resp_sel, b_sel)) {
			id b = ((get_id_fn)objc_msgSend)(self, b_sel);

			bundle_info(b, &bid, &path);
		}
	}
	int kind = classify_kind(path, atype);
	int t = tracked_idx(bid, path);

	pthread_mutex_lock(&stat_lock);
	if (dict != nil) {
		id_sent_ok++;
		if (kind == 1) {
			id_sent_appex++;
		} else if (kind == 2) {
			id_sent_app++;
		} else {
			id_sent_other++;
		}
		if (t >= 0) {
			trk[t].sent_ok++;
		}
	} else {
		id_sent_fail++;
		if (t >= 0) {
			trk[t].sent_fail++;
			record_track_reason_locked(t, local_err);
		}
		record_err_locked(id_errs, &id_err_cnt, "lsDict",
		    bid != NULL ? bid : (path != NULL ? path : "?"), local_err);
	}
	pthread_mutex_unlock(&stat_lock);
	return dict;
}

static void
hk_id_enum_apps(id self, SEL _cmd, id opts, id completion)
{
	enum_apps_fn orig = __atomic_load_n(&orig_enum_apps, __ATOMIC_ACQUIRE);

	pthread_mutex_lock(&stat_lock);
	id_enum_calls++;
	pthread_mutex_unlock(&stat_lock);
	if (orig != NULL) {
		orig(self, _cmd, opts, completion);
	}
}

static BOOL
hk_fs_perf_scan(id self, SEL _cmd, id *err_out)
{
	fs_perf_scan_fn orig = __atomic_load_n(&orig_fs_perf_scan, __ATOMIC_ACQUIRE);
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL opts_sel = sel_registerName("options");
	unsigned long opts = 0;
	id local_err = nil;

	if (((responds_fn)objc_msgSend)(self, resp_sel, opts_sel)) {
		opts = ((get_ulong_fn)objc_msgSend)(self, opts_sel);
	}
	BOOL ok = orig != NULL ? orig(self, _cmd, &local_err) : NO;

	if (err_out != NULL) {
		*err_out = local_err;
	}
	pthread_mutex_lock(&stat_lock);
	fs_perf_calls++;
	fs_perf_opts = opts;
	if (ok) {
		fs_perf_ok++;
	} else {
		fs_perf_fail++;
		record_err_locked(id_errs, &id_err_cnt, "fsScan", "-", local_err);
	}
	pthread_mutex_unlock(&stat_lock);
	return ok;
}

static BOOL
hk_fs_scan_dir(id self, SEL _cmd, id dir_url, id *err_out)
{
	fs_scan_dir_fn orig = __atomic_load_n(&orig_fs_scan_dir, __ATOMIC_ACQUIRE);
	const char *path = url_to_cpath(dir_url);
	int ok_before, fail_before;
	id local_err = nil;

	pthread_mutex_lock(&stat_lock);
	ok_before = id_scan_ok;
	fail_before = id_scan_fail;
	pthread_mutex_unlock(&stat_lock);

	BOOL ok = orig != NULL ? orig(self, _cmd, dir_url, &local_err) : NO;

	if (err_out != NULL) {
		*err_out = local_err;
	}

	struct scan_dir_rec rec;

	memset(&rec, 0, sizeof(rec));
	rec.ret_ok = ok ? 1 : 0;
	snprintf(rec.path, sizeof(rec.path), "%s", path != NULL ? path : "(nil)");
	rec.from_swz = (path != NULL &&
	    strcmp(path, "/private/preboot/Cryptexes/OS/Applications") == 0) ? 1 : 0;
	if (path != NULL && path[0] != '\0') {
		errno = 0;
		DIR *d = opendir(path);

		if (d != NULL) {
			struct dirent *de;

			while ((de = readdir(d)) != NULL) {
				if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
					continue;
				}
				rec.readdir_tot++;
				if (de->d_type == DT_DIR) {
					rec.readdir_dir++;
				} else if (de->d_type == DT_LNK) {
					rec.readdir_lnk++;
				} else if (de->d_type == DT_UNKNOWN) {
					rec.readdir_unk++;
				}
			}
			closedir(d);
		} else {
			rec.opendir_err = errno;
		}
	}
	if (local_err != nil) {
		char dom[40], desc[120];
		long code = 0;

		extract_err_short(local_err, dom, sizeof(dom), &code, desc, sizeof(desc));
		snprintf(rec.err, sizeof(rec.err), "%s:%ld %.48s", dom, code, desc);
	}

	pthread_mutex_lock(&stat_lock);
	rec.apps_ok = id_scan_ok - ok_before;
	rec.apps_fail = id_scan_fail - fail_before;
	scan_dir_total++;
	if (scan_dir_count < MAX_SCAN_DIRS) {
		scan_dirs[scan_dir_count++] = rec;
	}
	pthread_mutex_unlock(&stat_lock);
	return ok;
}

static id
hk_bundle_for_url(Class self, SEL _cmd, id url, id *err_out)
{
	bundle_for_url_fn orig = __atomic_load_n(&orig_bundle_for_url, __ATOMIC_ACQUIRE);
	id local_err = nil;
	id b = orig != NULL ? orig(self, _cmd, url, &local_err) : nil;

	if (err_out != NULL) {
		*err_out = local_err;
	}
	pthread_mutex_lock(&stat_lock);
	if (b != nil) {
		b4u_ok++;
	} else {
		b4u_fail++;
		if (b4u_err_cnt < 3) {
			const char *p = url_to_cpath(url);

			record_err_locked(b4u_errs, &b4u_err_cnt, "b4u",
			    p != NULL ? p : "?", local_err);
		}
	}
	pthread_mutex_unlock(&stat_lock);
	return b;
}

static void
hk_lsd_rx(id self, SEL _cmd, id dict, id err)
{
	enum_dict_fn orig = __atomic_load_n(&orig_lsd_rx, __ATOMIC_ACQUIRE);
	const char *bid = dict_str(dict, "CFBundleIdentifier");
	const char *path = dict_str(dict, "Path");
	const char *atype = dict_str(dict, "ApplicationType");
	int kind = classify_kind(path, atype);
	int t = tracked_idx(bid, path);

	pthread_mutex_lock(&stat_lock);
	lsd_rx_total++;
	if (kind == 1) {
		lsd_rx_appex++;
	} else if (kind == 2) {
		lsd_rx_app++;
	} else {
		lsd_rx_other++;
	}
	if (err != nil) {
		lsd_rx_err++;
		record_err_locked(lsd_errs, &lsd_err_cnt, "rx",
		    bid != NULL ? bid : (path != NULL ? path : "?"), err);
	}
	if (t >= 0) {
		trk[t].rx++;
		if (err != nil) {
			trk[t].rx_err++;
			record_track_reason_locked(t, err);
		}
	}
	pthread_mutex_unlock(&stat_lock);
	if (orig != NULL) {
		orig(self, _cmd, dict, err);
	}
}

static void
hk_lsd_done(id self, SEL _cmd, id err)
{
	del_done_fn orig = __atomic_load_n(&orig_lsd_done, __ATOMIC_ACQUIRE);

	pthread_mutex_lock(&stat_lock);
	lsd_done_calls++;
	if (err != nil) {
		char dom[40], desc[120];
		long code = 0;

		lsd_done_err_flag = 1;
		extract_err_short(err, dom, sizeof(dom), &code, desc, sizeof(desc));
		snprintf(lsd_done_err_str, sizeof(lsd_done_err_str),
		    "%s:%ld %.48s", dom, code, desc);
		record_err_locked(lsd_errs, &lsd_err_cnt, "rxDone", "-", err);
	}
	pthread_mutex_unlock(&stat_lock);
	if (orig != NULL) {
		orig(self, _cmd, err);
	}
}

static unsigned int
hk_lsd_reg(id self, SEL _cmd, void *ctx, id *err_out)
{
	reg_record_fn orig = __atomic_load_n(&orig_lsd_reg, __ATOMIC_ACQUIRE);
	id local_err = nil;
	unsigned int unit = orig != NULL ? orig(self, _cmd, ctx, &local_err) : 0;

	if (err_out != NULL) {
		*err_out = local_err;
	}
	SEL resp_sel = sel_registerName("respondsToSelector:");
	SEL id_sel = sel_registerName("identifier");
	SEL ep_sel = sel_registerName("execPath");
	SEL bc_sel = sel_registerName("bundleContainerURL");
	SEL utf8_sel = sel_registerName("UTF8String");
	const char *bid = NULL;
	const char *path = NULL;

	if (((responds_fn)objc_msgSend)(self, resp_sel, id_sel)) {
		id s = ((get_id_fn)objc_msgSend)(self, id_sel);

		if (s != nil && ((responds_fn)objc_msgSend)(s, resp_sel, utf8_sel)) {
			bid = ((get_cstr_fn)objc_msgSend)(s, utf8_sel);
		}
	}
	if (((responds_fn)objc_msgSend)(self, resp_sel, ep_sel)) {
		id s = ((get_id_fn)objc_msgSend)(self, ep_sel);

		if (s != nil && ((responds_fn)objc_msgSend)(s, resp_sel, utf8_sel)) {
			path = ((get_cstr_fn)objc_msgSend)(s, utf8_sel);
		}
	}
	if (path == NULL && ((responds_fn)objc_msgSend)(self, resp_sel, bc_sel)) {
		path = url_to_cpath(((get_id_fn)objc_msgSend)(self, bc_sel));
	}
	int kind = classify_kind(path, NULL);
	int t = tracked_idx(bid, path);

	pthread_mutex_lock(&stat_lock);
	if (unit != 0) {
		lsd_reg_ok++;
		if (kind == 1) {
			lsd_reg_pk_ok++;
		} else if (kind == 2) {
			lsd_reg_app_ok++;
		} else {
			lsd_reg_oth_ok++;
		}
		if (t >= 0) {
			trk[t].reg_ok++;
		}
	} else {
		lsd_reg_fail++;
		if (kind == 1) {
			lsd_reg_pk_fail++;
		} else if (kind == 2) {
			lsd_reg_app_fail++;
		} else {
			lsd_reg_oth_fail++;
		}
		if (t >= 0) {
			trk[t].reg_fail++;
			record_track_reason_locked(t, local_err);
		}
		record_err_locked(lsd_errs, &lsd_err_cnt, "reg",
		    bid != NULL ? bid : (path != NULL ? path : "?"), local_err);
	}
	pthread_mutex_unlock(&stat_lock);
	return unit;
}

static void
log_installd_report(void)
{
	struct err_rec errs[MAX_LOG_ERRS];
	struct err_rec berrs[3];
	struct scan_dir_rec sdirs[MAX_SCAN_DIRS];
	struct track_rec tcopy[3];
	long sets[8];
	unsigned long fopts;
	int ec, en, go, gf, so, sf, sao, saf, spo, spf, ecb;
	int sto, stf, sta, stp, stoth;
	int fpc, fpo, fpf, sdc, sdt, bo, bf, bec;
	int rshg, rsigc, rsc;
	int rpc, rpo, rpf, rpfc;
	char rpfs[3][160];

	pthread_mutex_lock(&stat_lock);
	en = id_enum_calls;
	go = id_gather_ok;
	gf = id_gather_fail;
	memcpy(sets, id_sets, sizeof(sets));
	so = id_scan_ok;
	sf = id_scan_fail;
	sao = id_scan_app_ok;
	saf = id_scan_app_fail;
	spo = id_scan_pk_ok;
	spf = id_scan_pk_fail;
	ecb = id_err_cb;
	sto = id_sent_ok;
	stf = id_sent_fail;
	sta = id_sent_app;
	stp = id_sent_appex;
	stoth = id_sent_other;
	ec = id_err_cnt;
	memcpy(errs, id_errs, (size_t)ec * sizeof(errs[0]));
	memcpy(tcopy, trk, sizeof(tcopy));
	fpc = fs_perf_calls;
	fpo = fs_perf_ok;
	fpf = fs_perf_fail;
	fopts = fs_perf_opts;
	sdc = scan_dir_count;
	sdt = scan_dir_total;
	memcpy(sdirs, scan_dirs, (size_t)sdc * sizeof(sdirs[0]));
	bo = b4u_ok;
	bf = b4u_fail;
	bec = b4u_err_cnt;
	memcpy(berrs, b4u_errs, (size_t)bec * sizeof(berrs[0]));
	rshg = rescan_hook_at_gather;
	rsigc = rescan_in_gather_calls;
	rsc = rescan_sys_calls;
	rpc = rp_rw_calls;
	rpo = rp_rw_ok;
	rpf = rp_rw_fail;
	rpfc = rp_fail_cnt;
	memcpy(rpfs, rp_fails, (size_t)rpfc * sizeof(rpfs[0]));
	pthread_mutex_unlock(&stat_lock);

	say("hakios: sb13: [installd t=150s] hooks(sc1=%d sc2=%d ec=%d g=%d ld=%d en=%d fd=%d fp=%d b4=%d rs=%d rp=%d) "
	    "enum=%d gather=%d/%d sets(cs=%ld sys=%ld usr=%ld int=%ld pk=%ld vpn=%ld fw=%ld ph=%ld)\n",
	    __atomic_load_n(&id_scan1_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&id_scan2_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&id_erroc_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&id_gather_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&id_lsdict_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&id_enum_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&fs_dir_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&fs_perf_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&b4u_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&rescan_sys_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&rp_done, __ATOMIC_RELAXED),
	    en, go, gf,
	    sets[0], sets[1], sets[2], sets[3], sets[4], sets[5], sets[6], sets[7]);
	say("hakios: sb13: [installd t=150s] rescan_sys(hook=%d before_g=%d calls=%d in_g=%d void=1) rp_rw(calls=%d ok=%d fail=%d)\n",
	    __atomic_load_n(&rescan_sys_done, __ATOMIC_RELAXED),
	    rshg, rsc, rsigc, rpc, rpo, rpf);
	for (int i = 0; i < rpfc; i++) {
		say("hakios: sb13: [installd t=150s] rp_fail#%d [%s]\n", i + 1, rpfs[i]);
	}
	say("hakios: sb13: [installd t=150s] fs_perf(calls=%d ok=%d/%d opts=%#lx) "
	    "b4u(ok=%d fail=%d) dirs=%d/%d\n",
	    fpc, fpo, fpf, fopts, bo, bf, sdc, sdt);
	for (int i = 0; i < sdc; i++) {
		const struct scan_dir_rec *d = &sdirs[i];

		say("hakios: sb13: [installd t=150s] dir#%d swz=%d ok=%d "
		    "rd(tot=%d dir=%d lnk=%d unk=%d e=%d) apps=%d/%d path=[%s] err=[%s]\n",
		    i + 1, d->from_swz, d->ret_ok,
		    d->readdir_tot, d->readdir_dir, d->readdir_lnk, d->readdir_unk,
		    d->opendir_err, d->apps_ok, d->apps_fail, d->path, d->err);
	}
	for (int i = 0; i < bec; i++) {
		say("hakios: sb13: [installd t=150s] b4u_err#%d who=[%s] %s:%ld [%s]\n",
		    i + 1, berrs[i].who, berrs[i].dom, berrs[i].code, berrs[i].desc);
	}
	say("hakios: sb13: [installd t=150s] scan(ok=%d fail=%d app=%d/%d pk=%d/%d) err_cb=%d "
	    "sent(ok=%d fail=%d app=%d appex=%d oth=%d)\n",
	    so, sf, sao, saf, spo, spf, ecb, sto, stf, sta, stp, stoth);
	say("hakios: sb13: [installd t=150s] track "
	    "prefs(sc=%d/%d s=%d/%d r=[%s]) safari(sc=%d/%d s=%d/%d r=[%s]) cam(sc=%d/%d s=%d/%d r=[%s])\n",
	    tcopy[0].scan_ok, tcopy[0].scan_fail, tcopy[0].sent_ok, tcopy[0].sent_fail, tcopy[0].reason,
	    tcopy[1].scan_ok, tcopy[1].scan_fail, tcopy[1].sent_ok, tcopy[1].sent_fail, tcopy[1].reason,
	    tcopy[2].scan_ok, tcopy[2].scan_fail, tcopy[2].sent_ok, tcopy[2].sent_fail, tcopy[2].reason);
	for (int i = 0; i < ec; i++) {
		say("hakios: sb13: [installd t=150s] err#%d [%s] who=[%s] %s:%ld [%s]\n",
		    i + 1, errs[i].tag, errs[i].who, errs[i].dom, errs[i].code, errs[i].desc);
	}
}

static void
log_lsd_csstore_report(void)
{
	char path[320];
	int count;
	int total;
	struct cs_replace_rec recs[MAX_CS_EVENTS];
	struct err_rec errs[MAX_LOG_ERRS];
	struct track_rec tcopy[3];
	int rxt, rxa, rxp, rxo, rxe, dc, deflag, ec;
	int rgo, rgf, rgao, rgaf, rgpo, rgpf, rgoo, rgof;
	char destr[96];

	pthread_mutex_lock(&cs_lock);
	snprintf(path, sizeof(path), "%s", cs_saved_path);
	count = cs_event_count;
	total = cs_event_total;
	memcpy(recs, cs_events, (size_t)count * sizeof(recs[0]));
	pthread_mutex_unlock(&cs_lock);

	pthread_mutex_lock(&stat_lock);
	rxt = lsd_rx_total;
	rxa = lsd_rx_app;
	rxp = lsd_rx_appex;
	rxo = lsd_rx_other;
	rxe = lsd_rx_err;
	dc = lsd_done_calls;
	deflag = lsd_done_err_flag;
	snprintf(destr, sizeof(destr), "%s", lsd_done_err_str);
	rgo = lsd_reg_ok;
	rgf = lsd_reg_fail;
	rgao = lsd_reg_app_ok;
	rgaf = lsd_reg_app_fail;
	rgpo = lsd_reg_pk_ok;
	rgpf = lsd_reg_pk_fail;
	rgoo = lsd_reg_oth_ok;
	rgof = lsd_reg_oth_fail;
	ec = lsd_err_cnt;
	memcpy(errs, lsd_errs, (size_t)ec * sizeof(errs[0]));
	memcpy(tcopy, trk, sizeof(tcopy));
	pthread_mutex_unlock(&stat_lock);

	say("hakios: sb13: [lsd t=150s] hooks(rx=%d dn=%d rg=%d) "
	    "rx(tot=%d app=%d appex=%d oth=%d err=%d done=%d derr=%d[%s])\n",
	    __atomic_load_n(&lsd_rx_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&lsd_done_done, __ATOMIC_RELAXED),
	    __atomic_load_n(&lsd_reg_done, __ATOMIC_RELAXED),
	    rxt, rxa, rxp, rxo, rxe, dc, deflag, deflag ? destr : "-");
	say("hakios: sb13: [lsd t=150s] reg(ok=%d fail=%d app=%d/%d pk=%d/%d oth=%d/%d)\n",
	    rgo, rgf, rgao, rgaf, rgpo, rgpf, rgoo, rgof);
	say("hakios: sb13: [lsd t=150s] track "
	    "prefs(rx=%d rg=%d/%d r=[%s]) safari(rx=%d rg=%d/%d r=[%s]) cam(rx=%d rg=%d/%d r=[%s])\n",
	    tcopy[0].rx, tcopy[0].reg_ok, tcopy[0].reg_fail, tcopy[0].reason,
	    tcopy[1].rx, tcopy[1].reg_ok, tcopy[1].reg_fail, tcopy[1].reason,
	    tcopy[2].rx, tcopy[2].reg_ok, tcopy[2].reg_fail, tcopy[2].reason);
	for (int i = 0; i < ec; i++) {
		say("hakios: sb13: [lsd t=150s] err#%d [%s] who=[%s] %s:%ld [%s]\n",
		    i + 1, errs[i].tag, errs[i].who, errs[i].dom, errs[i].code, errs[i].desc);
	}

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
		say("hakios: sb13: [%s t=%ds] pid=%d hooks(ic=%d cu=%d mi=%d wf=%d wc=%d sc=%d ri=%d) "
		    "ci_hits=%d cu_hits=%d cu_fix=%d(%lu->%lu) mi_hits=%d scene_nil=%d\n",
		    proc_name, elapsed, getpid(),
		    __atomic_load_n(&icons_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&cui_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&mi_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&wall_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&wall_cfg_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&scene_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&replace_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&icons_hits, __ATOMIC_RELAXED),
		    __atomic_load_n(&cui_hits, __ATOMIC_RELAXED),
		    __atomic_load_n(&cui_fixed, __ATOMIC_RELAXED),
		    __atomic_load_n(&cui_orig_st, __ATOMIC_RELAXED),
		    __atomic_load_n(&cui_new_st, __ATOMIC_RELAXED),
		    __atomic_load_n(&mi_hits, __ATOMIC_RELAXED),
		    __atomic_load_n(&scene_nil_hits, __ATOMIC_RELAXED));
	}
	if (want_lsd) {
		log_lsd_csstore_report();
	}
	if (want_installd) {
		log_installd_report();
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

static bool
is_known_cui_subtype(unsigned long st)
{
	switch (st) {
	case 0:
	case 163:
	case 320:
	case 340:
	case 384:
	case 390:
	case 568:
	case 569:
	case 570:
	case 720:
	case 1792:
	case 2224:
	case 2388:
	case 2436:
	case 2688:
	case 2732:
	case 3840:
	case 32401:
		return true;
	default:
		return false;
	}
}

static id
hk_cui_icon_image(id self, SEL _cmd, id name, double scale, long idiom,
    unsigned long subtype, long gamut, long ldir, long sc_h, long sc_v,
    hk_cgsize size, id appearance)
{
	cui_icon_fn orig = __atomic_load_n(&orig_cui_icon, __ATOMIC_ACQUIRE);
	unsigned long use_st = subtype;
	int hit = __atomic_add_fetch(&cui_hits, 1, __ATOMIC_RELAXED);

	if (!is_known_cui_subtype(subtype)) {
		use_st = (subtype == 2208) ? 570 : 0;
		if (__atomic_add_fetch(&cui_fixed, 1, __ATOMIC_RELAXED) == 1) {
			__atomic_store_n(&cui_orig_st, subtype, __ATOMIC_RELAXED);
			__atomic_store_n(&cui_new_st, use_st, __ATOMIC_RELAXED);
			say("hakios: sb13: [%s] CUICatalog unknown deviceSubtype %lu -> %lu "
			    "(idiom=%ld scale=%.1f)\n",
			    proc_name, subtype, use_st, idiom, scale);
		}
	} else if (hit == 1) {
		say("hakios: sb13: [%s] CUICatalog iconImageWithName subtype=%lu "
		    "(idiom=%ld scale=%.1f)\n",
		    proc_name, subtype, idiom, scale);
	}
	return orig != NULL ?
	    orig(self, _cmd, name, scale, idiom, use_st, gamut, ldir, sc_h, sc_v,
		size, appearance) : nil;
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
	if (want_icons &&
	    (__atomic_load_n(&icons_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&cui_done, __ATOMIC_ACQUIRE) == 0)) {
		return false;
	}
	if (want_mi && __atomic_load_n(&mi_done, __ATOMIC_ACQUIRE) == 0) {
		return false;
	}
	if (want_lsd &&
	    (__atomic_load_n(&replace_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&lsd_rx_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&lsd_done_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&lsd_reg_done, __ATOMIC_ACQUIRE) == 0)) {
		return false;
	}
	if (want_installd &&
	    (__atomic_load_n(&id_scan1_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&id_scan2_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&id_erroc_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&id_gather_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&id_lsdict_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&id_enum_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&fs_dir_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&fs_perf_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&b4u_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&rescan_sys_done, __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&rp_done, __ATOMIC_ACQUIRE) == 0)) {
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

	if (want_icons && __atomic_load_n(&cui_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("CUICatalog");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls, sel_registerName(
			    "iconImageWithName:scaleFactor:deviceIdiom:deviceSubtype:"
			    "displayGamut:layoutDirection:sizeClassHorizontal:"
			    "sizeClassVertical:desiredSize:appearanceName:"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&cui_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_cui_icon,
				    (cui_icon_fn)method_getImplementation(m),
				    __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_cui_icon_image);
				say("hakios: sb13: [%s] swizzled -[CUICatalog iconImageWithName:...]\n",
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

	if (want_lsd && __atomic_load_n(&lsd_rx_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("MIInstallerClient");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls,
			    sel_registerName("enumerateAppDictionary:error:"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&lsd_rx_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_lsd_rx,
				    (enum_dict_fn)method_getImplementation(m),
				    __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_lsd_rx);
				say("hakios: sb13: [%s] swizzled -[MIInstallerClient enumerateAppDictionary:error:]\n",
				    proc_name);
			}
		}
	}

	if (want_lsd && __atomic_load_n(&lsd_done_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("MIInstallerClient");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls,
			    sel_registerName("delegateMessageDeliveryCompleteWithError:"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&lsd_done_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_lsd_done,
				    (del_done_fn)method_getImplementation(m),
				    __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_lsd_done);
				say("hakios: sb13: [%s] swizzled -[MIInstallerClient delegateMessageDeliveryCompleteWithError:]\n",
				    proc_name);
			}
		}
	}

	if (want_lsd && __atomic_load_n(&lsd_reg_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("LSBundleRecordBuilder");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls,
			    sel_registerName("registerBundleRecord:error:"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&lsd_reg_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_lsd_reg,
				    (reg_record_fn)method_getImplementation(m),
				    __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_lsd_reg);
				say("hakios: sb13: [%s] swizzled -[LSBundleRecordBuilder registerBundleRecord:error:]\n",
				    proc_name);
			}
		}
	}

	if (want_installd) {
		Class gcls = objc_getClass("MILaunchServicesDatabaseGatherer");

		if (gcls != Nil) {
			if (__atomic_load_n(&id_scan1_done, __ATOMIC_ACQUIRE) == 0) {
				Method m = class_getInstanceMethod(gcls,
				    sel_registerName("_scanBundle:inBundleContainer:withError:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&id_scan1_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_scan_bundle,
					    (scan_bundle_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_id_scan_bundle);
				}
			}
			if (__atomic_load_n(&id_scan2_done, __ATOMIC_ACQUIRE) == 0) {
				Method m = class_getInstanceMethod(gcls,
				    sel_registerName("scanExecutableBundle:inContainer:withError:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&id_scan2_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_scan_exec,
					    (scan_bundle_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_id_scan_exec);
				}
			}
			if (__atomic_load_n(&id_erroc_done, __ATOMIC_ACQUIRE) == 0) {
				Method m = class_getInstanceMethod(gcls,
				    sel_registerName("errorOccurred:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&id_erroc_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_err_occurred,
					    (err_occ_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_id_err_occurred);
				}
			}
			if (__atomic_load_n(&id_gather_done, __ATOMIC_ACQUIRE) == 0) {
				Method m = class_getInstanceMethod(gcls,
				    sel_registerName("performGatherWithError:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&id_gather_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_perform_gather,
					    (perform_gather_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_id_perform_gather);
				}
			}
		}

		if (__atomic_load_n(&id_lsdict_done, __ATOMIC_ACQUIRE) == 0) {
			Class icls = objc_getClass("MIInstalledInfoGatherer");

			if (icls != Nil) {
				Method m = class_getInstanceMethod(icls,
				    sel_registerName("launchServicesDictionaryWithError:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&id_lsdict_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_ls_dict,
					    (ls_dict_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_id_ls_dict);
				}
			}
		}

		if (__atomic_load_n(&id_enum_done, __ATOMIC_ACQUIRE) == 0) {
			Class ccls = objc_getClass("MIClientConnection");

			if (ccls != Nil) {
				Method m = class_getInstanceMethod(ccls,
				    sel_registerName("enumerateInstalledAppsWithOptions:completion:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&id_enum_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_enum_apps,
					    (enum_apps_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_id_enum_apps);
				}
			}
		}

		if (__atomic_load_n(&fs_dir_done, __ATOMIC_ACQUIRE) == 0 ||
		    __atomic_load_n(&fs_perf_done, __ATOMIC_ACQUIRE) == 0) {
			Class fcls = objc_getClass("MIFilesystemScanner");

			if (fcls != Nil) {
				if (__atomic_load_n(&fs_dir_done, __ATOMIC_ACQUIRE) == 0) {
					Method m = class_getInstanceMethod(fcls,
					    sel_registerName("_scanAppsDirectory:withError:"));
					int expected = 0;

					if (m != NULL &&
					    __atomic_compare_exchange_n(&fs_dir_done, &expected, 1, false,
					    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
						__atomic_store_n(&orig_fs_scan_dir,
						    (fs_scan_dir_fn)method_getImplementation(m),
						    __ATOMIC_RELEASE);
						method_setImplementation(m, (IMP)hk_fs_scan_dir);
					}
				}
				if (__atomic_load_n(&fs_perf_done, __ATOMIC_ACQUIRE) == 0) {
					Method m = class_getInstanceMethod(fcls,
					    sel_registerName("performScanWithError:"));
					int expected = 0;

					if (m != NULL &&
					    __atomic_compare_exchange_n(&fs_perf_done, &expected, 1, false,
					    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
						__atomic_store_n(&orig_fs_perf_scan,
						    (fs_perf_scan_fn)method_getImplementation(m),
						    __ATOMIC_RELEASE);
						method_setImplementation(m, (IMP)hk_fs_perf_scan);
					}
				}
			}
		}

		if (__atomic_load_n(&b4u_done, __ATOMIC_ACQUIRE) == 0) {
			Class bcls = objc_getClass("MIExecutableBundle");

			if (bcls != Nil) {
				Method m = class_getClassMethod(bcls,
				    sel_registerName("bundleForURL:error:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&b4u_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_bundle_for_url,
					    (bundle_for_url_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_bundle_for_url);
				}
			}
		}

		if (__atomic_load_n(&rescan_sys_done, __ATOMIC_ACQUIRE) == 0) {
			Class dcls = objc_getClass("MIDaemonConfiguration");

			if (dcls == Nil) {
				dcls = objc_getClass("MIGlobalConfiguration");
			}
			if (dcls != Nil) {
				Method m = class_getInstanceMethod(dcls,
				    sel_registerName("reScanSystemApps"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&rescan_sys_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					const char *enc = method_getTypeEncoding(m);

					__atomic_store_n(&orig_rescan_sys,
					    (void_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_rescan_sys_apps);
					say("hakios: sb13: [%s] swizzled -[%s reScanSystemApps] enc=[%s] (log-only)\n",
					    proc_name, class_getName(dcls), enc != NULL ? enc : "?");
				}
			}
		}

		if (__atomic_load_n(&rp_done, __ATOMIC_ACQUIRE) == 0) {
			Class fmcls = objc_getClass("MIFileManager");

			if (fmcls != Nil) {
				Method m = class_getInstanceMethod(fmcls,
				    sel_registerName("realPathForURL:ifChildOfURL:"));
				int expected = 0;

				if (m != NULL &&
				    __atomic_compare_exchange_n(&rp_done, &expected, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&orig_real_path_if_child,
					    (real_path_fn)method_getImplementation(m),
					    __ATOMIC_RELEASE);
					method_setImplementation(m, (IMP)hk_real_path_if_child);
					say("hakios: sb13: [%s] swizzled -[MIFileManager realPathForURL:ifChildOfURL:]\n",
					    proc_name);
				}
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
apply_ax_overrides(__unused void *ctx)
{
	typedef BOOL (*ax_bool_fn)(void);
	ax_bool_fn rt_fn = (ax_bool_fn)dlsym(RTLD_DEFAULT,
	    "UIAccessibilityIsReduceTransparencyEnabled");
	ax_bool_fn rm_fn = (ax_bool_fn)dlsym(RTLD_DEFAULT,
	    "UIAccessibilityIsReduceMotionEnabled");
	BOOL rt_before = rt_fn != NULL ? rt_fn() : NO;
	BOOL rm_before = rm_fn != NULL ? rm_fn() : NO;
	Class ax_cls = objc_getClass("AccessibilitySupportOverrides");
	Class num_cls = objc_getClass("NSNumber");
	BOOL applied = NO;

	if (ax_cls != Nil && num_cls != Nil) {
		id shared = ((id (*)(id, SEL))objc_msgSend)(
		    (id)ax_cls, sel_registerName("shared"));
		id yes = ((id (*)(id, SEL, BOOL))objc_msgSend)(
		    (id)num_cls, sel_registerName("numberWithBool:"), YES);

		if (shared != nil && yes != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(
			    shared, sel_registerName("setReduceTransparency:"), yes);
			((void (*)(id, SEL, id))objc_msgSend)(
			    shared, sel_registerName("setReduceMotion:"), yes);
			applied = YES;
		}
	}
	BOOL rt_after = rt_fn != NULL ? rt_fn() : NO;
	BOOL rm_after = rm_fn != NULL ? rm_fn() : NO;

	say("hakios: sb13: [%s] ax overrides applied=%s "
	    "reduceTransparency(%d->%d) reduceMotion(%d->%d) syms(%d,%d)\n",
	    proc_name, applied ? "YES" : "NO",
	    rt_before ? 1 : 0, rt_after ? 1 : 0,
	    rm_before ? 1 : 0, rm_after ? 1 : 0,
	    rt_fn != NULL ? 1 : 0, rm_fn != NULL ? 1 : 0);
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
	want_installd = (name != NULL && strcmp(name, "installd") == 0);
	say("hakios: sb13: loaded into %s (pid %d)\n", proc_name, getpid());
	install_hooks();
	if (!all_hooks_done()) {
		_dyld_register_func_for_add_image(on_add_image);
	}
	if (pthread_create(&thread, NULL, status_thread, NULL) == 0) {
		pthread_detach(thread);
	}
	if (want_sb) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, apply_ax_overrides);
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 90LL * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(intptr_t)90, log_sb_snapshot);
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 150LL * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(intptr_t)150, log_sb_snapshot);
	}
}
