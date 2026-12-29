/*
 * libdarwin-wallpaper.dylib: inside CollectionsPoster, the WallpaperKit extension that draws the collections poster.
 *
 * The default wallpaper here (darwin/tools/mkimage26.py default_wallpaper(): Stripe Yellow, or the colour WALLPAPER= names) is SwiftUI's: a layer of six
 * CAShapeLayers (SwiftUI's ColorShapeLayer), a stripe each. The window server draws a shape layer by CoreAnimation's
 * path renderer, every frame, though the stripes never change: on the home screen's main pass 6.8 of its 12.3 ms on
 * the GPU (metal_gmem_off=2048, logs/090904-run.log), and while a page moved the pass went past a frame's time, so that
 * CoreAnimation kept to 30 frames a second.
 *
 * A layer whose sublayers are two shape layers or more has its stripes drawn here once, by the processor, into a picture
 * the layer shows, the shape layers hidden (picture() below): the window server composites a texture. The layers are
 * looked at every second for the first minute and every five after it, as SwiftUI may make them again (the lock
 * screen's stripes and the home screen's differ in height), and a picture is drawn again when a shape changes.
 * Boot-arg wallpaper_raster=1 rasterizes them instead (shouldRasterize, as before), wallpaper_raster=0 leaves them alone.
 */
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* (to the console itself: an extension's standard error goes nowhere the run's log sees) */
static void
say(NSString *text)
{
	static int fd = -2;
	if (fd == -2) fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	NSData *d = [[text stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
	write(fd >= 0 ? fd : 2, [d bytes], [d length]);
}

/* LAYER and the layers under it: those with two shape layers or more among their sublayers rasterized; how many now */
static unsigned
rasterize(CALayer *layer, unsigned depth)
{
	unsigned shapes = 0, made = 0;
	CGFloat scale = 0;

	if (layer == nil || depth > 24) return 0;
	for (CALayer *s in [layer sublayers]) {
		if ([s isKindOfClass:[CAShapeLayer class]]) shapes++, scale = MAX(scale, [s contentsScale]);
	}
	if (shapes >= 2 && ![layer shouldRasterize]) {
		[layer setRasterizationScale:scale > 0 ? scale : 2];
		[layer setShouldRasterize:YES];
		made++;
		CGRect b = [layer bounds];
		say([NSString stringWithFormat:@"darwin: wallpaper: %u shape layers of a %.0fx%.0f layer rasterized at scale %.1f", shapes, b.size.width,
			 b.size.height, [layer rasterizationScale]]);
	}
	for (CALayer *s in [layer sublayers]) made += rasterize(s, depth + 1);
	return made;
}

/*
 * The default (wallpaper_raster=2): instead of shouldRasterize, the stripes drawn once by the processor into a picture that
 * the layer itself shows, its shape layers hidden. A rasterized layer is drawn again by the window server, through the path
 * renderer, whenever it thinks the rasterization stale -- every frame while an application opens or closes and the
 * wallpaper moves under it: a pass of 8 draws over the whole screen, 22 ms of the GPU's in GMEM, 37 in sysmem
 * (logs/085726-run.log), which held those frames to 22-48 a second. A picture is a texture the window server scales like
 * any other. Drawn again when a shape changes (what the shapes are is looked at each time the layers are).
 */
static int
mode(void)
{
	static int m = -1;
	if (m < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		m = 2;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "wallpaper_raster=")) != NULL) {
			m = atoi(at + strlen("wallpaper_raster="));
		}
	}
	return m;
}

/* what LAYER's shapes are: its bounds, then their paths' extents, frames, colours and opacities, in their order */
static NSString *
shapesOf(CALayer *layer)
{
	const CGRect b = [layer bounds];
	NSMutableString *sig = [NSMutableString stringWithFormat:@"%.2f %.2f %.2f %.2f:", b.origin.x, b.origin.y, b.size.width, b.size.height];

	for (CALayer *l in [layer sublayers]) {
		if (![l isKindOfClass:[CAShapeLayer class]]) continue;
		CAShapeLayer *s = (CAShapeLayer *)l;
		CGRect box = [s path] != NULL ? CGPathGetBoundingBox([s path]) : CGRectNull;
		CGColorRef c = [s fillColor];
		const CGRect f = [s frame];
		[sig appendFormat:@"%.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.3f", box.origin.x, box.origin.y, box.size.width, box.size.height,
		     f.origin.x, f.origin.y, f.size.width, f.size.height, [s opacity]];
		for (size_t i = 0; c != NULL && i < CGColorGetNumberOfComponents(c); i++) [sig appendFormat:@" %.4f", CGColorGetComponents(c)[i]];
		[sig appendString:@";"];
	}
	return sig;
}

/* (the most pixels a picture is drawn with, 16 M: 64 MB of it; a layer larger than that is left as it is) */
#define PICTURE_MAX (16.0 * 1024 * 1024)

