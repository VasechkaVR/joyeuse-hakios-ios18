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
 * Coalesce redundant PRRenderingDelegate unlockProgress updates in poster extensions.
 *
 * During Cover Sheet drags, SpringBoard delivers bursty unlockProgress XPC updates to
 * CollectionsPoster faster than SwiftUI's AttributeGraph + WallpaperKit can apply them.
 * Deferring intermediate progress-only updates to a kCFRunLoopBeforeWaiting observer just
 * before CoreAnimation's CATransaction commit (order 1999999 < 2000000) collapses queued
 * bursts within each runloop turn into a single update with the latest progress value and
 * zero timer latency, while structural transitions and endpoints flush synchronously.
 * Opt out with poster_coalesce=0.
 */
#define WP_CA_COMMIT_ORDER      2000000
#define WP_MIN_PROGRESS_DELTA   0.0005
#define WP_MAX_DELEGATES        8

typedef void (*wp_delegate_update_fn)(id, SEL, id, id, id);
static struct {
	Class cls;
	wp_delegate_update_fn orig;
} pr_delegates[WP_MAX_DELEGATES];
static unsigned pr_delegate_count;

static id pr_pending_delegate;
static id pr_pending_renderer;
static id pr_pending_env;
static id pr_pending_trans;
static BOOL pr_has_pending;
static BOOL pr_flushing;
static double pr_last_progress = -1.0;
static CFRunLoopObserverRef pr_observer;
static unsigned pr_calls, pr_flushed, pr_coalesced, pr_skipped;
static uint64_t pr_total_us, pr_stat_ns;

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
pr_clear_pending(void)
{
	if (!pr_has_pending) return;
	pr_has_pending = NO;
	[pr_pending_delegate release]; pr_pending_delegate = nil;
	[pr_pending_renderer release]; pr_pending_renderer = nil;
	[pr_pending_env release];      pr_pending_env = nil;
	[pr_pending_trans release];    pr_pending_trans = nil;
}

static void
pr_maybe_log_stats(uint64_t now)
{
	if (!wp_log_rates || pr_calls == 0) return;
	if (pr_stat_ns == 0) pr_stat_ns = now;
	if (now - pr_stat_ns >= 2000000000ull) {
		double avg = pr_flushed ? (double)pr_total_us / (1000.0 * pr_flushed) : 0.0;
		say([NSString stringWithFormat:@"darwin: wallpaper: PRRenderer: calls=%u flushed=%u coalesced=%u skipped=%u avg=%.1fms",
		    pr_calls, pr_flushed, pr_coalesced, pr_skipped, avg]);
		pr_calls = pr_flushed = pr_coalesced = pr_skipped = 0;
		pr_total_us = 0;
		pr_stat_ns = now;
	}
}

static void
pr_flush_pending(void)
{
	if (!pr_has_pending || pr_flushing) return;
	id d = pr_pending_delegate;
	id r = pr_pending_renderer;
	id e = pr_pending_env;
	id t = pr_pending_trans;
	pr_pending_delegate = nil;
	pr_pending_renderer = nil;
	pr_pending_env = nil;
	pr_pending_trans = nil;
	pr_has_pending = NO;

	wp_delegate_update_fn orig = pr_find_orig(d);
	if (orig == NULL) {
		[d release]; [r release]; [e release]; [t release];
		return;
	}
	SEL prog_sel = @selector(unlockProgress);
	if (e != nil && [e respondsToSelector:prog_sel]) {
		pr_last_progress = ((double (*)(id, SEL))objc_msgSend)(e, prog_sel);
	}
	uint64_t t0 = wp_now_ns();
	pr_flushing = YES;
	orig(d, @selector(renderer:didUpdateEnvironment:withTransition:), r, e, t);
	pr_flushing = NO;
	uint64_t t1 = wp_now_ns();
	pr_total_us += (t1 - t0) / 1000;
	pr_flushed++;
	[d release];
	[r release];
	[e release];
	[t release];
	pr_maybe_log_stats(t1);
}

static void
pr_before_commit(CFRunLoopObserverRef obs, CFRunLoopActivity activity, void *info)
{
	(void)obs;
	(void)activity;
	(void)info;
	pr_flush_pending();
}

