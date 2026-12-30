/*
 * libdarwin-capture.dylib: inside cameracaptured, iOS 27's camera daemon, the flashlight.
 *
 * iOS 27 has no mediaserverd: the capture stack (CMCapture) runs in cameracaptured, and so does the
 * flashlight's server (com.apple.coremedia.flashlight). Control Center's button and AVFlashlight reach
 * it through FigFlashlightRemote; the server makes a FigFlashlightLocal for each client, which asks
 * the capture stack's device vendor (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the
 * back camera's device and stream and sets the stream's "TorchLevel" (0 to 1). There is no camera of
 * Apple's here: no vendor, no device, and the flashlight is never available.
 *
 * Where the kernel has a flashlight (boot-arg torch=3, bsd/dev/board/torch.c: /dev/darwin-torch takes a
 * level of 0 to 1000), each FigFlashlightLocal is given a device and a stream of ours
 * (-_createDeviceAndStream), whose "TorchLevel" goes to the kernel; it says it is available
 * (-isAvailable, and in the "FlashlightAvailable" notification a client is sent as it connects),
 * and the capture stack's thermal monitor does not take the level down
 * (-[FigCaptureThermalMonitor maxTorchLevel] 1, -[FigFlashlightLocal isOverheated] NO): the kernel's
 * driver guards the light itself -- Android's current at most, a time limit, the module's fault and
 * temperature flags, the PMIC's and the battery's temperature. Everything else of FigFlashlightLocal is
 * Apple's: the levels, the notifications its clients get, the power-off.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so. Where there is no /dev/darwin-torch nothing is changed. Messages the capture stack
 * sends our device or stream that they do not have are answered with 0 and named once in the log.
 *
 * The camera (only where the kernel has one: cam=5, /dev/darwin-camera): the capture stack's device vendor
 * is made with the create function of our capture device (components/camera/src/camera_device.c, its formats N104's
 * with DARWIN_IOS27) in place of the one iOS looks for among the iPhones' ISP drivers in IOKit
 * (FigCaptureGetCaptureDeviceCreateFunction, which finds none here and fails after 8 s): the factory
 * +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:] is given it when it
 * is given none. What the capture graph asks of hardware this phone has none of is refused or passed by,
 * as on 16.5 (see each below): video stabilization, the microphone of a capture session, the photograph's
 * SIS bracket and noise reduction -- and on iOS 27 its unified bracketing (NRF), its HDR and its packed 10-bit
 * buffers, which leave the photograph the pipeline 16.5 had; and the software HEVC encoder is registered for HEIC
 * photographs.
 *
 * iOS 18 has cameracaptured too, but its flashlight is still 16.5's C code (FigFlashlightCreate; there is no class
 * FigFlashlightLocal): it asks +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] for its device and stream. That
 * code, and only that, known by where it calls from, gets a vendor of ours (flashlight_init_c() below).
 *
 * (iOS 16.5 did all this in mediaserverd, by the addresses of the code it replaced:
 * userland/userland/src/inject_media.c.)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static int torch = -1;                  /* /dev/darwin-torch */
static Class device_class, stream_class;
static Ivar device_ivar, stream_ivar;
static unsigned level_said;

static void
say(const char *format, ...) __printflike(1, 2);
static void preview_path(void);

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (n > 0) {
		write(2, line, (size_t)n);
	}
}

/* a method's type encoding without the offsets ("B16@0:8" -> "B@:") */
static bool
types_are(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 2 < sizeof(out); t++) {
		if (*t == '{') {                /* a structure by its braces only: "^{opaqueCMSampleBuffer=}" -> "^{}" */
			int depth = 1;

			out[n++] = '{';
			while (depth > 0 && t[1] != '\0') {
				t++;
				depth += *t == '{' ? 1 : *t == '}' ? -1 : 0;
			}
			out[n++] = '}';
		} else if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

static void
torch_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || level_said < 40) {
		level_said++;
		say("darwin: cameracaptured: the flashlight at %u of 1000%s\n", level,
		    written == (ssize_t)sizeof(level) ? "" : " (NOT TAKEN by /dev/darwin-torch)");
	}
}

/* ---- our device and stream ------------------------------------------------------------------------ */