static unsigned
picture(CALayer *layer, unsigned depth)
{
	static NSMapTable *drawn;
	unsigned shapes = 0, made = 0;
	CGFloat scale = 0;

	if (layer == nil || depth > 24) return 0;
	/* (kept: this file is built without ARC, and the table as made is autoreleased -- stored as it was, it was freed with
	 * the pool, and the next look at it took CollectionsPoster down in objc_msgSend, again and again) */
	if (drawn == nil) drawn = [[NSMapTable weakToStrongObjectsMapTable] retain];
	for (CALayer *s in [layer sublayers]) {
		if ([s isKindOfClass:[CAShapeLayer class]]) shapes++, scale = MAX(scale, [s contentsScale]);
	}
	NSString *sig = shapes >= 2 ? shapesOf(layer) : nil;
	NSString *had = [drawn objectForKey:layer];
	if (sig == nil) {
		/* (a layer drawn before that has not got its shapes any more: its picture taken away, the shape layers it has shown) */
		if (had != nil) {
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			[layer setContents:nil];
			for (CALayer *s in [layer sublayers]) {
				if ([s isKindOfClass:[CAShapeLayer class]]) [s setHidden:NO];
			}
			[CATransaction commit];
			[drawn removeObjectForKey:layer];
		}
	} else if ([sig isEqualToString:had]) {
		/* (a layer that keeps its picture: its shape layers hidden again, should SwiftUI have shown them since) */
		[CATransaction begin];
		[CATransaction setDisableActions:YES];
		for (CALayer *s in [layer sublayers]) {
			if ([s isKindOfClass:[CAShapeLayer class]] && ![s isHidden]) [s setHidden:YES];
		}
		[CATransaction commit];
	} else {
		const CGRect b = [layer bounds];
		const CGFloat k = scale > 0 ? scale : 2;
		/* (a size that is not a number, is nothing or is past PICTURE_MAX is not drawn) */
		const double fw = ceil(b.size.width * k), fh = ceil(b.size.height * k);
		const BOOL fits = isfinite(fw) && isfinite(fh) && fw > 0 && fh > 0 && fw * fh <= PICTURE_MAX;
		const size_t w = fits ? (size_t)fw : 0, h = fits ? (size_t)fh : 0;
		CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
		CGContextRef cx = w && h ? CGBitmapContextCreate(NULL, w, h, 8, 0, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little) : NULL;

		CGColorSpaceRelease(rgb);
		if (cx != NULL) {
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			/* (the shapes shown and the picture taken away for the drawing: renderInContext draws the layers as set) */
			[layer setContents:nil];
			[layer setShouldRasterize:NO];
			for (CALayer *s in [layer sublayers]) {
				if ([s isKindOfClass:[CAShapeLayer class]]) [s setHidden:NO];
			}
			CGContextTranslateCTM(cx, 0, (CGFloat)h);
			CGContextScaleCTM(cx, k, -k);
			CGContextTranslateCTM(cx, -b.origin.x, -b.origin.y);
			[layer renderInContext:cx];
			CGImageRef image = CGBitmapContextCreateImage(cx);
			[layer setContents:(__bridge id)image];
			[layer setContentsScale:k];
			for (CALayer *s in [layer sublayers]) {
				if ([s isKindOfClass:[CAShapeLayer class]]) [s setHidden:YES];
			}
			[CATransaction commit];
			CGImageRelease(image);
			CGContextRelease(cx);
			[drawn setObject:shapesOf(layer) forKey:layer];
			made++;
			say([NSString stringWithFormat:@"darwin: wallpaper: %u shape layers of a %.0fx%.0f layer drawn into a %zux%zu picture", shapes,
				 b.size.width, b.size.height, w, h]);
		}
	}
	for (CALayer *s in [layer sublayers]) made += picture(s, depth + 1);
	return made;
}

/*
 * A picture of one's own over the poster: a PNG built into this library (inj26.sh with WALLPAPER_PNG=FILE: section
 * __DATA,__darwin_wall -- the extension's sandbox need not let it read a file), else /darwin/share/wallpaper.png; shown by a layer of its own on top of every layer tree this process hands the window server, filling it (the picture
 * cut to the tree's shape, not stretched). Without the file, or with boot-arg wallpaper_picture=0, the poster as it is.
 */
#define PICTURE_PATH "/darwin/share/wallpaper.png"
#define PICTURE_NAME @"darwin-picture"

static CGImageRef
own_picture(void)
{
	static CGImageRef image;
	static BOOL tried;

	if (tried) return image;
	tried = YES;
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "wallpaper_picture=0") != NULL) return NULL;
	Dl_info me;
	unsigned long length = 0;
	const uint8_t *built = NULL;
	if (dladdr((const void *)own_picture, &me) != 0 && me.dli_fbase != NULL) {
		built = getsectiondata((const struct mach_header_64 *)me.dli_fbase, "__DATA", "__darwin_wall", &length);
	}
	CGDataProviderRef data = built != NULL && length > 8 ? CGDataProviderCreateWithData(NULL, built, length, NULL)
							     : CGDataProviderCreateWithFilename(PICTURE_PATH);
	if (data == NULL) return NULL;
	image = CGImageCreateWithPNGDataProvider(data, NULL, true, kCGRenderingIntentDefault);
	CGDataProviderRelease(data);
	say([NSString stringWithFormat:@"darwin: wallpaper: %s: %zux%zu", PICTURE_PATH, image != NULL ? CGImageGetWidth(image) : 0,
		 image != NULL ? CGImageGetHeight(image) : 0]);
	return image;
}

/* ROOT's own picture layer, made or kept on top and the size of ROOT */
static void
show_picture(CALayer *root, CGImageRef image)
{
	CALayer *mine = nil;

	for (CALayer *s in [root sublayers]) {
		if ([[s name] isEqualToString:PICTURE_NAME]) mine = s;
	}
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	if (mine == nil) {
		mine = [CALayer layer];
		[mine setName:PICTURE_NAME];
		[mine setContents:(__bridge id)image];
		[mine setContentsGravity:kCAGravityResizeAspectFill];
		[mine setMasksToBounds:YES];
		[mine setZPosition:1e6];
		[root addSublayer:mine];
		say([NSString stringWithFormat:@"darwin: wallpaper: the picture over a %.0fx%.0f %s", [root bounds].size.width,
			 [root bounds].size.height, class_getName([root class])]);
	} else if ([[root sublayers] lastObject] != mine) {
		[mine removeFromSuperlayer];
		[root addSublayer:mine];
	}
	if (!CGRectEqualToRect([mine frame], [root bounds])) [mine setFrame:[root bounds]];
	[CATransaction commit];
}

static void
look(void)
{
	Class window = NSClassFromString(@"UIWindow");
	SEL all = NSSelectorFromString(@"allWindowsIncludingInternalWindows:onlyVisibleWindows:");

	NSMutableArray *roots = [NSMutableArray array];

	if (window != Nil && [window respondsToSelector:all]) {
		for (id w in ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)(window, all, YES, NO)) {
			if ([w layer] != nil) [roots addObject:[w layer]];
		}
	}
	/* ... and every layer tree this process hands the window server outside a window: the poster's second instance draws
	 * the stripes it zooms while an application opens (896x1856) in a context of its own (+[CAContext allContexts]) */
	Class context = NSClassFromString(@"CAContext");
	SEL contexts = NSSelectorFromString(@"allContexts");
	if (context != Nil && [context respondsToSelector:contexts]) {
		for (id c in ((id (*)(id, SEL))objc_msgSend)(context, contexts)) {
			CALayer *l = [c respondsToSelector:@selector(layer)] ? ((CALayer * (*)(id, SEL))objc_msgSend)(c, @selector(layer)) : nil;
			if (l != nil && ![roots containsObject:l]) [roots addObject:l];
		}
	}
	/* (what was found, said when it changes: how many trees, and each layer with shape layers under it) */
	{
		static NSString *said;
		NSMutableString *now = [NSMutableString stringWithFormat:@"%lu trees", (unsigned long)[roots count]];
		NSMutableArray *stack = [NSMutableArray arrayWithArray:roots];
		while ([stack count] != 0 && [now length] < 900) {
			CALayer *l = [stack lastObject];
			unsigned shapes = 0;
			[stack removeLastObject];
			for (CALayer *s in [l sublayers]) {
				if ([s isKindOfClass:[CAShapeLayer class]]) shapes++;
				[stack addObject:s];
			}
			if (shapes != 0) [now appendFormat:@"; %u shapes under a %.0fx%.0f %s", shapes, [l bounds].size.width, [l bounds].size.height, class_getName([l class])];
		}
		if (![now isEqualToString:said]) {
			[said release];
			said = [now copy];
			say([NSString stringWithFormat:@"darwin: wallpaper: %s[%d]: %@", getprogname(), getpid(), now]);
		}
	}
	CGImageRef own = own_picture();
	for (CALayer *l in roots) {
		if (own != NULL && [l bounds].size.width > 0 && [l bounds].size.height > 0) show_picture(l, own);
		if (mode() == 2) {
			picture(l, 0);
		} else {
			rasterize(l, 0);
		}
	}
}

