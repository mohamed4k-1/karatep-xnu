/*
 * libhakios-touch.dylib: minimal HID touch and virtual button injector for
 * plain-arm64 iOS 13.7 backboardd on karatep (MSM8937).
 *
 * Adapted from userland/userland/src/inject26.c's pure IOKit virtual-service
 * path with zero hardcoded shared-cache addresses and no ptrauth/iOS 26 hooks.
 * Reads /dev/hakios-touch samples from board/ft5x06.c and posts digitizer
 * events into backboardd's HID event system.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "board/input.h"

typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type,
	    CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key,
	    CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type,
	    IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service,
	    CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type,
    CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client,
    dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client,
    CFDictionaryRef attributes, const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer,
    uint32_t index, uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z,
    double tip_pressure, double barrel_pressure, double twist, Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index,
    uint32_t identity, uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist,
    Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page,
    uint32_t usage, Boolean down, uint32_t options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

#define HID_CLIENT_RATE_CONTROLLED      3
#define HID_CLIENT_SIMPLE               4
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_POWER                 0x30
#define HID_USAGE_MENU                  0x40
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea

#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_FROM_EDGE_TIP         0x800
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019

#define MAX_FINGERS                     10

/* Edge strips matching inject.c for home-indicator / screen-edge recognizers. */
#define EDGE_SIDE                       (16.0 / 375)
#define EDGE_TOP                        (16.0 / 812)
#define EDGE_BOTTOM                     (34.0 / 812)

/*
 * TouchDetectionMode low byte: 1 = active, 0xfe = wake-on-tap, 0xff = off.
 * karatep has no buttons-pmic driver, so treat both 0xfe and 0xff as
 * wake-capable and synthesize a virtual lock-button press on tap.
 */
#define TOUCH_MODE_WAKE                 0xfe
#define TOUCH_MODE_OFF                  0xff

static struct {
	bool touching;
	bool edge;
	double x;
	double y;
} fingers[MAX_FINGERS];

static volatile int touch_mode;
static uint32_t buttons_held;