/* the stream's -supportedProperties: none of the optional ones FigFlashlightLocal sets up */
static id
stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		torch_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/* anything else asked of our device or stream: 0, and its name once */
static long
answer_zero(id self, SEL selector)
{
	static char said[16][96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	const char *name = sel_getName(selector);
	bool known = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count && !known; i++) {
		known = strncmp(said[i], name, sizeof(said[i]) - 1) == 0;
	}
	if (!known && count < 16) {
		strlcpy(said[count++], name, sizeof(said[0]));
		say("darwin: cameracaptured: the flashlight's %s was asked -%s: answered 0\n", class_getName(object_getClass(self)), name);
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* +resolveInstanceMethod: of our classes: every selector they lack answers 0 (answer_zero) */
static BOOL
resolve(Class cls, __unused SEL cmd, SEL selector)
{
	return class_addMethod(cls, selector, (IMP)answer_zero, "q@:");
}

static Class
make_class(const char *name, bool stream)
{
	Class made = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	if (made == NULL) {
		return objc_getClass(name);
	}
	if (stream) {
		class_addMethod(made, sel_registerName("supportedProperties"), (IMP)stream_properties, "@@:");
		class_addMethod(made, sel_registerName("setProperty:value:"), (IMP)stream_set, "i@:@@");
	}
	class_addMethod(object_getClass((id)made), sel_registerName("resolveInstanceMethod:"), (IMP)resolve, "B@::");
	objc_registerClassPair(made);
	return made;
}

/* ---- FigFlashlightLocal --------------------------------------------------------------------------- */

typedef int (*int_fn)(id, SEL);
static int_fn original_create;

/* -[FigFlashlightLocal _createDeviceAndStream]: ours, set where Apple's would be */
static int
create_device_and_stream(id self, SEL selector)
{
	id device, stream;

	if (torch < 0) {
		return original_create(self, selector);
	}
	device = class_createInstance(device_class, 0);
	stream = class_createInstance(stream_class, 0);
	/*
	 * Retained there as Apple's own would be: object_setIvar() stores without retaining where the runtime
	 * does not know the ivar to be strong -- it did not here -- and the release below then freed our stream
	 * under FigFlashlightLocal: cameracaptured died in objc_msgSend at its first message to it (far 0x10, the
	 * freed object's class zeroed).
	 */
	object_setIvarWithStrongDefault(self, device_ivar, device);
	object_setIvarWithStrongDefault(self, stream_ivar, stream);
	((void (*)(id, SEL))objc_msgSend)(device, sel_registerName("release"));
	((void (*)(id, SEL))objc_msgSend)(stream, sel_registerName("release"));
	say("darwin: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return 0;
}

static BOOL
is_available(__unused id self, __unused SEL selector)
{
	return YES;
}

/*
 * What a client is told of the flashlight's availability, as it connects (-[FigFlashlightLocal notifyForCurrentState])
 * and as the capture devices come and go (-_handleDeviceAvailabilityChangedNotification:): not -isAvailable, which
 * answers a client that asks, but -[BWFigCaptureDeviceVendor isActiveDefaultDeviceAvailableToFlashlight:] of the
 * camera's device vendor -- none without the camera (cam=5), and a message to nil is NO. SpringBoard, which takes the
 * flashlight's state from what it is told, was told "not available", and the lock screen's flashlight button stayed
 * off (29.11: "FlashlightAvailable = 0" to SpringBoard while -isAvailable said yes). The flashlight is the kernel's: in
 * that notification it is available, as -isAvailable says; the others go as Apple's code posts them.
 */
typedef void (*post_fn)(id, SEL, CFStringRef, id);
static post_fn original_post;

static void
post_notification(id self, SEL selector, CFStringRef name, id value)
{
	if (name != NULL && CFStringCompare(name, CFSTR("FlashlightAvailable"), 0) == kCFCompareEqualTo) {
		value = (id)kCFBooleanTrue;
	}
	original_post(self, selector, name, value);
}

static BOOL
is_overheated(__unused id self, __unused SEL selector)
{
	return NO;
}

static float
max_torch_level(__unused id self, __unused SEL selector)
{
	return 1.0f;
}

static bool
replace(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("darwin: cameracaptured: no -[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

/* ---- iOS 18: the flashlight in C ------------------------------------------------------------------- */

/*
 * The flashlight's functions that ask for the vendor, from FigFlashlightCreate on (22H352: 0x1a6395aec): its own ones
 * after it (state, availability, notifications, the device's set-up at +0xdf8), and the device's giving back, apart
 * (0x1a630b900). A caller anywhere else gets what iOS has. That this is the build they were read from is checked by the
 * two exported functions' distance.
 */
#define C_CREATE        0x1a6395aecUL
#define C_TYPE_ID       0x1a630bf90UL           /* FigFlashlightGetTypeID */
static const struct { uintptr_t from, to; } c_code[] = {
	{ C_CREATE, 0x1a6396bb0UL }, { 0x1a630b900UL, 0x1a630bac4UL },
};
static uintptr_t c_slide;
static id c_vendor;
static id (*original_shared_vendor)(id, SEL);

static id
shared_vendor(id self, SEL selector)
{
	uintptr_t caller = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)) - c_slide;

	for (size_t i = 0; i < sizeof(c_code) / sizeof(c_code[0]); i++) {
		if (caller >= c_code[i].from && caller < c_code[i].to) {
			return c_vendor;
		}
	}
	return original_shared_vendor(self, selector);
}

/* the vendor's: one device, always there for its client */
static int
vendor_register(__unused id self, __unused SEL selector, __unused int pid, __unused id description, __unused int priority,
    __unused BOOL steal, __unused BOOL share, __unused int type, __unused id handler)
{
	return 1;
}

static id
vendor_copy_device(__unused id self, __unused SEL selector, __unused int client, __unused BOOL inform, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	say("darwin: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return class_createInstance(device_class, 0);
}

static id
vendor_copy_stream(__unused id self, __unused SEL selector, __unused id device, __unused int position, __unused int type, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return class_createInstance(stream_class, 0);
}

static void
vendor_take_back(__unused id self, __unused SEL selector, __unused id device, __unused int client, __unused BOOL inform,
    __unused BOOL at_once)
{
	torch_set(0);
}

/* (the flashlight is available while no other device than its own is in use) */
static BOOL
vendor_active_equals(__unused id self, __unused SEL selector, id device)
{
	return device == NULL || object_getClass(device) == device_class;
}

static void
flashlight_init_c(void)
{
	static const struct { const char *selector, *types; IMP imp; } methods[] = {
		{ "registerClientWithPID:clientDescription:clientPriority:canStealFromClientsWithSamePriority:"
		  "deviceSharingWithOtherClientsAllowed:clientType:deviceAvailabilityChangedHandler:", "i@:i@iBBi@?", (IMP)vendor_register },
		{ "copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:", "@@:iB^i", (IMP)vendor_copy_device },
		{ "copyStreamWithoutControlFromDevice:position:deviceType:error:", "@@:@ii^i", (IMP)vendor_copy_stream },
		{ "takeBackDevice:forClient:informClientWhenDeviceAvailableAgain:prefersDeviceInvalidatedImmediately:", "v@:@iBB",
		  (IMP)vendor_take_back },
		{ "activeDefaultDeviceEquals:", "B@:@", (IMP)vendor_active_equals },
	};
	uintptr_t create = (uintptr_t)dlsym(RTLD_DEFAULT, "FigFlashlightCreate");
	uintptr_t type_id = (uintptr_t)dlsym(RTLD_DEFAULT, "FigFlashlightGetTypeID");
	Class theirs = objc_getClass("BWFigCaptureDeviceVendor"), ours;
	Method shared = class_getClassMethod(theirs, sel_registerName("sharedCaptureDeviceVendor"));

	create = (uintptr_t)ptrauth_strip((void *)create, ptrauth_key_function_pointer);
	type_id = (uintptr_t)ptrauth_strip((void *)type_id, ptrauth_key_function_pointer);
	if (create == 0 || type_id == 0 || create - type_id != C_CREATE - C_TYPE_ID || !types_are(shared, "@@:")) {
		say("darwin: cameracaptured: not the build whose flashlight is known (%#lx, %#lx): it is left alone\n", create, type_id);
		return;
	}
	for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		if (!types_are(class_getInstanceMethod(theirs, sel_registerName(methods[i].selector)), methods[i].types)) {
			say("darwin: cameracaptured: no -[BWFigCaptureDeviceVendor %s] of type %s: the flashlight is left alone\n",
			    methods[i].selector, methods[i].types);
			return;
		}
	}
	device_class = make_class("DarwinFlashlightDevice", false);
	stream_class = make_class("DarwinFlashlightStream", true);
	ours = make_class("DarwinFlashlightVendor", false);
	for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		class_addMethod(ours, sel_registerName(methods[i].selector), methods[i].imp, methods[i].types);
	}
	c_slide = create - C_CREATE;
	c_vendor = class_createInstance(ours, 0);
	original_shared_vendor = (id (*)(id, SEL))method_getImplementation(shared);
	method_setImplementation(shared, (IMP)shared_vendor);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	say("darwin: cameracaptured: the flashlight is the kernel's (/dev/darwin-torch), iOS 18's way\n");
}

static void
flashlight_init(void)
{
	Class local = objc_getClass("FigFlashlightLocal");
	IMP was;

	if (local == NULL) {
		flashlight_init_c();
		return;
	}
	device_ivar = local ? class_getInstanceVariable(local, "_device") : NULL;
	stream_ivar = local ? class_getInstanceVariable(local, "_stream") : NULL;
	if (device_ivar == NULL || stream_ivar == NULL) {
		say("darwin: cameracaptured: FigFlashlightLocal has no _device and _stream: the flashlight is left alone\n");
		return;
	}
	device_class = make_class("DarwinFlashlightDevice", false);
	stream_class = make_class("DarwinFlashlightStream", true);
	if (!replace("FigFlashlightLocal", "_createDeviceAndStream", "i@:", (IMP)create_device_and_stream, &was)) {
		return;
	}
	original_create = (int_fn)was;
	replace("FigFlashlightLocal", "isAvailable", "B@:", (IMP)is_available, NULL);
	{
		IMP was = NULL;

		if (replace("FigFlashlightLocal", "_postNotification:withValue:", "v@:^{}@", (IMP)post_notification, &was)) {
			original_post = (post_fn)was;
		}
	}
	replace("FigFlashlightLocal", "isOverheated", "B@:", (IMP)is_overheated, NULL);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	say("darwin: cameracaptured: the flashlight is the kernel's (/dev/darwin-torch)\n");
}

/* ---- the camera ----------------------------------------------------------------------------------- */

static bool camera;                     /* /dev/darwin-camera is there */
extern OSStatus darwin_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);

typedef id (*factory_fn)(Class, SEL, void *);
static factory_fn original_factory;

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:]: ours where none is given */
static id
vendor_factory(Class self, SEL selector, void *create)
{
	static bool said;

	if (create == NULL && camera) {
		create = (void *)darwin_camera_device_create;
		if (!said) {
			said = true;
			say("darwin: cameracaptured: the camera's device vendor is made with our capture device (camera_device.c)\n");
		}
	}
	return original_factory(self, selector, create);
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS pipeline needs the ISP's
 * processing session, and without it the graph is torn down -- the preview too. 0 is "none", in the
 * method the stack computes it by and in the type the application's configuration brings.
 */
static int
no_stabilization(__unused id self, __unused SEL selector)
{
	return 0;
}

/*
 * The microphone, which the capture stack has none of here: a session's audio source node's start comes
 * back with 'nope' (the HAL's "no such thing"), and the graph took that for the whole session's error.
 * That one error is swallowed: the node gives no sound and the rest -- the preview, the photograph -- runs.
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

typedef BOOL (*start_fn)(id, SEL, id *);
static start_fn original_audio_start;

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = original_audio_start(self, selector, error);
	id made = error != NULL ? *error : NULL;
	static bool said;

	if (started || made == NULL || ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) != ERROR_NO_SUCH_THING) {
		return started;
	}
	*error = NULL;
	if (!said) {
		said = true;
		say("darwin: cameracaptured: no capture audio on this phone: the session's audio source gives nothing\n");
	}
	return YES;
}

/* A photograph's quality prioritization, "speed" at the most: one frame, no SIS bracket nothing here fuses */
typedef int (*int_getter)(id, SEL);
static int_getter original_quality;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = original_quality(self, selector);

	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction and fusion scheme, 2 at the most: N104's plist says 4 (unified bracketing), and
 * the graph had FigCaptureStillImageUnifiedBracketingSinkPipeline make its BWUBNode, whose processor coordinator
 * is NRF's: NRF's DenoiseFusePipeline needs kernels with imageblock inputs (adjustEvmPyramidColor), which a GPU
 * without tile shaders has no way to run, so the coordinator failed when the graph went live, and every
 * photograph with it (-16808, "Processor coordinator setup previously failed"; logs/235342-run.log in
 * hakios-sm7325). Scheme 2 is what iOS 16.5 had for this phone (D22's plist): FigCaptureStillImageSinkPipeline,
 * whose noise reduction is BWGNRNode -- passed by below, as it was there.
 */
static int_getter original_scheme;

static int
fusion_scheme(id self, SEL selector)
{
	int asked = original_scheme(self, selector);
	static bool said;

	if (asked > 2 && !said) {
		said = true;
		say("darwin: cameracaptured: a photograph's noise reduction and fusion scheme %d taken as 2 (GNR, as on 16.5)\n",
		    asked);
	}
	return asked > 2 ? 2 : asked;
}

/*
 * iOS 18 has no FigCaptureSourceAttributes: CMCapture reads StillImageNoiseReductionAndFusionScheme
 * (3 on N841: unified bracketing) and monocular portrait/depth/segmentation attributes out of
 * FigCaptureSourceBackings's sourceInfoDictionaries[i]["Attributes"], and carries the scheme on
 * FigCaptureBaseStillImageSinkPipelineConfiguration. Clamp the scheme to 2 (GNR) so the still
 * pipeline never builds a BWUBNode/NRF coordinator that needs imageblock shaders, and strip the
 * neural depth/segmentation/night-mode attributes so the back camera never builds a <Segmentation Node>
 * (whose StreamingPersonSegmentationMask output has no upstream ANE format and throws an exception).
 */
typedef id (*backings_init_fn)(id, SEL, CFArrayRef, id, id, id);
static backings_init_fn original_backings_init;
static int_getter original_base_scheme;
typedef void (*int_setter)(id, SEL, int);
static int_setter original_set_base_scheme;

static void
patch_source_dict(CFMutableDictionaryRef dict, bool *clamped, unsigned *stripped)
{
	static const CFStringRef scheme_keys[] = {
		CFSTR("StillImageNoiseReductionAndFusionScheme"),
		CFSTR("stillImageNoiseReductionAndFusionScheme"),
	};
	static const CFStringRef strip_keys[] = {
		CFSTR("StillImageDepthDataType"),
		CFSTR("PortraitEffectsMatteMainImageDownscalingFactor"),
		CFSTR("SupportedSemanticSegmentationMatteURNs"),
		CFSTR("VideoZoomFactorsForDepthDataDelivery"),
		CFSTR("VisionDataDeliverySupported"),
		CFSTR("VisionDataConfigurationAndRuntimeSupportedKeys"),
		CFSTR("SmartCameraSupported"),
		CFSTR("NightMode"),
	};
	CFTypeRef val;

	for (size_t i = 0; i < sizeof(scheme_keys) / sizeof(scheme_keys[0]); i++) {
		int scheme = 0;

		val = CFDictionaryGetValue(dict, scheme_keys[i]);
		if (val != NULL && CFGetTypeID(val) == CFNumberGetTypeID() &&
		    CFNumberGetValue((CFNumberRef)val, kCFNumberIntType, &scheme) && scheme > 2) {
			int two = 2;
			CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &two);

			CFDictionarySetValue(dict, scheme_keys[i], n);
			CFRelease(n);
			*clamped = true;
		}
	}
	for (size_t i = 0; i < sizeof(strip_keys) / sizeof(strip_keys[0]); i++) {
		if (CFDictionaryContainsKey(dict, strip_keys[i])) {
			CFDictionaryRemoveValue(dict, strip_keys[i]);
			(*stripped)++;
		}
	}
	val = CFDictionaryGetValue(dict, CFSTR("Attributes"));
	if (val != NULL && CFGetTypeID(val) == CFDictionaryGetTypeID()) {
		CFMutableDictionaryRef attr = CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)val);

		if (attr != NULL) {
			bool sub_clamped = false;
			unsigned sub_stripped = 0;

			patch_source_dict(attr, &sub_clamped, &sub_stripped);
			if (sub_clamped || sub_stripped > 0) {
				CFDictionarySetValue(dict, CFSTR("Attributes"), attr);
				if (sub_clamped) {
					*clamped = true;
				}
				*stripped += sub_stripped;
			}
			CFRelease(attr);
		}
	}
}