static void
wp_delegate_did_update(id self, SEL selector, id renderer, id env, id trans)
{
	wp_delegate_update_fn orig = pr_find_orig(self);

	if (orig == NULL) return;
	if (pr_flushing || ![NSThread isMainThread]) {
		orig(self, selector, renderer, env, trans);
		return;
	}
	pr_calls++;

	SEL prog_sel = @selector(unlockProgress);
	BOOL has_prog = env != nil && [env respondsToSelector:prog_sel];
	double p = has_prog ? ((double (*)(id, SEL))objc_msgSend)(env, prog_sel) : -1.0;

	SEL act_sel = @selector(actions);
	SEL sig_sel = @selector(significantEvent);
	SEL anim_sel = @selector(animationSettings);
	SEL dur_sel = @selector(duration);
	SEL diff_sel = @selector(settingsDiff);
	SEL prog_diff_sel = @selector(pr_unlockProgressDidChange);

	id actions = (trans != nil && [trans respondsToSelector:act_sel]) ? ((id (*)(id, SEL))objc_msgSend)(trans, act_sel) : nil;
	unsigned long sig = (trans != nil && [trans respondsToSelector:sig_sel]) ?
	    ((unsigned long (*)(id, SEL))objc_msgSend)(trans, sig_sel) : 0;
	id anim = (trans != nil && [trans respondsToSelector:anim_sel]) ? ((id (*)(id, SEL))objc_msgSend)(trans, anim_sel) : nil;
	double dur = (anim != nil && [anim respondsToSelector:dur_sel]) ? ((double (*)(id, SEL))objc_msgSend)(anim, dur_sel) : 0.0;
	id diff = (trans != nil && [trans respondsToSelector:diff_sel]) ? ((id (*)(id, SEL))objc_msgSend)(trans, diff_sel) : nil;
	BOOL diff_ok = (diff == nil) || ![diff respondsToSelector:prog_diff_sel] ||
	    ((BOOL (*)(id, SEL))objc_msgSend)(diff, prog_diff_sel);

	BOOL is_endpoint = !has_prog || p <= 0.002 || p >= 0.998;
	BOOL progress_only = !is_endpoint && (actions == nil || [actions count] == 0) && sig == 0 && dur <= 0.001 && diff_ok;

	if (progress_only && !pr_has_pending && pr_last_progress >= 0.0 && fabs(p - pr_last_progress) < WP_MIN_PROGRESS_DELTA) {
		pr_skipped++;
		pr_maybe_log_stats(wp_now_ns());
		return;
	}
	if (!progress_only || pr_observer == NULL) {
		pr_clear_pending();
		if (has_prog) pr_last_progress = p;
		uint64_t t0 = wp_now_ns();
		pr_flushing = YES;
		orig(self, selector, renderer, env, trans);
		pr_flushing = NO;
		uint64_t t1 = wp_now_ns();
		pr_total_us += (t1 - t0) / 1000;
		pr_flushed++;
		pr_maybe_log_stats(t1);
		return;
	}

	if (pr_has_pending) pr_coalesced++;
	id new_d = [self retain];
	id new_r = [renderer retain];
	id new_e = [env retain];
	id new_t = [trans retain];
	[pr_pending_delegate release];
	[pr_pending_renderer release];
	[pr_pending_env release];
	[pr_pending_trans release];
	pr_pending_delegate = new_d;
	pr_pending_renderer = new_r;
	pr_pending_env = new_e;
	pr_pending_trans = new_t;
	pr_has_pending = YES;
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
				say([NSString stringWithFormat:@"darwin: wallpaper: delegate [%s renderer:didUpdateEnvironment:withTransition:] coalescing active (poster_coalesce=0: as it was)",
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
install_pr_coalescer(const char *args)
{
	if (wp_boot_arg(args, "poster_coalesce=0")) {
		say(@"darwin: wallpaper: PRRenderer unlockProgress coalescing disabled (poster_coalesce=0)");
		return;
	}
	SEL sel = @selector(renderer:didUpdateEnvironment:withTransition:);
	/* Fast path: scan classes declared by the main poster extension binary itself (realizes Swift @objc classes). */
	const char *main_img = _dyld_get_image_name(0);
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
	pr_observer = CFRunLoopObserverCreate(kCFAllocatorDefault, kCFRunLoopBeforeWaiting, true,
	    WP_CA_COMMIT_ORDER - 1, pr_before_commit, NULL);
	if (pr_observer != NULL) {
		CFRunLoopAddObserver(CFRunLoopGetMain(), pr_observer, kCFRunLoopCommonModes);
	}
}

__attribute__((constructor)) static void
start(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	sysctlbyname("kern.bootargs", args, &size, NULL, 0);
	install_rate_hooks(args);
	install_pr_coalescer(args);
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
