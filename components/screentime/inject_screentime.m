/*
 * inject_screentime.m: /darwin/lib/libdarwin-screentime.dylib, injected into ScreenTimeAgent
 * and UsageTrackingAgent (adapted from melvincarroz/ios-hyper / jiuyan660).
 *
 * 1. ScreenTimeAgent: When com.apple.dmd is absent from the system image, DMFConnection receives
 *    Catalyst error 202 and immediately retries via -_reconnectTaskClient every ~0.4 ms (~2500/s),
 *    pinning a CPU core at ~98%. When com.apple.dmd is unreachable via bootstrap_look_up, disabling
 *    the busy reconnect loop and fast-failing DMFConnection requests drops idle CPU to 0.0%.
 *    When com.apple.dmd is running (as on our iPadOS 18 image), DMFConnection is left intact.
 *
 * 2. UsageTrackingAgent: Unblocks IDSDaemonController -blockUntilConnected deadlock (where
 *    com.apple.private.alloy.usagetracking hangs forever on startup), and suppresses ContextKit
 *    com.apple.siri.context Code=7 ("Feature is disabled or unavailable") in CTCategories /
 *    CKContextResponse so local App & Website Activity is recorded and persisted normally.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);

static IMP
st_hook_inst(Class cls, const char *name, IMP imp)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(name));
	return m != NULL ? method_setImplementation(m, imp) : NULL;
}

static bool
st_dmd_reachable(void)
{
	mach_port_t port = MACH_PORT_NULL;
	kern_return_t kr = bootstrap_look_up(bootstrap_port, "com.apple.dmd", &port);

	if (port != MACH_PORT_NULL) {
		mach_port_deallocate(mach_task_self(), port);
		return kr == KERN_SUCCESS;
	}
	return false;
}

/* ---- ScreenTimeAgent: DMFConnection reconnect storm fix ---- */

static void
st_dmf_reconnect(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
}

static void
st_dmf_perform_request(id self, SEL _cmd, id req, void (^completion)(id, NSError *))
{
	(void)self;
	(void)_cmd;
	(void)req;
	if (completion != nil) {
		NSError *err = [NSError errorWithDomain:@"DMFErrorDomain" code:1 userInfo:nil];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			completion(nil, err);
		});
	}
}

/* ---- UsageTrackingAgent: IDS deadlock & ContextKit Code=7 fix ---- */

static void st_ids_noop(id self, SEL _cmd) { (void)self; (void)_cmd; }
static BOOL st_ids_ret_no_0(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static BOOL st_ids_ret_no_1(id self, SEL _cmd, BOOL a) { (void)self; (void)_cmd; (void)a; return NO; }
static BOOL st_ids_ret_no_4(id self, SEL _cmd, BOOL a, id b, id c, unsigned int d) {
	(void)self; (void)_cmd; (void)a; (void)b; (void)c; (void)d; return NO;
}

static NSError *(*orig_ck_error)(id, SEL) = NULL;
static NSError *
st_ck_error(id self, SEL _cmd)
{
	NSError *e = orig_ck_error ? orig_ck_error(self, _cmd) : nil;
	if (e != nil && [e.domain isEqualToString:@"com.apple.siri.context"]) {
		return nil;
	}
	return e;
}

typedef void (^CTDictCompletion)(NSDictionary *categories, NSError *error);

static void (*orig_ct_bundles)(id, SEL, NSArray *, CTDictCompletion) = NULL;
static void
st_ct_bundles(id self, SEL _cmd, NSArray *ids, CTDictCompletion cb)
{
	orig_ct_bundles(self, _cmd, ids, ^(NSDictionary *c, NSError *e) {
		if (cb != nil) {
			BOOL ctxErr = (e != nil && [e.domain isEqualToString:@"com.apple.siri.context"]);
			cb(c ? c : @{}, ctxErr ? nil : e);
		}
	});
}

static void (*orig_ct_domains)(id, SEL, NSArray *, CTDictCompletion) = NULL;
static void
st_ct_domains(id self, SEL _cmd, NSArray *doms, CTDictCompletion cb)
{
	orig_ct_domains(self, _cmd, doms, ^(NSDictionary *c, NSError *e) {
		if (cb != nil) {
			BOOL ctxErr = (e != nil && [e.domain isEqualToString:@"com.apple.siri.context"]);
			cb(c ? c : @{}, ctxErr ? nil : e);
		}
	});
}

__attribute__((constructor))
static void
darwin_screentime_init(void)
{
	const char *prog = getprogname();
	if (prog != NULL && strcmp(prog, "UsageTrackingAgent") == 0) {
		dlopen("/System/Library/PrivateFrameworks/IDS.framework/IDS", RTLD_LAZY);
		Class ids = objc_getClass("IDSDaemonController");
		if (ids != Nil) {
			st_hook_inst(ids, "blockUntilConnected", (IMP)st_ids_noop);
			st_hook_inst(ids, "_blockUntilSendQueueIsEmpty", (IMP)st_ids_noop);
			st_hook_inst(ids, "connectToDaemon", (IMP)st_ids_ret_no_0);
			st_hook_inst(ids, "connectToDaemonWithLaunch:", (IMP)st_ids_ret_no_1);
			st_hook_inst(ids, "connectToDaemonWithLaunch:services:commands:capabilities:", (IMP)st_ids_ret_no_4);
		}

		dlopen("/System/Library/PrivateFrameworks/ContextKit.framework/ContextKit", RTLD_LAZY);
		Class ckr = objc_getClass("CKContextResponse");
		if (ckr != Nil) {
			orig_ck_error = (NSError *(*)(id, SEL))st_hook_inst(ckr, "error", (IMP)st_ck_error);
		}

		dlopen("/System/Library/PrivateFrameworks/Categories.framework/Categories", RTLD_LAZY);
		Class cts = objc_getClass("CTCategories");
		if (cts != Nil) {
			orig_ct_bundles = (void (*)(id, SEL, NSArray *, CTDictCompletion))
			    st_hook_inst(cts, "categoriesForBundleIDs:completionHandler:", (IMP)st_ct_bundles);
			orig_ct_domains = (void (*)(id, SEL, NSArray *, CTDictCompletion))
			    st_hook_inst(cts, "categoriesForDomainNames:completionHandler:", (IMP)st_ct_domains);
		}
		return;
	}

	if (st_dmd_reachable()) {
		return;
	}
	dlopen("/System/Library/PrivateFrameworks/DeviceManagement.framework/DeviceManagement", RTLD_LAZY);
	Class cls = objc_getClass("DMFConnection");
	if (cls == Nil) {
		return;
	}
	st_hook_inst(cls, "_reconnectTaskClient", (IMP)st_dmf_reconnect);
	st_hook_inst(cls, "performRequest:completion:", (IMP)st_dmf_perform_request);
}