static id
backings_init(id self, SEL selector, CFArrayRef dicts, id common, id hevc, id h264)
{
	CFMutableArrayRef patched = NULL;
	bool clamped = false;
	unsigned stripped = 0;

	if (dicts != NULL && CFGetTypeID(dicts) == CFArrayGetTypeID()) {
		CFIndex n = CFArrayGetCount(dicts);

		patched = CFArrayCreateMutable(NULL, n, &kCFTypeArrayCallBacks);
		for (CFIndex i = 0; i < n; i++) {
			CFTypeRef item = CFArrayGetValueAtIndex(dicts, i);

			if (item != NULL && CFGetTypeID(item) == CFDictionaryGetTypeID()) {
				CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)item);

				if (copy != NULL) {
					patch_source_dict(copy, &clamped, &stripped);
					CFArrayAppendValue(patched, copy);
					CFRelease(copy);
					continue;
				}
			}
			CFArrayAppendValue(patched, item);
		}
		if (clamped || stripped > 0) {
			say("darwin: cameracaptured: iOS 18 sourceInfoDictionaries patched (scheme_clamped=%d, depth/neural_stripped=%u)\n",
			    clamped ? 1 : 0, stripped);
		}
	}
	id ret = original_backings_init(self, selector, patched != NULL ? patched : dicts, common, hevc, h264);

	if (patched != NULL) {
		CFRelease(patched);
	}
	return ret;
}