struct service {
	CFMutableDictionaryRef properties;
	volatile bool opened;
};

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

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service,
    CFStringRef key)
{
	static CFMutableSetRef asked;
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	if (asked == NULL) {
		asked = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (value == NULL && asked != NULL && !CFSetContainsValue(asked, key) && CFSetGetCount(asked) < 40) {
		char name[96] = "?";

		CFSetAddValue(asked, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		say("hakios: input: asked for missing property \"%s\"\n", name);
	}
	return value ? CFRetain(value) : NULL;
}

static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service,
    CFStringRef key, CFTypeRef value)
{
	static CFMutableSetRef told;

	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		((struct service *)refcon)->opened = true;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("TouchDetectionMode")) &&
	    CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		CFNumberGetValue(value, kCFNumberIntType, &mode);
		if (mode != touch_mode) {
			say("hakios: input: touch detection mode %#x\n", mode);
		}
		touch_mode = mode;
	}
	if (told == NULL) {
		told = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (key != NULL && told != NULL && !CFSetContainsValue(told, key) && CFSetGetCount(told) < 24) {
		char name[96] = "?", text[128] = "?";
		CFStringRef desc;

		CFSetAddValue(told, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		desc = value ? CFCopyDescription(value) : NULL;
		if (desc != NULL) {
			CFStringGetCString(desc, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(desc);
		}
		say("hakios: input: server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2,
	.notification = service_notification,
	.setProperty = service_set_property,
	.copyProperty = service_copy_property,
};

static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display)
{
	struct service *made = calloc(1, sizeof(*made));
	CFMutableDictionaryRef properties;
	CFMutableDictionaryRef pair;
	CFStringRef name;
	CFNumberRef page_number, usage_number, zero;
	CFArrayRef pairs;
	IOHIDServiceClientRef service = NULL;

	if (made == NULL) {
		return NULL;
	}
	properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	page_number = number(page);
	usage_number = number(usage);
	zero = number(0);

	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("HakiOS"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
	}
	CFRelease(name);
	CFRelease(page_number);
	CFRelease(usage_number);
	CFRelease(zero);
	CFRelease(pairs);
	CFRelease(pair);
	made->properties = properties;

	/* Retry until backboardd opens the service (server startup race). */
	for (int attempt = 1; attempt <= 20; attempt++) {
		made->opened = false;
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks,
		    NULL, made);
		if (service == NULL) {
			break;
		}
		for (int tenths = 0; tenths < 20 && !made->opened; tenths++) {
			usleep(100000);
		}
		if (made->opened) {
			break;
		}
		say("hakios: input: \"%s\" not opened yet (attempt %d), retrying\n", product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	return service;
}

static void
send_touch(IOHIDServiceClientRef screen, const struct hakios_touch *t)
{
	uint32_t change = t->type == HAKIOS_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	uint32_t hand_mask;
	IOHIDEventRef hand, finger;
	bool any = false, any_edge = false;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS || (t->type != HAKIOS_TOUCH_DOWN && !fingers[f].touching)) {
		return;
	}
	fingers[f].touching = t->type != HAKIOS_TOUCH_UP;
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (t->type == HAKIOS_TOUCH_DOWN) {
		fingers[f].edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1.0 - EDGE_SIDE ||
		    fingers[f].y < EDGE_TOP || fingers[f].y > 1.0 - EDGE_BOTTOM;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (fingers[i].touching) {
			any = true;
			any_edge |= fingers[i].edge;
		} else if (i == f) {
			any_edge |= fingers[i].edge;
		}
	}

	hand_mask = (change & ~DIGITIZER_RANGE) | (any_edge ? DIGITIZER_FROM_EDGE_TIP : 0);
	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, hand_mask, 0,
	    fingers[f].x, fingers[f].y, 0, 0, 0, 0, any, any, 0);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		uint32_t fmask;

		if (!fingers[i].touching && i != f) {
			continue;
		}
		fmask = (i == f ? change : 0) | (fingers[i].edge ? DIGITIZER_FROM_EDGE_TIP : 0);
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2, fmask,
		    fingers[i].x, fingers[i].y, 0, fingers[i].touching ? 1.0 : 0.0, 0,
		    fingers[i].touching, fingers[i].touching, 0);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
	IOHIDVirtualServiceClientDispatchEvent(screen, hand);
	CFRelease(hand);
}

static void
send_button(IOHIDServiceClientRef buttons, const struct hakios_touch *t)
{
	uint32_t usage = t->finger == HAKIOS_BUTTON_LOCK ? HID_USAGE_POWER :
	    t->finger == HAKIOS_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == HAKIOS_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP :
	    t->finger == HAKIOS_BUTTON_VOLUME_DOWN ? HID_USAGE_VOLUME_DOWN : 0;
	IOHIDEventRef event;

	if (usage == 0) {
		return;
	}
	if (t->type == HAKIOS_BUTTON_DOWN) {
		buttons_held |= 1u << t->finger;
	} else {
		buttons_held &= ~(1u << t->finger);
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage,
	    t->type == HAKIOS_BUTTON_DOWN, 0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(buttons, event);
	CFRelease(event);
}

static void
release_all(IOHIDServiceClientRef screen, IOHIDServiceClientRef buttons)
{
	struct hakios_touch t = { .time = mach_absolute_time() };
	uint32_t held = buttons_held;

	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (fingers[i].touching) {
			t.type = HAKIOS_TOUCH_UP;
			t.finger = i;
			t.x = (uint32_t)(fingers[i].x * 65535 + 0.5);
			t.y = (uint32_t)(fingers[i].y * 65535 + 0.5);
			send_touch(screen, &t);
		}
	}
	t.type = HAKIOS_BUTTON_UP;
	t.x = t.y = 0;
	for (uint32_t b = 0; buttons != NULL && b < 32; b++) {
		if (held & (1u << b)) {
			t.finger = b;
			send_button(buttons, &t);
		}
	}
}

static int
open_touch_device(void)
{
	int device;
	bool said = false;

	while ((device = open(HAKIOS_TOUCH_DEVICE, O_RDONLY)) < 0 && (errno == EBUSY || errno == EINTR)) {
		if (errno == EBUSY && !said) {
			say("hakios: input: %s busy, waiting\n", HAKIOS_TOUCH_DEVICE);
			said = true;
		}
		sleep(1);
	}
	if (device < 0) {
		say("hakios: input: open %s failed: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
	} else if (said) {
		say("hakios: input: %s opened\n", HAKIOS_TOUCH_DEVICE);
	}
	return device;
}

static void *
input_thread(__unused void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	static struct hakios_touch batch[64];
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL;
	unsigned move_logs = 0, event_logs = 0;
	uint32_t waking = 0;
	int device;

	pthread_setname_np("hakios input");
	device = open_touch_device();
	if (device < 0) {
		return NULL;
	}
	sleep(3);
	for (unsigned i = 0; screen == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			say("hakios: input: no HID client of type %d\n", types[i]);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client,
		    dispatch_queue_create("hakios.input",
		    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
		    QOS_CLASS_USER_INTERACTIVE, 0)));
		screen = make_service(client, "HakiOS touch screen", HID_PAGE_DIGITIZER,
		    HID_USAGE_TOUCH_SCREEN, true);
		if (screen == NULL) {
			say("hakios: input: HID client type %d failed to create touch service\n", types[i]);
		}
	}
	if (screen != NULL) {
		buttons = make_service(client, "HakiOS buttons", HID_PAGE_CONSUMER,
		    HID_USAGE_CONSUMER_CONTROL, false);
	}
	say("hakios: input: touch service %p, buttons %p\n", (void *)screen, (void *)buttons);
	if (screen == NULL) {
		close(device);
		return NULL;
	}

	for (;;) {
		ssize_t got = read(device, batch, sizeof(batch));

		if (got < (ssize_t)sizeof(batch[0]) || got % (ssize_t)sizeof(batch[0]) != 0) {
			if (got < 0 && errno == EINTR) {
				continue;
			}
			say("hakios: input: read error (%s), reopening\n",
			    got < 0 ? strerror(errno) : "short sample");
			release_all(screen, buttons);
			waking = 0;
			close(device);
			sleep(1);
			if ((device = open_touch_device()) < 0) {
				return NULL;
			}
			continue;
		}

		const unsigned n = (unsigned)((size_t)got / sizeof(batch[0]));

		for (unsigned k = 0; k < n; k++) {
			struct hakios_touch t = batch[k];
			bool stale = false;

			if (t.type == HAKIOS_TOUCH_MOVE) {
				for (unsigned j = k + 1; j < n; j++) {
					if (batch[j].type <= HAKIOS_TOUCH_UP && batch[j].finger == t.finger) {
						stale = batch[j].type == HAKIOS_TOUCH_MOVE;
						break;
					}
				}
				if (stale) {
					continue;
				}
			}
			if (t.type == HAKIOS_TOUCH_DOWN || t.type == HAKIOS_TOUCH_UP) {
				if (event_logs++ < 80) {
					say("hakios: input: %s f%u at %u,%u (%.0f%% %.0f%%) mode=%#x\n",
					    t.type == HAKIOS_TOUCH_DOWN ? "DOWN" : "UP  ", t.finger,
					    t.x, t.y, t.x * 100.0 / 65535, t.y * 100.0 / 65535, touch_mode);
				}
			} else if (t.type == HAKIOS_TOUCH_MOVE && move_logs++ < 4) {
				say("hakios: input: move f%u at %u,%u (%.0f%% %.0f%%)\n",
				    t.finger, t.x, t.y, t.x * 100.0 / 65535, t.y * 100.0 / 65535);
			}

			int mode_lo = touch_mode & 0xff;

			if (t.type > HAKIOS_TOUCH_UP) {
				if (buttons != NULL) {
					send_button(buttons, &t);
				}
			} else if (t.type == HAKIOS_TOUCH_DOWN &&
			    (mode_lo == TOUCH_MODE_WAKE || mode_lo == TOUCH_MODE_OFF) && buttons != NULL) {
				struct hakios_touch press = {
					.time = t.time,
					.type = HAKIOS_BUTTON_DOWN,
					.finger = HAKIOS_BUTTON_LOCK,
				};

				say("hakios: input: wake via virtual lock button (mode=%#x)\n", touch_mode);
				send_button(buttons, &press);
				press.type = HAKIOS_BUTTON_UP;
				send_button(buttons, &press);
				waking |= 1u << (t.finger & 31);
			} else if (waking & (1u << (t.finger & 31))) {
				if (t.type == HAKIOS_TOUCH_UP) {
					waking &= ~(1u << (t.finger & 31));
				}
			} else {
				send_touch(screen, &t);
			}
		}
	}
}