/*
 * Wallpaper animations and display links at full refresh rate.
 *
 * Layered CAML wallpapers (such as iPadOS 17/18's 7570.iPadOS_17) define their lock/home
 * state transitions as CASpringAnimation elements with no preferredFrameRateRange (0..0, 0).
 * On CoreAnimation's Metal path an animation that asks for no range is paced at 24 fps, so
 * the poster lags visibly behind Cover Sheet while Cover Sheet itself draws at 60 fps.
 * Upgrading those animations to 80..120 (which clamps to the panel's 60 Hz or 120 Hz rate)
 * and dropping sub-60 caps on CollectionsPoster's display links keeps poster transitions in
 * step with Cover Sheet. Opt out with wallpaper_anim_max=0 / dl_max=0.
 */
typedef struct {
	float minimum, maximum, preferred;
} wp_rate_range;

static void (*orig_wp_add_animation)(id, SEL, id, id);
static void (*orig_wp_set_fps)(id, SEL, long);
static void (*orig_wp_set_range)(id, SEL, wp_rate_range);
static BOOL wp_log_rates;
static unsigned wp_anim_logged, wp_dl_logged;

static BOOL
wp_boot_arg(const char *args, const char *word)
{
	const char *at = strstr(args, word);
	size_t n = strlen(word);

	return at != NULL && (at == args || at[-1] == ' ') && (at[n] == ' ' || at[n] == '\0');
}

static BOOL
wp_same_types(const char *a, const char *b)
{
	if (a == NULL || b == NULL) return NO;
	for (;;) {
		while (*a >= '0' && *a <= '9') a++;
		while (*b >= '0' && *b <= '9') b++;
		if (*a != *b) return NO;
		if (*a == 0) return YES;
		a++, b++;
	}
}

static void
wp_add_animation(id self, SEL selector, id animation, id key)
{
	SEL range_sel = @selector(preferredFrameRateRange);
	SEL set_range_sel = @selector(setPreferredFrameRateRange:);

	if (animation != nil && class_respondsToSelector(object_getClass(animation), set_range_sel)) {
		wp_rate_range asked = ((wp_rate_range (*)(id, SEL))objc_msgSend)(animation, range_sel);

		if (asked.maximum == 0 || asked.maximum < 120 || asked.minimum < 80) {
			if (wp_log_rates && wp_anim_logged++ < 25) {
				say([NSString stringWithFormat:@"darwin: wallpaper: animation %s (%@) %.0f..%.0f, %.0f -> 80..120, 120",
				    object_getClassName(animation), key ?: @"", asked.minimum, asked.maximum, asked.preferred]);
			}
			id copy = [animation copy];
			((void (*)(id, SEL, wp_rate_range))objc_msgSend)(copy, set_range_sel, (wp_rate_range){ 80, 120, 120 });
			orig_wp_add_animation(self, selector, copy, key);
			[copy release];
			return;
		}
	}
	orig_wp_add_animation(self, selector, animation, key);
}

static void
wp_set_fps(id self, SEL selector, long fps)
{
	if (fps > 0 && fps < 60) {
		if (wp_log_rates && wp_dl_logged++ < 25) {
			say([NSString stringWithFormat:@"darwin: wallpaper: display link %p fps %ld -> 0 (panel rate)", (void *)self, fps]);
		}
		fps = 0;
	}
	orig_wp_set_fps(self, selector, fps);
}

static void
wp_set_range(id self, SEL selector, wp_rate_range range)
{
	BOOL drop = (range.maximum > 0 && range.maximum < 60) ||
	    (range.preferred > 0 && range.preferred < 60) ||
	    (range.minimum >= 15 && range.minimum < 60 && range.preferred == 0);

	if (wp_log_rates && wp_dl_logged++ < 25) {
		say([NSString stringWithFormat:@"darwin: wallpaper: display link %p range %.0f..%.0f, %.0f%s",
		    (void *)self, range.minimum, range.maximum, range.preferred, drop ? " -> panel rate" : ""]);
	}
	if (drop) {
		range = (wp_rate_range){ 0, 0, 0 };
	}
	orig_wp_set_range(self, selector, range);
}

static void
install_rate_hooks(const char *args)
{
	wp_log_rates = wp_boot_arg(args, "touch_lat=1");
	if (!wp_boot_arg(args, "wallpaper_anim_max=0")) {
		Method add = class_getInstanceMethod(objc_getClass("CALayer"), @selector(addAnimation:forKey:));
		if (add != NULL) {
			orig_wp_add_animation = (void (*)(id, SEL, id, id))method_getImplementation(add);
			method_setImplementation(add, (IMP)wp_add_animation);
			say(@"darwin: wallpaper: poster animations ask for 80..120 a second (wallpaper_anim_max=0: as they were)");
		}
	}
	if (!wp_boot_arg(args, "dl_max=0")) {
		Class link = objc_getClass("CADisplayLink");
		Method fps = link ? class_getInstanceMethod(link, @selector(setPreferredFramesPerSecond:)) : NULL;
		Method range = link ? class_getInstanceMethod(link, @selector(setPreferredFrameRateRange:)) : NULL;

		if (fps != NULL) {
			orig_wp_set_fps = (void (*)(id, SEL, long))method_getImplementation(fps);
			method_setImplementation(fps, (IMP)wp_set_fps);
		}
		if (range != NULL && wp_same_types(method_getTypeEncoding(range), "v28@0:8{CAFrameRateRange=fff}16")) {
			orig_wp_set_range = (void (*)(id, SEL, wp_rate_range))method_getImplementation(range);
			method_setImplementation(range, (IMP)wp_set_range);
		}
	}
}