static int
base_fusion_scheme(id self, SEL selector)
{
	int asked = original_base_scheme(self, selector);

	return asked > 2 ? 2 : asked;
}

static void
set_base_fusion_scheme(id self, SEL selector, int scheme)
{
	original_set_base_scheme(self, selector, scheme > 2 ? 2 : scheme);
}

static BOOL
return_no(__unused id self, __unused SEL selector)
{
	return NO;
}

static id
return_nil(__unused id self, __unused SEL selector)
{
	return nil;
}

typedef void (*bool_setter)(id, SEL, BOOL);
static bool_setter original_set_depth_delivery;
static bool_setter original_set_portrait_suggest;
static bool_setter original_set_semantic_style;
static bool_setter original_set_fg_segmentation;
static bool_setter original_set_primary_person_seg;
static bool_setter original_set_secondary_person_seg;

static void
force_no_depth_delivery(id self, SEL selector, __unused BOOL value)
{
	original_set_depth_delivery(self, selector, NO);
}

static void
force_no_portrait_suggest(id self, SEL selector, __unused BOOL value)
{
	original_set_portrait_suggest(self, selector, NO);
}

static void
force_no_semantic_style(id self, SEL selector, __unused BOOL value)
{
	original_set_semantic_style(self, selector, NO);
}

static void
force_no_fg_segmentation(id self, SEL selector, __unused BOOL value)
{
	original_set_fg_segmentation(self, selector, NO);
}

static void
force_no_primary_person_seg(id self, SEL selector, __unused BOOL value)
{
	original_set_primary_person_seg(self, selector, NO);
}

static void
force_no_secondary_person_seg(id self, SEL selector, __unused BOOL value)
{
	original_set_secondary_person_seg(self, selector, NO);
}

static bool
replace_if_present(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);

	if (cls == NULL || class_getInstanceMethod(cls, sel_registerName(selector)) == NULL) {
		return false;
	}
	return replace(class_name, selector, types, with, original);
}

/*
 * N104's formats give their photographs as packed 10-bit buffers ('pf20', "UsesPacked10BitFirmwareStillImage
 * OutputPixelFormat"), which the camera's ISP here does not write (camera_device.c: 420f, 420v, BGRA): the
 * photograph's buffer stayed empty ("StillImage: 4224x2376 pf20 buffers are not for this ISP"). 8-bit stills.
 */
static BOOL
no_packed_stills(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: a photograph's buffers are 8-bit, not packed 10-bit\n");
	}
	return NO;
}

/*
 * No HDR photographs: with scheme 2 the still image pipeline put a BWHDRNode before the noise reduction wherever
 * the format says HDR (N104's do), and the node's sample buffer processor is the iPhone's, which is not here:
 * -[BWHDRNode _setupSampleBufferProcessor] read through NULL when the graph went live, and cameracaptured died of
 * it at every start of the camera (SIGSEGV, far 8; logs/092322-run.log in hakios-sm7325). A bracket of exposures
 * has nothing to fuse it here anyway. (The pipeline's configuration takes it with a direct setter, -setHdrSupported:,
 * which the runtime does not see: the format's answer is where it comes from.)
 */
static BOOL
no_hdr(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: no HDR photographs (no HDR processor here)\n");
	}
	return NO;
}

/* A photograph's noise reduction (BWGNRNode) is the iPhone's and never hands the picture back: passed by */
static void
gnr_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/* No sample buffer at all (the silent audio source's) is not passed on: nodes take it into arrays and abort */
typedef void (*emit_fn)(id, SEL, void *);
static emit_fn original_emit;

static void
emit_sample_buffer(id self, SEL selector, void *sample_buffer)
{
	if (sample_buffer != NULL) {
		original_emit(self, selector, sample_buffer);
	}
}

/* The portrait filters' prewarming: nobody takes a portrait here */
static void
no_prewarm(__unused id self, __unused SEL selector, __unused unsigned version, __unused BOOL styles)
{
}

/*
 * The photograph's encoder: HEIC is HEVC, and VideoToolbox here has only the iPhone's hardware HEVC encoders.
 * Apple's software codec (VCPHEVC.videocodec) has an encoder its own registration leaves out; it is
 * registered here, as the codec registers its decoder.
 */
static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("darwin: cameracaptured: no software HEVC encoder to register\n");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int status = register_encoder('hvc1', info, create);

	CFRelease(info);
	say("darwin: cameracaptured: the software HEVC encoder registered for 'hvc1' (%d)\n", status);
}

