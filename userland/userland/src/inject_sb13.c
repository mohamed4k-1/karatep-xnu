/*
 * libhakios-sb13.dylib: minimal IconServices and SpringBoard wallpaper
 * compatibility shims for plain-arm64 iOS 13.7 on karatep (MSM8937).
 *
 * Under cigl_stub=1, CoreImage GL contexts return nil. IconServices drops icon
 * layers whenever -[ISCompositor canUseCoreImage] is YES because
 * createCGImage:fromRect: returns NULL; forcing NO selects the CoreGraphics
 * drawLayer:resourceProvider:inContext: fallback directly.
 *
 * /Library/Wallpaper/DefaultWallpapers.plist also lacks an iPhone10,6 entry,
 * so SpringBoardFoundation falls back to blackColor. Replacing that color on
 * the returned SBFWallpaperConfiguration gives a visible non-black background
 * without needing HEIC decoding.
 */
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef id (*fallback_fn)(id, SEL, long);
typedef id (*color_rgba_fn)(Class, SEL, double, double, double, double);
typedef void (*set_color_fn)(id, SEL, id);
typedef BOOL (*responds_fn)(id, SEL, SEL);

static bool want_wall;
static int icons_done;
static int wall_done;
static int icons_called;
static int wall_called;
static fallback_fn orig_fallback;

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

static BOOL
hk_canUseCoreImage(id self, SEL _cmd)
{
	if (__atomic_exchange_n(&icons_called, 1, __ATOMIC_RELAXED) == 0) {
		say("hakios: sb13: -[ISCompositor canUseCoreImage] called -> NO\n");
	}
	return NO;
}

static id
hk_fallback_wallpaper(id self, SEL _cmd, long variant)
{
	fallback_fn orig = __atomic_load_n(&orig_fallback, __ATOMIC_ACQUIRE);
	id cfg = orig != NULL ? orig(self, _cmd, variant) : nil;

	if (cfg != nil) {
		Class color_cls = objc_getClass("UIColor");
		SEL rgba_sel = sel_registerName("colorWithRed:green:blue:alpha:");
		SEL set_sel = sel_registerName("setWallpaperColor:");
		SEL resp_sel = sel_registerName("respondsToSelector:");

		if (color_cls != Nil &&
		    class_getClassMethod(color_cls, rgba_sel) != NULL &&
		    ((responds_fn)objc_msgSend)(cfg, resp_sel, set_sel)) {
			id color = ((color_rgba_fn)objc_msgSend)(color_cls, rgba_sel,
			    0.08, 0.20, 0.42, 1.0);

			if (color != nil) {
				((set_color_fn)objc_msgSend)(cfg, set_sel, color);
				if (__atomic_exchange_n(&wall_called, 1, __ATOMIC_RELAXED) == 0) {
					say("hakios: sb13: fallback wallpaper variant %ld -> slate blue\n",
					    variant);
				}
			}
		}
	}
	return cfg;
}

static void
install_hooks(void)
{
	if (__atomic_load_n(&icons_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("ISCompositor");

		if (cls != Nil) {
			Method m = class_getInstanceMethod(cls, sel_registerName("canUseCoreImage"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&icons_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				method_setImplementation(m, (IMP)hk_canUseCoreImage);
				say("hakios: sb13: swizzled -[ISCompositor canUseCoreImage] -> NO\n");
			}
		}
	}

	if (want_wall && __atomic_load_n(&wall_done, __ATOMIC_ACQUIRE) == 0) {
		Class cls = objc_getClass("SBFWallpaperConfigurationManager");

		if (cls != Nil) {
			/* iOS 13.7 spells the selector with "Varient". */
			Method m = class_getInstanceMethod(cls,
			    sel_registerName("fallbackWallpaperConfigurationForVarient:"));
			int expected = 0;

			if (m != NULL &&
			    __atomic_compare_exchange_n(&wall_done, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&orig_fallback,
				    (fallback_fn)method_getImplementation(m), __ATOMIC_RELEASE);
				method_setImplementation(m, (IMP)hk_fallback_wallpaper);
				say("hakios: sb13: swizzled "
				    "-[SBFWallpaperConfigurationManager "
				    "fallbackWallpaperConfigurationForVarient:] -> slate blue\n");
			}
		}
	}
}

static void
on_add_image(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	if (__atomic_load_n(&icons_done, __ATOMIC_ACQUIRE) != 0 &&
	    (!want_wall || __atomic_load_n(&wall_done, __ATOMIC_ACQUIRE) != 0)) {
		return;
	}
	install_hooks();
}

__attribute__((constructor))
static void
hakios_sb13_init(void)
{
	const char *name = getprogname();

	want_wall = (name != NULL && strcmp(name, "SpringBoard") == 0);
	say("hakios: sb13: loaded into %s (pid %d)\n", name ? name : "?", getpid());
	install_hooks();
	if (__atomic_load_n(&icons_done, __ATOMIC_ACQUIRE) == 0 ||
	    (want_wall && __atomic_load_n(&wall_done, __ATOMIC_ACQUIRE) == 0)) {
		_dyld_register_func_for_add_image(on_add_image);
	}
}