/*
 * On iOS 13.7 without an IOAcceleratorES / Metal device, QuartzCore's
 * com.apple.coreanimation.asynchronous idle teardown (QuartzCore+0x2f2b0)
 * calls QuartzCore+0x2f2fc -> MTLCreateSystemDefaultDevice(), gets NULL, and
 * immediately dereferences it at QuartzCore+0x2f2c4 (unslid 0x186e832c4).
 * Every other caller in QuartzCore checks for NULL. Replace the 5-word call
 * sequence (20 bytes) with an indirect call to quartzcore_async_purge_if_ctx()
 * that checks ctx and *ctx before invoking vtable offset 184 (0xb8) with 0,
 * then branches to QuartzCore+0x2f2d8 (timer cleanup).
 */
#define QC_IMAGE_PATH                   "/System/Library/Frameworks/QuartzCore.framework/QuartzCore"
#define QC_ASYNC_NULL_DEREF_OFF         0x2f2c4UL       /* unslid 0x186e832c4 */

static void
quartzcore_async_purge_if_ctx(void *ctx)
{
	void *renderer;
	uintptr_t *vtable;
	void (*fn)(void *, int);

	if (ctx == NULL) {
		return;
	}
	renderer = *(void **)ctx;
	if (renderer == NULL) {
		return;
	}
	vtable = *(uintptr_t **)renderer;
	if (vtable == NULL) {
		return;
	}
	fn = (void (*)(void *, int))vtable[184 / sizeof(uintptr_t)];
	if (fn != NULL) {
		fn(renderer, 0);
	}
}