static bool
replace_class_method(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("darwin: cameracaptured: no +[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
camera_init(void)
{
	IMP was;

	if (!replace_class_method("BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:",
	    "@@:^?", (IMP)vendor_factory, &was)) {
		say("darwin: cameracaptured: the camera is left alone\n");
		return;
	}
	original_factory = (factory_fn)was;
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", "i@:", (IMP)no_stabilization, NULL);
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationType", "i@:", (IMP)no_stabilization, NULL);
	if (replace("BWAudioSourceNode", "start:", "B@:^@", (IMP)audio_source_start, &was)) {
		original_audio_start = (start_fn)was;
	}
	if (replace("FigCaptureStillImageSettings", "qualityPrioritization", "i@:", (IMP)quality_prioritization, &was)) {
		original_quality = (int_getter)was;
	}
	if (replace("FigCaptureSourceAttributes", "stillImageNoiseReductionAndFusionScheme", "i@:", (IMP)fusion_scheme, &was)) {
		original_scheme = (int_getter)was;
	} else {
		if (replace("FigCaptureSourceBackings", "initWithSourceInfoDictionaries:commonSettings:hevcSettings:h264Settings:",
		    "@@:@@@@", (IMP)backings_init, &was)) {
			original_backings_init = (backings_init_fn)was;
		}
		if (replace("FigCaptureBaseStillImageSinkPipelineConfiguration", "noiseReductionAndFusionScheme", "i@:",
		    (IMP)base_fusion_scheme, &was)) {
			original_base_scheme = (int_getter)was;
		}
		if (replace("FigCaptureBaseStillImageSinkPipelineConfiguration", "setNoiseReductionAndFusionScheme:", "v@:i",
		    (IMP)set_base_fusion_scheme, &was)) {
			original_set_base_scheme = (int_setter)was;
		}
	}
	replace("FigCaptureSourceVideoFormat", "usesPacked10BitFirmwareStillImageOutputPixelFormat", "B@:",
	    (IMP)no_packed_stills, NULL);
	replace("FigCaptureSourceVideoFormat", "isHDRSupported", "B@:", (IMP)no_hdr, NULL);
	replace_if_present("FigCaptureSourceVideoFormat", "isGNRHDRSupported", "B@:", (IMP)no_hdr, NULL);
	replace_if_present("FigCaptureSourceVideoFormat", "isStillImageDepthSupported", "B@:", (IMP)return_no, NULL);
	replace_if_present("FigCaptureSourceVideoFormat", "supportedDepthDataFormats", "@@:", (IMP)return_nil, NULL);
	replace_if_present("FigCaptureSourceVideoFormat", "isSemanticStyleRenderingSupported", "B@:", (IMP)return_no, NULL);
	replace_if_present("FigCaptureVideoPreviewSinkConfiguration", "depthDataDeliveryEnabled", "B@:", (IMP)return_no, NULL);
	if (replace_if_present("FigCaptureVideoPreviewSinkConfiguration", "setDepthDataDeliveryEnabled:", "v@:B",
	    (IMP)force_no_depth_delivery, &was)) {
		original_set_depth_delivery = (bool_setter)was;
	}
	replace_if_present("FigCaptureVideoPreviewSinkConfiguration", "portraitAutoSuggestEnabled", "B@:", (IMP)return_no, NULL);
	if (replace_if_present("FigCaptureVideoPreviewSinkConfiguration", "setPortraitAutoSuggestEnabled:", "v@:B",
	    (IMP)force_no_portrait_suggest, &was)) {
		original_set_portrait_suggest = (bool_setter)was;
	}
	replace_if_present("FigCaptureVideoPreviewSinkConfiguration", "semanticStyleRenderingEnabled", "B@:", (IMP)return_no, NULL);
	if (replace_if_present("FigCaptureVideoPreviewSinkConfiguration", "setSemanticStyleRenderingEnabled:", "v@:B",
	    (IMP)force_no_semantic_style, &was)) {
		original_set_semantic_style = (bool_setter)was;
	}
	replace_if_present("BWMultiStreamCameraSourceNodeConfiguration", "streamingForegroundSegmentationEnabled", "B@:",
	    (IMP)return_no, NULL);
	if (replace_if_present("BWMultiStreamCameraSourceNodeConfiguration", "setStreamingForegroundSegmentationEnabled:", "v@:B",
	    (IMP)force_no_fg_segmentation, &was)) {
		original_set_fg_segmentation = (bool_setter)was;
	}
	replace_if_present("BWStreamingFilterNode", "primaryStreamingPersonSegmentationEnabled", "B@:", (IMP)return_no, NULL);
	replace_if_present("BWStreamingFilterNode", "secondaryStreamingPersonSegmentationEnabled", "B@:", (IMP)return_no, NULL);
	if (replace_if_present("BWStreamingFilterNode", "setPrimaryStreamingPersonSegmentationEnabled:", "v@:B",
	    (IMP)force_no_primary_person_seg, &was)) {
		original_set_primary_person_seg = (bool_setter)was;
	}
	if (replace_if_present("BWStreamingFilterNode", "setSecondaryStreamingPersonSegmentationEnabled:", "v@:B",
	    (IMP)force_no_secondary_person_seg, &was)) {
		original_set_secondary_person_seg = (bool_setter)was;
	}
	replace("BWGNRNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)gnr_render, NULL);
	/*
	 * The preview stitcher joins the wide camera's preview with the ultra wide's (the frame's outside); there is
	 * one camera here, and its Core Image kernels (BWPreviewStitcherNodeCoreImageArchive's, compiled anew by
	 * our Metal compiler) gave pictures of zeros. Replace renderSampleBuffer:forInput: with our own VideoToolbox
	 * rotator that preserves 1:1 square pixels inside PrimaryCaptureRect of the stitcher's output buffer
	 * (828x1792 with 828x1104 centered at primaryCaptureRectCenterX for 4:3, black bars outside), so the preview
	 * is never stretched vertically and supports 4:3 / 16:9 / 1:1 aspect switches cleanly.
	 */
	preview_path();
	if (replace("BWNodeOutput", "emitSampleBuffer:", "v@:^{}", (IMP)emit_sample_buffer, &was)) {
		original_emit = (emit_fn)was;
	}
	replace_class_method("BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", "v@:IB",
	    (IMP)no_prewarm, NULL);
	register_hevc_encoder();
	say("darwin: cameracaptured: the camera is the kernel's (/dev/darwin-camera)\n");
}

/*
 * The Preview Scaler (a BWPixelTransferNode of the preview sink, crop mode 1) crops each buffer to the rect in its
 * metadata ("FinalCropRect"). With BWPreviewStitcherNode replaced by stitcher_render() below, the stitcher already
 * emits an upright, aspect-correct 828x1792 buffer with PrimaryCaptureRect letterboxed in place, so the Preview
 * Scaler only needs crop mode 0 (no FinalCropRect) and 0-degree passthrough.
 */
typedef struct { int32_t width, height; } video_dims;
typedef struct { double x, y; } point2d;

typedef void (*crop_mode_fn)(id, SEL, int);
typedef void (*rotation_fn)(id, SEL, int);
typedef void (*dims_fn)(id, SEL, video_dims);
typedef void (*double_fn)(id, SEL, double);
typedef void (*pcr_update_fn)(id, SEL, double, point2d, double, void *, id);

static crop_mode_fn original_set_crop_mode;
static rotation_fn original_stitcher_rotation;
static bool_setter original_stitcher_flip_h;
static bool_setter original_stitcher_flip_v;
static dims_fn original_stitcher_dims;
static double_fn original_stitcher_aspect;
static double_fn original_stitcher_center_x;
static pcr_update_fn original_stitcher_pcr_update;

static pthread_mutex_t stitcher_lock = PTHREAD_MUTEX_INITIALIZER;
static bool stitcher_seen;
static int stitcher_rotation = -1;
static BOOL stitcher_flip_h;
static BOOL stitcher_flip_v;
static int32_t stitcher_out_w, stitcher_out_h;
static double stitcher_aspect;
static double stitcher_center_x = 0.5;

static void
stitcher_set_rotation(id self, SEL sel, int degrees)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_seen = true;
	stitcher_rotation = degrees;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_rotation(self, sel, degrees);
}

static void
stitcher_set_flip_h(id self, SEL sel, BOOL flip)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_flip_h = flip;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_flip_h(self, sel, flip);
}

static void
stitcher_set_flip_v(id self, SEL sel, BOOL flip)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_flip_v = flip;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_flip_v(self, sel, flip);
}

static void
stitcher_set_dims(id self, SEL sel, video_dims dims)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_seen = true;
	stitcher_out_w = dims.width;
	stitcher_out_h = dims.height;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_dims(self, sel, dims);
}

static void
stitcher_set_aspect(id self, SEL sel, double aspect)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_aspect = aspect;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_aspect(self, sel, aspect);
}

static void
stitcher_set_center_x(id self, SEL sel, double cx)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_center_x = cx;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_center_x(self, sel, cx);
}

static void
stitcher_set_pcr(id self, SEL sel, double aspect, point2d center, double pct, void *ref_sbuf, id fence)
{
	pthread_mutex_lock(&stitcher_lock);
	if (aspect > 0.1) {
		stitcher_aspect = aspect;
	}
	if (center.x > 0.01 && center.x < 0.99) {
		stitcher_center_x = center.x;
	}
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_pcr_update(self, sel, aspect, center, pct, ref_sbuf, fence);
}

/* VideoToolbox rotation session resolved dynamically from VideoToolbox.framework */
typedef struct { double x, y, w, h; } rect2d;

