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
typedef id (*alloc_fn)(Class, SEL);
typedef id (*init_wall_fn)(id, SEL, long, long);
typedef id (*autorelease_fn)(id, SEL);
typedef id (*color_rgba_fn)(Class, SEL, double, double, double, double);
typedef void (*set_color_fn)(id, SEL, id);
typedef long (*get_long_fn)(id, SEL);
typedef unsigned long (*get_ulong_fn)(id, SEL);
typedef id (*get_id_fn)(id, SEL);
typedef id (*cls_get_id_fn)(Class, SEL);
typedef id (*str_utf8_fn)(Class, SEL, const char *);
typedef id (*file_url_fn)(Class, SEL, id, BOOL);
typedef BOOL (*responds_fn)(id, SEL, SEL);

static const char *proc_name = "?";
static bool want_sb;
static bool want_icons;
static bool want_mi;
static int icons_done;
static int mi_done;
static int wall_done;
static int wall_cfg_done;
static int scene_done;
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
	char line[256];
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
		say("hakios: sb13: [%s t=%ds] pid=%d hooks(ic=%d mi=%d wf=%d wc=%d sc=%d) "
		    "ci_hits=%d mi_hits=%d scene_nil=%d\n",
		    proc_name, elapsed, getpid(),
		    __atomic_load_n(&icons_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&mi_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&wall_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&wall_cfg_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&scene_done, __ATOMIC_RELAXED),
		    __atomic_load_n(&icons_hits, __ATOMIC_RELAXED),
		    __atomic_load_n(&mi_hits, __ATOMIC_RELAXED),
		    __atomic_load_n(&scene_nil_hits, __ATOMIC_RELAXED));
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