static void
quartzcore_async_null_fix(const struct mach_header *mh, __unused intptr_t slide)
{
	static const uint32_t was[5] = {
		0xf9400000,     /* ldr  x0, [x0] */
		0xf9400008,     /* ldr  x8, [x0] */
		0xf9405d08,     /* ldr  x8, [x8, #184] */
		0x52800001,     /* mov  w1, #0 */
		0xd63f0100,     /* blr  x8 */
	};
	static bool checked;
	uint32_t now[5];
	uint64_t target = (uint64_t)(uintptr_t)&quartzcore_async_purge_if_ctx;
	uint32_t count;
	bool is_qc = false;
	uint32_t *at;
	vm_address_t page;
	vm_size_t len;
	kern_return_t kr;

	if (checked || mh == NULL) {
		return;
	}
	count = _dyld_image_count();
	for (uint32_t i = 0; i < count; i++) {
		if (_dyld_get_image_header(i) == mh) {
			const char *path = _dyld_get_image_name(i);

			is_qc = (path != NULL && strcmp(path, QC_IMAGE_PATH) == 0);
			break;
		}
	}
	if (!is_qc) {
		return;
	}
	checked = true;

	now[0] = 0x58000070;    /* ldr  x16, #12 */
	now[1] = 0xd63f0200;    /* blr  x16 */
	now[2] = 0x14000003;    /* b    #12 (-> QuartzCore+0x2f2d8) */
	memcpy(&now[3], &target, sizeof(target));

	at = (uint32_t *)((uintptr_t)mh + QC_ASYNC_NULL_DEREF_OFF);
	if (memcmp(at, now, sizeof(now)) == 0) {
		say("hakios: input: QuartzCore+0x2f2c4 NULL guard already installed\n");
		return;
	}
	if (memcmp(at, was, sizeof(was)) != 0) {
		say("hakios: input: QuartzCore+0x2f2c4 mismatch (%#x %#x), left alone\n", at[0], at[1]);
		return;
	}
	page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	len = (vm_size_t)((((uintptr_t)at + sizeof(was) + vm_page_size - 1) &
	    ~(vm_address_t)(vm_page_size - 1)) - page);
	kr = vm_protect(mach_task_self(), page, len, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("hakios: input: QuartzCore+0x2f2c4 vm_protect(RW) failed: %#x\n", kr);
		return;
	}
	memcpy(at, now, sizeof(now));
	kr = vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, sizeof(now));
	say("hakios: input: QuartzCore+0x2f2c4 NULL guard installed (rx_kr=%#x)\n", kr);
}

__attribute__((constructor))
static void
hakios_touch_init(void)
{
	const char *name = getprogname();
	pthread_t thread;

	say("hakios: input: loaded into %s (pid %d)\n", name ? name : "?", getpid());
	if (name == NULL || strcmp(name, "backboardd") != 0) {
		return;
	}
	_dyld_register_func_for_add_image(quartzcore_async_null_fix);
	if (pthread_create(&thread, NULL, input_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}