static struct {
	bool            loaded;
	bool            ok;
	OSStatus        (*create)(CFAllocatorRef, void **);
	void            (*invalidate)(void *);
	OSStatus        (*rotate_sub)(void *, CVPixelBufferRef, CVPixelBufferRef, rect2d, rect2d);
	OSStatus        (*set_prop)(void *, CFStringRef, CFTypeRef);
	CFStringRef     key_rot, key_fliph, key_flipv, key_zero_fill;
	CFStringRef     rot_0, rot_90, rot_180, rot_270;
	CFStringRef     key_meta, key_final_crop;
	void *          session;
	int             cur_deg;
	BOOL            cur_fh, cur_fv;
	uint32_t        last_sw, last_sh, last_dw, last_dh, last_bw, last_bh, last_dy;
	int             last_deg;
	BOOL            last_fh, last_fv;
} vt_rot = { .cur_deg = -1, .last_deg = -1 };

static bool
vt_rot_load(void)
{
	if (vt_rot.loaded) {
		return vt_rot.ok;
	}
	vt_rot.loaded = true;
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	if (vt == NULL) {
		return false;
	}
	vt_rot.create = dlsym(vt, "VTPixelRotationSessionCreate");
	vt_rot.invalidate = dlsym(vt, "VTPixelRotationSessionInvalidate");
	vt_rot.rotate_sub = dlsym(vt, "VTPixelRotationSessionRotateSubImage");
	vt_rot.set_prop = dlsym(vt, "VTSessionSetProperty");
	CFStringRef *kr = dlsym(vt, "kVTPixelRotationPropertyKey_Rotation");
	CFStringRef *kfh = dlsym(vt, "kVTPixelRotationPropertyKey_FlipHorizontalOrientation");
	CFStringRef *kfv = dlsym(vt, "kVTPixelRotationPropertyKey_FlipVerticalOrientation");
	CFStringRef *kzf = dlsym(vt, "kVTPixelRotationPropertyKey_ZeroFillData");
	CFStringRef *r0 = dlsym(vt, "kVTRotation_0");
	CFStringRef *r90 = dlsym(vt, "kVTRotation_CW90");
	CFStringRef *r180 = dlsym(vt, "kVTRotation_180");
	CFStringRef *r270 = dlsym(vt, "kVTRotation_CCW90");
	CFStringRef *km = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	CFStringRef *kfcr = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferMetadata_FinalCropRect");

	if (!vt_rot.create || !vt_rot.invalidate || !vt_rot.rotate_sub || !vt_rot.set_prop ||
	    !kr || !kfh || !kfv || !r0 || !r90 || !r180 || !r270) {
		say("darwin: cameracaptured: VTPixelRotationSessionRotateSubImage symbols missing\n");
		return false;
	}
	vt_rot.key_rot = *kr;
	vt_rot.key_fliph = *kfh;
	vt_rot.key_flipv = *kfv;
	vt_rot.key_zero_fill = kzf ? *kzf : NULL;
	vt_rot.rot_0 = *r0;
	vt_rot.rot_90 = *r90;
	vt_rot.rot_180 = *r180;
	vt_rot.rot_270 = *r270;
	vt_rot.key_meta = km ? *km : NULL;
	vt_rot.key_final_crop = kfcr ? *kfcr : NULL;
	if (vt_rot.create(NULL, &vt_rot.session) != 0 || vt_rot.session == NULL) {
		say("darwin: cameracaptured: VTPixelRotationSessionCreate failed\n");
		return false;
	}
	if (vt_rot.key_zero_fill != NULL) {
		vt_rot.set_prop(vt_rot.session, vt_rot.key_zero_fill, kCFBooleanTrue);
	}
	vt_rot.ok = true;
	return true;
}

static bool
dict_double(CFDictionaryRef d, CFStringRef key, double *out)
{
	CFTypeRef v = CFDictionaryGetValue(d, key);

	if (v == NULL || CFGetTypeID(v) != CFNumberGetTypeID()) {
		return false;
	}
	double val = 0;

	if (!CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, &val) || !isfinite(val)) {
		return false;
	}
	*out = val;
	return true;
}

/* Read finite normalized FinalCropRect ({X, Y, Width, Height} in [0, 1]) from sample buffer metadata if valid. */
static bool
read_final_crop(CMSampleBufferRef sbuf, double *fx, double *fy, double *fw, double *fh)
{
	if (vt_rot.key_meta == NULL || vt_rot.key_final_crop == NULL) {
		return false;
	}
	CFTypeRef meta = CMGetAttachment(sbuf, vt_rot.key_meta, NULL);

	if (meta == NULL || CFGetTypeID(meta) != CFDictionaryGetTypeID()) {
		return false;
	}
	CFTypeRef rect = CFDictionaryGetValue((CFDictionaryRef)meta, vt_rot.key_final_crop);

	if (rect == NULL || CFGetTypeID(rect) != CFDictionaryGetTypeID()) {
		return false;
	}
	double x, y, w, h;

	if (!dict_double((CFDictionaryRef)rect, CFSTR("X"), &x) ||
	    !dict_double((CFDictionaryRef)rect, CFSTR("Y"), &y) ||
	    !dict_double((CFDictionaryRef)rect, CFSTR("Width"), &w) ||
	    !dict_double((CFDictionaryRef)rect, CFSTR("Height"), &h)) {
		return false;
	}
	if (w < 0.02 || h < 0.02 || w > 1.01 || h > 1.01 || x < -0.01 || y < -0.01 || x + w > 1.02 || y + h > 1.02) {
		return false;
	}
	if (x < 0) x = 0;
	if (y < 0) y = 0;
	if (x + w > 1.0) w = 1.0 - x;
	if (y + h > 1.0) h = 1.0 - y;
	*fx = x; *fy = y; *fw = w; *fh = h;
	return true;
}

static void
copy_color_attachments(CVPixelBufferRef src, CVPixelBufferRef dst)
{
	static const CFStringRef *const keys[3] = {
		&kCVImageBufferYCbCrMatrixKey,
		&kCVImageBufferColorPrimariesKey,
		&kCVImageBufferTransferFunctionKey,
	};
	for (size_t i = 0; i < 3; i++) {
		CFTypeRef val = CVBufferGetAttachment(src, *keys[i], NULL);
		if (val != NULL) {
			CVBufferSetAttachment(dst, *keys[i], val, kCVAttachmentMode_ShouldPropagate);
		}
	}
}

/* Clear top/bottom border rows once when a fresh pool buffer arrives or aspect box shrinks. */
static void
clear_borders_if_needed(CVPixelBufferRef dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_pf,
    uint32_t dst_y0, uint32_t box_h, bool force)
{
	static uintptr_t cleared[16];
	static unsigned cleared_n;
	uintptr_t tag = (uintptr_t)dst ^ ((uintptr_t)dst_y0 << 1) ^ ((uintptr_t)box_h << 17);

	if (force) {
		cleared_n = 0;
	} else {
		for (unsigned i = 0; i < cleared_n; i++) {
			if (cleared[i] == tag) {
				return;
			}
		}
	}
	if (CVPixelBufferLockBaseAddress(dst, 0) == kCVReturnSuccess) {
		uint8_t *dy = CVPixelBufferGetBaseAddressOfPlane(dst, 0);
		uint8_t *duv = CVPixelBufferGetBaseAddressOfPlane(dst, 1);
		size_t dy_stride = CVPixelBufferGetBytesPerRowOfPlane(dst, 0);
		size_t duv_stride = CVPixelBufferGetBytesPerRowOfPlane(dst, 1);
		uint8_t y_black = dst_pf == 0x34323076u ? 16 : 0;
		uint32_t dst_w2 = dst_w & ~1u;

		if (dy && duv) {
			for (uint32_t r = 0; r < dst_y0; r++) {
				memset(dy + (size_t)r * dy_stride, y_black, dst_w);
			}
			for (uint32_t r = dst_y0 + box_h; r < dst_h; r++) {
				memset(dy + (size_t)r * dy_stride, y_black, dst_w);
			}
			for (uint32_t r = 0; r < dst_y0 / 2; r++) {
				memset(duv + (size_t)r * duv_stride, 0x80, dst_w2);
			}
			for (uint32_t r = (dst_y0 + box_h) / 2; r < dst_h / 2; r++) {
				memset(duv + (size_t)r * duv_stride, 0x80, dst_w2);
			}
		}
		CVPixelBufferUnlockBaseAddress(dst, 0);
	}
	if (cleared_n < 16) {
		cleared[cleared_n++] = tag;
	}
}