/*
 * Bit-exact fast path and frame pacing for PRRenderingDelegate unlockProgress updates.
 *
 * During Cover Sheet drags, SpringBoard sends unlockProgress XPC updates to CollectionsPoster
 * faster than SwiftUI's AttributeGraph + WallpaperKit can recompute the layered CAML tree
 * (10-17 ms per full update, rewriting 37 CALayer keypaths including CGImage/CGColor values).
 * Continuous XPC arrivals starve CollectionsPoster's main CFRunLoop so kCFRunLoopBeforeWaiting
 * never fires for seconds at a time, delaying CoreAnimation commits to 11-20 fps.
 *
 * Watching -[NSNumber/NSValue/NSObject CA_interpolateValue:byFraction:] paired with
 * -[CALayer setValue:forKeyPath:] captures the exact (v0, v1) endpoints of every scalar
 * property that varies with unlockProgress on the first full pass. Subsequent intermediate
 * progress-only updates apply those interpolated NSNumber values directly inside a disabled-
 * actions CATransaction followed by [CATransaction flush] (~0.5-1.5 ms) paced with a 10 ms
 * leading-edge + trailing-timer window, while endpoints, spring transitions (dur > 0), and
 * structural/orientation/appearance/backlight changes flush synchronously through the original
 * delegate. Opt out with poster_fast=0 (or legacy poster_coalesce=0).
 */
#define WP_FAST_MAX             64
#define WP_FAST_PACE_NS         10000000ull     /* 10 ms leading edge + trailing flush = locked 60 Hz */
#define WP_MAX_DELEGATES        8

typedef void (*wp_delegate_update_fn)(id, SEL, id, id, id);
static struct {
	Class cls;
	wp_delegate_update_fn orig;
} pr_delegates[WP_MAX_DELEGATES];
static unsigned pr_delegate_count;

struct wp_fast_entry {
	CALayer *layer;
	NSString *keypath;
	double v0;
	double v1;
};
static struct wp_fast_entry wp_fasts[WP_FAST_MAX];
static unsigned wp_fast_count;
static BOOL wp_fast_ready;
static BOOL wp_capturing;
static BOOL wp_applying;
static BOOL wp_in_update;

static uintptr_t wp_interp_ptr;
static double wp_interp_out;
static double wp_interp_v0;
static double wp_interp_v1;
static BOOL wp_interp_valid;

static void (*orig_wp_setval)(id, SEL, id, id);
static id (*orig_wp_interp_num)(id, SEL, id, float);
static id (*orig_wp_interp_val)(id, SEL, id, float);
static id (*orig_wp_interp_obj)(id, SEL, id, float);

static uintptr_t wp_fast_renderer;
static double wp_fast_backlight = -1.0;
static long wp_fast_orient = -1;
static long wp_fast_style = -1;
static uint64_t wp_last_apply_ns;
static BOOL wp_has_pending_p;
static double wp_pending_p;
static dispatch_source_t wp_trail_timer;

static unsigned wp_stat_calls, wp_stat_fast, wp_stat_paced, wp_stat_orig;
static uint64_t wp_stat_ns;

static wp_delegate_update_fn
pr_find_orig(id delegate)
{
	for (Class c = object_getClass(delegate); c != Nil; c = class_getSuperclass(c)) {
		for (unsigned i = 0; i < pr_delegate_count; i++) {
			if (pr_delegates[i].cls == c) return pr_delegates[i].orig;
		}
	}
	return pr_delegate_count ? pr_delegates[0].orig : NULL;
}

static uint64_t
wp_now_ns(void)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom;
}

static void
wp_maybe_log_stats(uint64_t now)
{
	if (!wp_log_rates || wp_stat_calls == 0) return;
	if (wp_stat_ns == 0) wp_stat_ns = now;
	if (now - wp_stat_ns >= 2000000000ull) {
		say([NSString stringWithFormat:@"darwin: wallpaper: PRRenderer: calls=%u fast=%u paced=%u orig=%u props=%u",
		    wp_stat_calls, wp_stat_fast, wp_stat_paced, wp_stat_orig, wp_fast_count]);
		wp_stat_calls = wp_stat_fast = wp_stat_paced = wp_stat_orig = 0;
		wp_stat_ns = now;
	}
}