static void
stitcher_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output == nil || sample_buffer == NULL) {
		return;
	}
	CMSampleBufferRef sbuf = (CMSampleBufferRef)sample_buffer;
	CVPixelBufferRef src = CMSampleBufferGetImageBuffer(sbuf);

	if (src == NULL || !vt_rot_load()) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
		return;
	}
	id pool = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("livePixelBufferPool"));
	CVPixelBufferRef dst = pool != nil ? ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(pool, sel_registerName("newPixelBuffer")) : NULL;

	if (dst == NULL) {
		static bool warned_pool;
		if (!warned_pool) {
			warned_pool = true;
			say("darwin: cameracaptured: stitcher has no livePixelBufferPool buffer; passing through\n");
		}
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
		return;
	}

	uint32_t src_w = (uint32_t)CVPixelBufferGetWidth(src);
	uint32_t src_h = (uint32_t)CVPixelBufferGetHeight(src);
	uint32_t dst_w = (uint32_t)CVPixelBufferGetWidth(dst);
	uint32_t dst_h = (uint32_t)CVPixelBufferGetHeight(dst);
	uint32_t dst_pf = CVPixelBufferGetPixelFormatType(dst);

#define PF_420F 0x34323066u
#define PF_420V 0x34323076u

	if (src_w < 2 || src_h < 2 || dst_w < 2 || dst_h < 2 ||
	    (dst_pf != PF_420F && dst_pf != PF_420V) || CVPixelBufferGetPlaneCount(dst) < 2) {
		CVPixelBufferRelease(dst);
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
		return;
	}

	pthread_mutex_lock(&stitcher_lock);
	int degrees = stitcher_rotation >= 0 ? stitcher_rotation : 90;
	BOOL fh = stitcher_flip_h;
	BOOL fv = stitcher_flip_v;
	double aspect = stitcher_aspect;
	double center_x = stitcher_center_x;
	pthread_mutex_unlock(&stitcher_lock);

	/*
	 * BWPreviewStitcherNode applies horizontal flip in landscape source space before rotating (so front-camera
	 * selfie preview asks for 270 deg + flipH), whereas VTPixelRotationSession rotates first and then flips
	 * in portrait output space: flipH_src + rot270 == rot90 + flipH_dst.
	 */
	if (fh && (degrees == 90 || degrees == 270)) {
		degrees = (degrees + 180) % 360;
	}

	/* Apply CMCapture's normalized FinalCropRect (overscan + smooth zoom remainder) so preview matches still photo. */
	double sx = 0, sy = 0, sw = (double)src_w, sh = (double)src_h;
	double fx, fy, fw, fh_r;

	if (read_final_crop(sbuf, &fx, &fy, &fw, &fh_r)) {
		sx = fx * src_w;
		sy = fy * src_h;
		sw = fw * src_w;
		sh = fh_r * src_h;
	}

	bool swap_wh = (degrees == 90 || degrees == 270);
	double rot_w = swap_wh ? sh : sw;
	double rot_h = swap_wh ? sw : sh;
	uint32_t dst_w2 = dst_w & ~1u, dst_h2 = dst_h & ~1u;
	uint32_t box_w, box_h, dst_x0, dst_y0;

	if (dst_h2 > dst_w2) {
		double a = aspect > 0.2 ? (aspect < 1.0 ? 1.0 / aspect : aspect) : rot_h / rot_w;

		box_w = dst_w2;
		box_h = ((uint32_t)(box_w * a + 0.5)) & ~1u;
		if (box_h > dst_h2 || box_h < 2) {
			box_h = dst_h2;
		}
		double cy = (center_x > 0.01 && center_x < 0.99) ? center_x : 0.5;
		int32_t y0 = (int32_t)(cy * dst_h2 - box_h * 0.5 + 0.5);

		if (y0 < 0) y0 = 0;
		if ((uint32_t)y0 + box_h > dst_h2) y0 = (int32_t)(dst_h2 - box_h);
		dst_x0 = 0;
		dst_y0 = (uint32_t)(y0 & ~1);
	} else {
		double a = aspect > 0.2 ? (aspect < 1.0 ? 1.0 / aspect : aspect) : rot_w / rot_h;

		box_h = dst_h2;
		box_w = ((uint32_t)(box_h * a + 0.5)) & ~1u;
		if (box_w > dst_w2 || box_w < 2) {
			box_w = dst_w2;
		}
		dst_x0 = ((dst_w2 - box_w) / 2) & ~1u;
		dst_y0 = 0;
	}

	/* Center-crop srcRect so rotated src aspect matches box_w:box_h exactly (1:1 square pixels, zero stretch). */
	double want_rot_ratio = (double)box_w / (double)box_h;
	double cur_rot_ratio = rot_w / rot_h;

	if (cur_rot_ratio > want_rot_ratio * 1.002) {
		double new_rot_w = rot_h * want_rot_ratio;
		double trim = (rot_w - new_rot_w) * 0.5;

		if (swap_wh) {
			sy += trim;
			sh = new_rot_w;
		} else {
			sx += trim;
			sw = new_rot_w;
		}
	} else if (cur_rot_ratio < want_rot_ratio * 0.998) {
		double new_rot_h = rot_w / want_rot_ratio;
		double trim = (rot_h - new_rot_h) * 0.5;

		if (swap_wh) {
			sx += trim;
			sw = new_rot_h;
		} else {
			sy += trim;
			sh = new_rot_h;
		}
	}

	if (vt_rot.cur_deg != degrees || vt_rot.cur_fh != fh || vt_rot.cur_fv != fv) {
		CFStringRef rval = degrees == 90 ? vt_rot.rot_90 :
		    degrees == 180 ? vt_rot.rot_180 :
		    degrees == 270 ? vt_rot.rot_270 : vt_rot.rot_0;
		vt_rot.set_prop(vt_rot.session, vt_rot.key_rot, rval);
		vt_rot.set_prop(vt_rot.session, vt_rot.key_fliph, fh ? kCFBooleanTrue : kCFBooleanFalse);
		vt_rot.set_prop(vt_rot.session, vt_rot.key_flipv, fv ? kCFBooleanTrue : kCFBooleanFalse);
		vt_rot.cur_deg = degrees;
		vt_rot.cur_fh = fh;
		vt_rot.cur_fv = fv;
	}

	bool shape_changed = vt_rot.last_sw != src_w || vt_rot.last_sh != src_h || vt_rot.last_dw != dst_w ||
	    vt_rot.last_dh != dst_h || vt_rot.last_bw != box_w || vt_rot.last_bh != box_h || vt_rot.last_dy != dst_y0 ||
	    vt_rot.last_deg != degrees || vt_rot.last_fh != fh || vt_rot.last_fv != fv;

	clear_borders_if_needed(dst, dst_w, dst_h, dst_pf, dst_y0, box_h, shape_changed);

	rect2d src_rect = { sx, sy, sw, sh };
	rect2d dst_rect = { (double)dst_x0, (double)dst_y0, (double)box_w, (double)box_h };
	OSStatus status = vt_rot.rotate_sub(vt_rot.session, src, dst, src_rect, dst_rect);

	if (status != 0) {
		static int err_told;
		if (err_told++ < 5) {
			say("darwin: cameracaptured: RotateSubImage failed (%d); passing through\n", (int)status);
		}
		CVPixelBufferRelease(dst);
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
		return;
	}

	if (shape_changed) {
		vt_rot.last_sw = src_w; vt_rot.last_sh = src_h;
		vt_rot.last_dw = dst_w; vt_rot.last_dh = dst_h;
		vt_rot.last_bw = box_w; vt_rot.last_bh = box_h; vt_rot.last_dy = dst_y0;
		vt_rot.last_deg = degrees; vt_rot.last_fh = fh; vt_rot.last_fv = fv;
		say("darwin: cameracaptured: stitcher(GPU): src %ux%u (crop %.0f,%.0f %.0fx%.0f) -> dst %ux%u box %ux%u at (%u,%u) "
		    "(rot=%d fh=%d fv=%d aspect=%.4f center=%.4f)\n",
		    src_w, src_h, sx, sy, sw, sh, dst_w, dst_h, box_w, box_h, dst_x0, dst_y0,
		    degrees, fh ? 1 : 0, fv ? 1 : 0, aspect, center_x);
	}

	copy_color_attachments(src, dst);
	CMVideoFormatDescriptionRef fmt = NULL;
	CMSampleBufferRef out_sbuf = NULL;
	CMSampleTimingInfo timing;

	if (CMSampleBufferGetSampleTimingInfo(sbuf, 0, &timing) != 0) {
		timing.duration = kCMTimeInvalid;
		timing.presentationTimeStamp = CMSampleBufferGetPresentationTimeStamp(sbuf);
		timing.decodeTimeStamp = kCMTimeInvalid;
	}
	if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, dst, &fmt) == 0 && fmt != NULL &&
	    CMSampleBufferCreateReadyWithImageBuffer(NULL, dst, fmt, &timing, &out_sbuf) == 0 && out_sbuf != NULL) {
		CMPropagateAttachments(sbuf, out_sbuf);
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), out_sbuf);
		CFRelease(out_sbuf);
	} else {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
	if (fmt != NULL) {
		CFRelease(fmt);
	}
	CVPixelBufferRelease(dst);
}