static void
wp_cancel_pending(void)
{
	if (!wp_has_pending_p) return;
	wp_has_pending_p = NO;
	if (wp_trail_timer != NULL) {
		dispatch_source_set_timer(wp_trail_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
	}
}

static void
wp_invalidate_fast(void)
{
	wp_cancel_pending();
	for (unsigned i = 0; i < wp_fast_count; i++) {
		[wp_fasts[i].layer release];
		[wp_fasts[i].keypath release];
	}
	wp_fast_count = 0;
	wp_fast_ready = NO;
	wp_capturing = NO;
	wp_interp_valid = NO;
}

static id
wp_handle_interp(id (*orig)(id, SEL, id, float), id self, SEL sel, id to_val, float frac)
{
	id res = orig(self, sel, to_val, frac);

	if (wp_capturing && !wp_applying && [NSThread isMainThread]) {
		if ([self isKindOfClass:[NSNumber class]] && [to_val isKindOfClass:[NSNumber class]] &&
		    res != nil && [res isKindOfClass:[NSNumber class]]) {
			double a = [(NSNumber *)self doubleValue];
			double b = [(NSNumber *)to_val doubleValue];
			if (fabs(b - a) > 1e-6) {
				wp_interp_ptr = (uintptr_t)res;
				wp_interp_out = [(NSNumber *)res doubleValue];
				wp_interp_v0 = a;
				wp_interp_v1 = b;
				wp_interp_valid = YES;
			} else {
				wp_interp_valid = NO;
			}
		} else {
			wp_interp_valid = NO;
		}
	}
	return res;
}

static id wp_interp_num(id s, SEL c, id t, float f) { return wp_handle_interp(orig_wp_interp_num, s, c, t, f); }
static id wp_interp_val(id s, SEL c, id t, float f) { return wp_handle_interp(orig_wp_interp_val, s, c, t, f); }
static id wp_interp_obj(id s, SEL c, id t, float f) { return wp_handle_interp(orig_wp_interp_obj, s, c, t, f); }

static void
wp_setval(id self, SEL sel, id val, id kp)
{
	if (wp_capturing && !wp_applying && wp_interp_valid && val != nil &&
	    [val isKindOfClass:[NSNumber class]] &&
	    ((uintptr_t)val == wp_interp_ptr || fabs([(NSNumber *)val doubleValue] - wp_interp_out) < 1e-6) &&
	    kp != nil && [kp isKindOfClass:[NSString class]] && [NSThread isMainThread]) {
		NSString *s = (NSString *)kp;
		unsigned idx = wp_fast_count;
		for (unsigned i = 0; i < wp_fast_count; i++) {
			if (wp_fasts[i].layer == (CALayer *)self && [wp_fasts[i].keypath isEqualToString:s]) {
				idx = i;
				break;
			}
		}
		if (idx == wp_fast_count && wp_fast_count < WP_FAST_MAX) {
			wp_fasts[idx].layer = [(CALayer *)self retain];
			wp_fasts[idx].keypath = [s copy];
			wp_fast_count++;
		}
		if (idx < wp_fast_count) {
			wp_fasts[idx].v0 = wp_interp_v0;
			wp_fasts[idx].v1 = wp_interp_v1;
		}
		wp_interp_valid = NO;
	}
	orig_wp_setval(self, sel, val, kp);
}

static BOOL
wp_apply_fast_now(double p)
{
	if (!wp_fast_ready || wp_fast_count == 0 || orig_wp_setval == NULL) return NO;
	for (unsigned i = 0; i < wp_fast_count; i++) {
		if ([wp_fasts[i].layer superlayer] == nil) {
			wp_invalidate_fast();
			return NO;
		}
	}
	wp_applying = YES;
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	for (unsigned i = 0; i < wp_fast_count; i++) {
		double v = wp_fasts[i].v0 + (wp_fasts[i].v1 - wp_fasts[i].v0) * p;
		orig_wp_setval(wp_fasts[i].layer, @selector(setValue:forKeyPath:), [NSNumber numberWithDouble:v], wp_fasts[i].keypath);
	}
	[CATransaction commit];
	[CATransaction flush];
	wp_applying = NO;
	wp_last_apply_ns = wp_now_ns();
	wp_stat_fast++;
	wp_maybe_log_stats(wp_last_apply_ns);
	return YES;
}

static void
wp_delegate_did_update(id self, SEL selector, id renderer, id env, id trans)
{
	wp_delegate_update_fn orig = pr_find_orig(self);

	if (orig == NULL) return;
	if (wp_in_update || ![NSThread isMainThread]) {
		orig(self, selector, renderer, env, trans);
		return;
	}
	wp_stat_calls++;

	SEL prog_sel = @selector(unlockProgress);
	SEL bl_sel = @selector(backlightProgress);
	SEL ori_sel = @selector(interfaceOrientation);
	SEL tc_sel = @selector(traitCollection);
	SEL sty_sel = @selector(userInterfaceStyle);
	SEL act_sel = @selector(actions);
	SEL sig_sel = @selector(significantEvent);
	SEL anim_sel = @selector(animationSettings);
	SEL dur_sel = @selector(duration);
	SEL diff_sel = @selector(settingsDiff);
	SEL prog_diff_sel = @selector(pr_unlockProgressDidChange);

	BOOL has_prog = env != nil && [env respondsToSelector:prog_sel];
	double p = has_prog ? ((double (*)(id, SEL))objc_msgSend)(env, prog_sel) : -1.0;
	double bl = (env != nil && [env respondsToSelector:bl_sel]) ? ((double (*)(id, SEL))objc_msgSend)(env, bl_sel) : -1.0;
	long ori = (env != nil && [env respondsToSelector:ori_sel]) ? ((long (*)(id, SEL))objc_msgSend)(env, ori_sel) : -1;
	id tc = (env != nil && [env respondsToSelector:tc_sel]) ? ((id (*)(id, SEL))objc_msgSend)(env, tc_sel) : nil;
	long sty = (tc != nil && [tc respondsToSelector:sty_sel]) ? ((long (*)(id, SEL))objc_msgSend)(tc, sty_sel) : -1;

	id actions = (trans != nil && [trans respondsToSelector:act_sel]) ? ((id (*)(id, SEL))objc_msgSend)(trans, act_sel) : nil;
	unsigned long sig = (trans != nil && [trans respondsToSelector:sig_sel]) ?
	    ((unsigned long (*)(id, SEL))objc_msgSend)(trans, sig_sel) : 0;
	id anim = (trans != nil && [trans respondsToSelector:anim_sel]) ? ((id (*)(id, SEL))objc_msgSend)(trans, anim_sel) : nil;
	double dur = (anim != nil && [anim respondsToSelector:dur_sel]) ? ((double (*)(id, SEL))objc_msgSend)(anim, dur_sel) : 0.0;
	id diff = (trans != nil && [trans respondsToSelector:diff_sel]) ? ((id (*)(id, SEL))objc_msgSend)(trans, diff_sel) : nil;
	BOOL diff_ok = (diff == nil) || ![diff respondsToSelector:prog_diff_sel] ||
	    ((BOOL (*)(id, SEL))objc_msgSend)(diff, prog_diff_sel);

	uintptr_t rptr = (uintptr_t)renderer;
	BOOL meta_changed = (wp_fast_renderer != 0 && wp_fast_renderer != rptr) ||
	    (wp_fast_orient >= 0 && ori >= 0 && wp_fast_orient != ori) ||
	    (wp_fast_style >= 0 && sty >= 0 && wp_fast_style != sty) ||
	    (wp_fast_backlight >= 0.0 && bl >= 0.0 && fabs(wp_fast_backlight - bl) > 0.005);
	if (meta_changed) wp_invalidate_fast();
	wp_fast_renderer = rptr;
	if (bl >= 0.0) wp_fast_backlight = bl;
	if (ori >= 0) wp_fast_orient = ori;
	if (sty >= 0) wp_fast_style = sty;

	if (!wp_fast_ready && wp_fast_count > 0) {
		wp_fast_ready = YES;
		wp_capturing = NO;
		if (wp_log_rates) {
			say([NSString stringWithFormat:@"darwin: wallpaper: fast path ready (%u scalar properties)", wp_fast_count]);
		}
	}

	BOOL is_endpoint = !has_prog || p <= 0.002 || p >= 0.998;
	BOOL progress_only = !is_endpoint && (actions == nil || [actions count] == 0) && sig == 0 && dur <= 0.001 && diff_ok;

	if (progress_only && wp_fast_ready) {
		uint64_t now = wp_now_ns();
		if (wp_last_apply_ns == 0 || (now - wp_last_apply_ns) >= WP_FAST_PACE_NS) {
			wp_cancel_pending();
			if (wp_apply_fast_now(p)) return;
		} else {
			BOOL was = wp_has_pending_p;
			wp_pending_p = p;
			wp_has_pending_p = YES;
			wp_stat_paced++;
			if (!was && wp_trail_timer != NULL) {
				uint64_t wait_ns = WP_FAST_PACE_NS - (now - wp_last_apply_ns);
				dispatch_source_set_timer(wp_trail_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)wait_ns),
				    DISPATCH_TIME_FOREVER, 500000ull);
			}
			wp_maybe_log_stats(now);
			return;
		}
	}

	wp_cancel_pending();
	BOOL structural = (actions != nil && [actions count] > 0) || sig != 0 || !diff_ok;
	if (structural && !is_endpoint) wp_invalidate_fast();
	wp_interp_valid = NO;
	if (!wp_fast_ready) wp_capturing = YES;
	wp_in_update = YES;
	orig(self, selector, renderer, env, trans);
	wp_in_update = NO;
	[CATransaction flush];
	wp_last_apply_ns = wp_now_ns();
	wp_stat_orig++;
	wp_maybe_log_stats(wp_last_apply_ns);
}

static BOOL
wp_delegate_method_ok(Method m)
{
	char ret[16] = "", a2[16] = "", a3[16] = "", a4[16] = "";

	if (m == NULL || method_getNumberOfArguments(m) != 5) return NO;
	method_getReturnType(m, ret, sizeof(ret));
	method_getArgumentType(m, 2, a2, sizeof(a2));
	method_getArgumentType(m, 3, a3, sizeof(a3));
	method_getArgumentType(m, 4, a4, sizeof(a4));
	return ret[0] == 'v' && a2[0] == '@' && a3[0] == '@' && a4[0] == '@';
}

static BOOL
wp_interp_method_ok(Method m)
{
	char ret[16] = "", a2[16] = "", a3[16] = "";

	if (m == NULL || method_getNumberOfArguments(m) != 4) return NO;
	method_getReturnType(m, ret, sizeof(ret));
	method_getArgumentType(m, 2, a2, sizeof(a2));
	method_getArgumentType(m, 3, a3, sizeof(a3));
	return ret[0] == '@' && a2[0] == '@' && a3[0] == 'f';
}

static const char *
wp_main_executable_image(void)
{
	uint32_t n = _dyld_image_count();

	for (uint32_t i = 0; i < n; i++) {
		const struct mach_header *mh = _dyld_get_image_header(i);
		if (mh != NULL && mh->filetype == MH_EXECUTE) {
			return _dyld_get_image_name(i);
		}
	}
	return _dyld_get_image_name(0);
}

static BOOL
pr_try_hook_class(Class cls, SEL sel)
{
	if (cls == Nil || pr_delegate_count >= WP_MAX_DELEGATES) return NO;
	for (unsigned i = 0; i < pr_delegate_count; i++) {
		if (pr_delegates[i].cls == cls) return NO;
	}
	unsigned int nm = 0;
	Method *ms = class_copyMethodList(cls, &nm);
	BOOL hooked = NO;
	if (ms != NULL) {
		for (unsigned int j = 0; j < nm; j++) {
			if (method_getName(ms[j]) == sel && wp_delegate_method_ok(ms[j])) {
				pr_delegates[pr_delegate_count].cls = cls;
				pr_delegates[pr_delegate_count].orig = (wp_delegate_update_fn)method_getImplementation(ms[j]);
				method_setImplementation(ms[j], (IMP)wp_delegate_did_update);
				pr_delegate_count++;
				say([NSString stringWithFormat:@"darwin: wallpaper: delegate [%s renderer:didUpdateEnvironment:withTransition:] bit-exact fast path active (poster_fast=0: as it was)",
				    class_getName(cls)]);
				hooked = YES;
				break;
			}
		}
		free(ms);
	}
	return hooked;
}