static void
set_crop_mode(id self, SEL sel, int mode)
{
	id name_obj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("name"));
	const char *name = (name_obj != nil && CFGetTypeID((CFTypeRef)name_obj) == CFStringGetTypeID()) ?
	    CFStringGetCStringPtr((CFStringRef)name_obj, kCFStringEncodingUTF8) : NULL;
	char name_buf[96] = "";

	if (name == NULL && name_obj != nil && CFGetTypeID((CFTypeRef)name_obj) == CFStringGetTypeID()) {
		if (CFStringGetCString((CFStringRef)name_obj, name_buf, sizeof(name_buf), kCFStringEncodingUTF8)) {
			name = name_buf;
		}
	}
	bool is_preview_scaler = name != NULL && strcmp(name, "Preview Scaler") == 0;

	if (mode == 1 && is_preview_scaler) {
		static int told;

		if (!told) {
			told = 1;
			say("darwin: cameracaptured: Preview Scaler crop mode 1 (FinalCropRect) taken as 0\n");
		}
		original_set_crop_mode(self, sel, 0);
		/*
		 * Only apply stitcher rotation on Preview Scaler if BWPreviewStitcherNode is NOT active;
		 * when stitcher_render() is active it already emits an upright 828x1792 frame.
		 */
		if (!stitcher_seen) {
			SEL rotate = sel_registerName("setRotationDegrees:");
			int degrees = stitcher_rotation >= 0 ? stitcher_rotation : 90;

			if (class_respondsToSelector(object_getClass(self), rotate)) {
				((void (*)(id, SEL, int))objc_msgSend)(self, rotate, degrees);
			}
		}
		return;
	}
	original_set_crop_mode(self, sel, mode);
}

static void
preview_path(void)
{
	IMP crop, rotation, fliph, flipv, dims, aspect, center_x, pcr;

	if (replace("BWPreviewStitcherNode", "setRotationDegrees:", "v@:i", (IMP)stitcher_set_rotation, &rotation)) {
		original_stitcher_rotation = (rotation_fn)rotation;
	}
	if (replace_if_present("BWPreviewStitcherNode", "setFlipHorizontal:", "v@:B", (IMP)stitcher_set_flip_h, &fliph)) {
		original_stitcher_flip_h = (bool_setter)fliph;
	}
	if (replace_if_present("BWPreviewStitcherNode", "setFlipVertical:", "v@:B", (IMP)stitcher_set_flip_v, &flipv)) {
		original_stitcher_flip_v = (bool_setter)flipv;
	}
	if (replace_if_present("BWPreviewStitcherNode", "setOutputDimensions:", "v@:{}", (IMP)stitcher_set_dims, &dims)) {
		original_stitcher_dims = (dims_fn)dims;
	}
	if (replace_if_present("BWPreviewStitcherNode", "setPrimaryCameraAspectRatio:", "v@:d", (IMP)stitcher_set_aspect, &aspect)) {
		original_stitcher_aspect = (double_fn)aspect;
	}
	if (replace_if_present("BWPreviewStitcherNode", "setPrimaryCaptureRectCenterX:", "v@:d", (IMP)stitcher_set_center_x, &center_x)) {
		original_stitcher_center_x = (double_fn)center_x;
	}
	if (replace_if_present("BWPreviewStitcherNode",
	    "setPrimaryCaptureRectAspectRatio:center:trueVideoTransitionPercentComplete:trueVideoTransitionReferenceSampleBuffer:fencePortSendRight:",
	    "v@:d{}d^{}@", (IMP)stitcher_set_pcr, &pcr)) {
		original_stitcher_pcr_update = (pcr_update_fn)pcr;
	}
	replace("BWPreviewStitcherNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)stitcher_render, NULL);
	if (replace("BWPixelTransferNode", "setCropMode:", "v@:i", (IMP)set_crop_mode, &crop)) {
		original_set_crop_mode = (crop_mode_fn)crop;
	}
}

/* CMCapture may come after this library: the methods are replaced once its classes are there */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;

	if (done || objc_getClass("BWFigCaptureDeviceVendor") == NULL) {
		return;
	}
	done = true;
	if (torch >= 0) {
		flashlight_init();
	}
	if (camera) {
		camera_init();
	}
}

__attribute__((constructor)) static void
capture_init(void)
{
	torch = open("/dev/darwin-torch", O_WRONLY);
	camera = access("/dev/darwin-camera", F_OK) == 0;
	if (torch < 0 && !camera) {
		return;                 /* neither a flashlight (torch=3) nor a camera (cam=5) in the kernel: Apple's code */
	}
	_dyld_register_func_for_add_image(image_added);
}