static void
install_pr_fastpath(const char *args)
{
	if (wp_boot_arg(args, "poster_fast=0") || wp_boot_arg(args, "poster_coalesce=0")) {
		say(@"darwin: wallpaper: PRRenderer fast path disabled (poster_fast=0)");
		return;
	}
	SEL sel = @selector(renderer:didUpdateEnvironment:withTransition:);
	/* Scan classes declared by the main poster extension binary itself (DYLD_INSERT_LIBRARIES may occupy dyld index 0). */
	const char *main_img = wp_main_executable_image();
	if (main_img != NULL) {
		unsigned int nc = 0;
		const char **names = objc_copyClassNamesForImage(main_img, &nc);
		if (names != NULL) {
			for (unsigned int i = 0; i < nc && pr_delegate_count < WP_MAX_DELEGATES; i++) {
				pr_try_hook_class(objc_getClass(names[i]), sel);
			}
			free(names);
		}
	}
	if (pr_delegate_count == 0) {
		pr_try_hook_class(objc_getClass("_TtC17CollectionsPoster31CollectionsPosterRenderDelegate"), sel);
	}
	if (pr_delegate_count == 0) {
		say(@"darwin: wallpaper: PRRenderer delegate hook skipped (no class implements renderer:didUpdateEnvironment:withTransition:)");
		return;
	}

	Method sv = class_getInstanceMethod(objc_getClass("CALayer"), @selector(setValue:forKeyPath:));
	if (sv != NULL) {
		orig_wp_setval = (void (*)(id, SEL, id, id))method_setImplementation(sv, (IMP)wp_setval);
	}
	SEL isel = @selector(CA_interpolateValue:byFraction:);
	Class c_num = objc_getClass("NSNumber"), c_val = objc_getClass("NSValue"), c_obj = objc_getClass("NSObject");
	Method mn = c_num ? class_getInstanceMethod(c_num, isel) : NULL;
	Method mv = c_val ? class_getInstanceMethod(c_val, isel) : NULL;
	Method mo = c_obj ? class_getInstanceMethod(c_obj, isel) : NULL;
	if (mn != NULL && mn != mv && mn != mo && wp_interp_method_ok(mn)) {
		orig_wp_interp_num = (id (*)(id, SEL, id, float))method_setImplementation(mn, (IMP)wp_interp_num);
	}
	if (mv != NULL && mv != mo && wp_interp_method_ok(mv)) {
		orig_wp_interp_val = (id (*)(id, SEL, id, float))method_setImplementation(mv, (IMP)wp_interp_val);
	}
	if (mo != NULL && wp_interp_method_ok(mo)) {
		orig_wp_interp_obj = (id (*)(id, SEL, id, float))method_setImplementation(mo, (IMP)wp_interp_obj);
	}

	wp_trail_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	if (wp_trail_timer != NULL) {
		dispatch_source_set_timer(wp_trail_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
		dispatch_source_set_event_handler(wp_trail_timer, ^{
			if (wp_has_pending_p) {
				double p = wp_pending_p;
				wp_has_pending_p = NO;
				wp_apply_fast_now(p);
			}
		});
		dispatch_resume(wp_trail_timer);
	}
}

/*
 * Dynamic Metal drawable scaling for MercuryPosterExtension (iOS 18 fluid wallpaper).
 *
 * MercuryPosterExtension renders a full-screen fluid shader in a single Metal pass per frame.
 * At native 2x Retina (828x1792 = 1.48M px) on Adreno 618 sysmem, each frame takes 27-38 ms of
 * GPU time, stalling -[ArcturusCommandBuffer commit] inside DarwinGPUUserClient::submit()
 * gpuWait() for 25-31 ms (~22-29 fps, 56-78 ms latency). Dropping CAMetalLayer's drawableSize
 * to a 400k-pixel budget (414x896 = 1.0x on iPhone11,8) ONLY while animating cuts GPU time to
 * 8.3-11 ms (0.3 ms commit block, locked 60.0 fps); the moment WallpaperMetalView's display
 * link pauses or unlockProgress settles at an endpoint, native 2x resolution is restored
 * synchronously before runningboardd suspends the extension so the static Lock/Home screen
 * stays razor-sharp. Opt out with wallpaper_metal_scale=0, or force a fixed scale with
 * wallpaper_metal_scale=N (e.g. 1.0 or 1.25).
 */
#define WP_METAL_MAX_FAST_PIXELS 400000.0

static id (*orig_ml_next)(id, SEL);
static void (*orig_ml_set_dsize)(id, SEL, CGSize);
static void (*orig_ml_set_scale)(id, SEL, CGFloat);
static id (*orig_ml_dl_create)(id, SEL, id, SEL);
static void (*orig_ml_dl_set_paused)(id, SEL, BOOL);
static void (*orig_ml_dl_invalidate)(id, SEL);
static void (*orig_ml_update)(id, SEL, id, id, id);

static BOOL ml_fast_mode;
static BOOL ml_in_settle;
static double ml_forced_scale;
static CGFloat ml_native_scale = 2.0;
static CALayer *ml_layer;
static uintptr_t ml_dl_ptr;
static id ml_dl_target; /* unretained: WallpaperMetalView owns the CADisplayLink */
static SEL ml_dl_sel;
static unsigned ml_sharp_frames;

static CGSize
ml_fast_size_for_bounds(CGRect b)
{
	double bw = b.size.width, bh = b.size.height;
	double s;

	if (bw <= 0.0 || bh <= 0.0) return (CGSize){ 0, 0 };
	if (ml_forced_scale > 0.0) {
		s = ml_forced_scale;
	} else {
		s = 1.0;
		if (bw * bh > WP_METAL_MAX_FAST_PIXELS) {
			s = sqrt(WP_METAL_MAX_FAST_PIXELS / (bw * bh));
		}
	}
	if (s > ml_native_scale) s = ml_native_scale;
	return CGSizeMake(round(bw * s), round(bh * s));
}

static void
ml_apply_res(CALayer *layer, BOOL fast)
{
	if (layer == nil || orig_ml_set_scale == NULL || orig_ml_set_dsize == NULL) return;
	CGRect b = [layer bounds];
	if (b.size.width <= 0.0 || b.size.height <= 0.0) return;
	CGSize target_size = fast ? ml_fast_size_for_bounds(b)
	                          : CGSizeMake(round(b.size.width * ml_native_scale), round(b.size.height * ml_native_scale));
	CGFloat target_scale = fast ? (target_size.width / b.size.width) : ml_native_scale;
	CGSize cur_ds = ((CGSize (*)(id, SEL))objc_msgSend)(layer, @selector(drawableSize));

	if (fabs([layer contentsScale] - target_scale) > 0.01) {
		orig_ml_set_scale(layer, @selector(setContentsScale:), target_scale);
	}
	if (fabs(cur_ds.width - target_size.width) > 1.0 || fabs(cur_ds.height - target_size.height) > 1.0) {
		orig_ml_set_dsize(layer, @selector(setDrawableSize:), target_size);
	}
}

static void
ml_trigger_sharp_settle(void)
{
	if (!ml_fast_mode || ml_in_settle || ml_forced_scale > 0.0) return;
	ml_fast_mode = NO;
	ml_in_settle = YES;
	ml_apply_res(ml_layer, NO);
	if (ml_dl_target != nil && ml_dl_sel != NULL) {
		((void (*)(id, SEL))objc_msgSend)(ml_dl_target, ml_dl_sel);
	}
	ml_in_settle = NO;
}

static id
ml_next_drawable(id self, SEL sel)
{
	if ([NSThread isMainThread]) {
		if (ml_layer != (CALayer *)self) {
			[ml_layer release];
			ml_layer = [(CALayer *)self retain];
		}
		ml_apply_res((CALayer *)self, ml_fast_mode || ml_forced_scale > 0.0);
		if (!ml_fast_mode && ml_forced_scale <= 0.0) {
			ml_sharp_frames++;
		}
	}
	return orig_ml_next(self, sel);
}

static void
ml_set_drawable_size(id self, SEL sel, CGSize sz)
{
	if ([NSThread isMainThread]) {
		if (ml_layer != (CALayer *)self) {
			[ml_layer release];
			ml_layer = [(CALayer *)self retain];
		}
		if (ml_fast_mode || ml_forced_scale > 0.0) {
			CGSize fs = ml_fast_size_for_bounds([(CALayer *)self bounds]);
			if (fs.width > 0.0 && (sz.width > fs.width + 1.0 || sz.height > fs.height + 1.0)) {
				sz = fs;
			}
		}
	}
	orig_ml_set_dsize(self, sel, sz);
}

static void
ml_set_contents_scale(id self, SEL sel, CGFloat sc)
{
	static Class metal_cls;
	if (metal_cls == Nil) metal_cls = objc_getClass("CAMetalLayer");
	if (metal_cls != Nil && [self isKindOfClass:metal_cls] && [NSThread isMainThread]) {
		if (sc > 1.0 && !ml_fast_mode && ml_forced_scale <= 0.0) {
			ml_native_scale = sc;
		}
		if (ml_fast_mode || ml_forced_scale > 0.0) {
			CGRect b = [(CALayer *)self bounds];
			CGSize fs = ml_fast_size_for_bounds(b);
			if (fs.width > 0.0) sc = fs.width / b.size.width;
		}
	}
	orig_ml_set_scale(self, sel, sc);
}

static id
ml_dl_create(id self, SEL sel, id target, SEL dl_sel)
{
	id dl = orig_ml_dl_create(self, sel, target, dl_sel);

	if (dl != nil && target != nil && dl_sel != NULL &&
	    strstr(object_getClassName(target), "WallpaperMetalView") != NULL) {
		ml_dl_ptr = (uintptr_t)dl;
		ml_dl_target = target;
		ml_dl_sel = dl_sel;
	}
	return dl;
}

static void
ml_dl_set_paused(id self, SEL sel, BOOL paused)
{
	if ([NSThread isMainThread] && (uintptr_t)self == ml_dl_ptr && ml_forced_scale <= 0.0) {
		if (!paused && !ml_in_settle) {
			ml_fast_mode = YES;
		} else if (paused && ml_fast_mode) {
			ml_trigger_sharp_settle();
		}
	}
	orig_ml_dl_set_paused(self, sel, paused);
}

static void
ml_dl_invalidate(id self, SEL sel)
{
	if ((uintptr_t)self == ml_dl_ptr) {
		ml_dl_ptr = 0;
		ml_dl_target = nil;
		ml_dl_sel = NULL;
	}
	orig_ml_dl_invalidate(self, sel);
}

static void
ml_delegate_did_update(id self, SEL sel, id renderer, id env, id trans)
{
	if (![NSThread isMainThread] || ml_forced_scale > 0.0) {
		orig_ml_update(self, sel, renderer, env, trans);
		return;
	}
	SEL prog_sel = @selector(unlockProgress);
	SEL anim_sel = @selector(animationSettings);
	SEL dur_sel = @selector(duration);
	BOOL has_prog = env != nil && [env respondsToSelector:prog_sel];
	double p = has_prog ? ((double (*)(id, SEL))objc_msgSend)(env, prog_sel) : -1.0;
	id anim = (trans != nil && [trans respondsToSelector:anim_sel]) ? ((id (*)(id, SEL))objc_msgSend)(trans, anim_sel) : nil;
	double dur = (anim != nil && [anim respondsToSelector:dur_sel]) ? ((double (*)(id, SEL))objc_msgSend)(anim, dur_sel) : 0.0;
	BOOL endpoint = has_prog && (p <= 0.002 || p >= 0.998) && dur <= 0.001;

	if ((has_prog && p > 0.002 && p < 0.998) || dur > 0.001) {
		ml_fast_mode = YES;
		orig_ml_update(self, sel, renderer, env, trans);
		return;
	}
	if (endpoint && ml_fast_mode) {
		BOOL dl_paused = (ml_dl_ptr == 0) ||
		    ((BOOL (*)(id, SEL))objc_msgSend)((id)ml_dl_ptr, @selector(isPaused));
		if (dl_paused) {
			unsigned before = ml_sharp_frames;
			ml_fast_mode = NO;
			ml_apply_res(ml_layer, NO);
			orig_ml_update(self, sel, renderer, env, trans);
			if (ml_sharp_frames == before && ml_dl_target != nil && ml_dl_sel != NULL) {
				ml_in_settle = YES;
				((void (*)(id, SEL))objc_msgSend)(ml_dl_target, ml_dl_sel);
				ml_in_settle = NO;
			}
			return;
		}
	}
	orig_ml_update(self, sel, renderer, env, trans);
}

static void
install_metal_scale_hook(const char *args)
{
	const char *at = strstr(args, "wallpaper_metal_scale=");

	if (at != NULL && (at == args || at[-1] == ' ')) {
		double v = atof(at + strlen("wallpaper_metal_scale="));
		if (v <= 0.0) {
			say(@"darwin: wallpaper: dynamic Metal resolution scaling disabled (wallpaper_metal_scale=0)");
			return;
		}
		ml_forced_scale = v;
	}

	Class ml = objc_getClass("CAMetalLayer");
	Method mn = ml ? class_getInstanceMethod(ml, @selector(nextDrawable)) : NULL;
	Method md = ml ? class_getInstanceMethod(ml, @selector(setDrawableSize:)) : NULL;
	Method ms = class_getInstanceMethod(objc_getClass("CALayer"), @selector(setContentsScale:));
	if (mn == NULL || md == NULL || ms == NULL) return;

	orig_ml_next = (id (*)(id, SEL))method_setImplementation(mn, (IMP)ml_next_drawable);
	orig_ml_set_dsize = (void (*)(id, SEL, CGSize))method_setImplementation(md, (IMP)ml_set_drawable_size);
	orig_ml_set_scale = (void (*)(id, SEL, CGFloat))method_setImplementation(ms, (IMP)ml_set_contents_scale);

	Class dl = objc_getClass("CADisplayLink");
	Method mc = dl ? class_getClassMethod(dl, @selector(displayLinkWithTarget:selector:)) : NULL;
	Method mp = dl ? class_getInstanceMethod(dl, @selector(setPaused:)) : NULL;
	Method mi = dl ? class_getInstanceMethod(dl, @selector(invalidate)) : NULL;
	if (mc != NULL) orig_ml_dl_create = (id (*)(id, SEL, id, SEL))method_setImplementation(mc, (IMP)ml_dl_create);
	if (mp != NULL) orig_ml_dl_set_paused = (void (*)(id, SEL, BOOL))method_setImplementation(mp, (IMP)ml_dl_set_paused);
	if (mi != NULL) orig_ml_dl_invalidate = (void (*)(id, SEL))method_setImplementation(mi, (IMP)ml_dl_invalidate);

	SEL usel = @selector(renderer:didUpdateEnvironment:withTransition:);
	const char *main_img = wp_main_executable_image();
	if (main_img != NULL) {
		unsigned int nc = 0;
		const char **names = objc_copyClassNamesForImage(main_img, &nc);
		if (names != NULL) {
			for (unsigned int i = 0; i < nc && orig_ml_update == NULL; i++) {
				Class cls = objc_getClass(names[i]);
				unsigned int nm = 0;
				Method *ms2 = cls ? class_copyMethodList(cls, &nm) : NULL;
				for (unsigned int j = 0; j < nm; j++) {
					if (method_getName(ms2[j]) == usel && wp_delegate_method_ok(ms2[j])) {
						orig_ml_update = (void (*)(id, SEL, id, id, id))method_setImplementation(ms2[j], (IMP)ml_delegate_did_update);
						break;
					}
				}
				free(ms2);
			}
			free(names);
		}
	}
	if (ml_forced_scale > 0.0) {
		say([NSString stringWithFormat:@"darwin: wallpaper: %s Metal drawable fixed at %.2fx (wallpaper_metal_scale=0: native)",
		    getprogname(), ml_forced_scale]);
	} else {
		say([NSString stringWithFormat:@"darwin: wallpaper: %s dynamic Metal scaling active (<=400k px in motion, native Retina at rest; wallpaper_metal_scale=0: native)",
		    getprogname()]);
	}
}

__attribute__((constructor)) static void
start(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *prog = getprogname();
	BOOL is_mercury = prog != NULL && strcmp(prog, "MercuryPosterExtension") == 0;

	sysctlbyname("kern.bootargs", args, &size, NULL, 0);
	install_rate_hooks(args);
	if (is_mercury) {
		install_metal_scale_hook(args);
		return;
	}
	install_pr_fastpath(args);
	if (wp_boot_arg(args, "wallpaper_raster=0")) {
		say(@"darwin: wallpaper: shapes left as they are (wallpaper_raster=0)");
		return;
	}
	static dispatch_source_t timer;
	static unsigned ticks;
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(timer, ^{
		/* (every second for a minute, then every fifth) */
		if (++ticks <= 60 || ticks % 5 == 0) look();
	});
	dispatch_resume(timer);
}
