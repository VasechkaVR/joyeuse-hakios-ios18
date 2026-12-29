/*
 * inject_wifid.c: /darwin/lib/libdarwin-wifid.dylib, injected into wifid (etc/inject.conf).
 * Adapted from melvincarroz/ios-hyper with iOS 18 CWFAutoJoinManager 4-argument callout support.
 *
 * 1. -[PKPassLibrary passesOfType:] answers an empty list at once ("no Wi-Fi passes in Wallet"),
 *    without blocking synchronously on passd (which stalls WiFiWalletSource and prevents auto-join).
 * 2. -setAssociatedNetwork: turns a blank scan result (no networkName and no BSSID) into nil so
 *    CoreWiFi does not treat an unassociated interface as already associated.
 * 3. CWFAutoJoinManager -__allowAutoJoinWithTrigger:error: and -__calloutToAllowAutoJoinWithTrigger:error:
 *    (iOS 18) / -__calloutToAllowAutoJoinWithTrigger:error:reason: (iOS 26/27): turn error 37 (AlreadyAssoc)
 *    into YES when the kernel driver reports en0 is not associated (APPLE80211_IOC_SSID returns ENXIO).
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* -(NSArray *)passesOfType:(NSUInteger)type */
#define PASSES_OF_TYPE_TYPES    "@24@0:8Q16"

static int console = -1;

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (console >= 0) {
		(void)write(console, line, strlen(line));
		return;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, strlen(line));
		close(fd);
	}
}

static id
no_passes(id self, SEL sel, unsigned long type)
{
	static _Atomic unsigned told;

	(void)self;
	(void)sel;
	if (atomic_fetch_add(&told, 1) < 4) {
		say("wifid: Wallet's passes of type %lu asked: none (passd is not asked: it never answers here)\n", type);
	}
	return ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSArray"), sel_registerName("array"));
}

static _Atomic int hooked;

static void
hook(void)
{
	Class library;
	Method method;
	const char *types;

	if (atomic_load(&hooked) || (library = objc_getClass("PKPassLibrary")) == Nil) {
		return;
	}
	method = class_getInstanceMethod(library, sel_registerName("passesOfType:"));
	types = method != NULL ? method_getTypeEncoding(method) : NULL;
	if (method == NULL || types == NULL || strcmp(types, PASSES_OF_TYPE_TYPES) != 0) {
		atomic_store(&hooked, 1);
		say("wifid: PKPassLibrary's passesOfType: is %s: left alone (Wi-Fi may wait on passd)\n",
		    method == NULL ? "missing" : types != NULL ? types : "untyped");
		return;
	}
	if (atomic_exchange(&hooked, 1)) {
		return;
	}
	method_setImplementation(method, (IMP)no_passes);
	say("wifid: Wallet's Wi-Fi passes answered as none, without passd (auto-join unblocked)\n");
}

#define SET_ASSOCIATED_TYPES    "v24@0:8@16"
#define ASSOC_CLASSES           8

static struct {
	Class cls;
	IMP original;
} assoc[ASSOC_CLASSES];
static int assoc_count;

static bool
blank_text(id value)
{
	if (value == nil) {
		return true;
	}
	return ((unsigned long (*)(id, SEL))objc_msgSend)(value, sel_registerName("length")) == 0;
}

static bool
answers(id object, const char *selector)
{
	return ((bool (*)(id, SEL, SEL))objc_msgSend)(object, sel_registerName("respondsToSelector:"), sel_registerName(selector));
}

static void
set_associated(id self, SEL sel, id network)
{
	static _Atomic unsigned told;
	IMP original = NULL;

	for (int i = 0; i < assoc_count; i++) {
		for (Class c = object_getClass(self); c != Nil; c = class_getSuperclass(c)) {
			if (c == assoc[i].cls) {
				original = assoc[i].original;
				break;
			}
		}
		if (original != NULL) {
			break;
		}
	}
	if (network != nil && answers(network, "networkName") && answers(network, "BSSID")) {
		id name = ((id (*)(id, SEL))objc_msgSend)(network, sel_registerName("networkName"));
		id bssid = ((id (*)(id, SEL))objc_msgSend)(network, sel_registerName("BSSID"));

		if (blank_text(name) && blank_text(bssid)) {
			if (atomic_fetch_add(&told, 1) < 4) {
				say("wifid: a blank associated network (no name, no BSSID) given to %s as none: auto-join may look for a "
				    "known network\n", class_getName(object_getClass(self)));
			}
			network = nil;
		}
	}
	if (original != NULL) {
		((void (*)(id, SEL, id))original)(self, sel, network);
	}
}

static _Atomic int assoc_hooked;

static void
hook_associated(void)
{
	SEL setter = sel_registerName("setAssociatedNetwork:");
	unsigned int count = 0;
	Class *classes;

	if (atomic_load(&assoc_hooked) || objc_getClass("CWFScanResult") == Nil) {
		return;                         /* (CoreWiFi not loaded yet) */
	}
	if (atomic_exchange(&assoc_hooked, 1)) {
		return;
	}
	classes = objc_copyClassList(&count);
	for (unsigned int i = 0; i < count && assoc_count < ASSOC_CLASSES; i++) {
		unsigned int n = 0;
		Method *methods = class_copyMethodList(classes[i], &n);

		for (unsigned int j = 0; j < n; j++) {
			const char *types;

			if (method_getName(methods[j]) != setter) {
				continue;
			}
			types = method_getTypeEncoding(methods[j]);
			if (types == NULL || strcmp(types, SET_ASSOCIATED_TYPES) != 0) {
				say("wifid: %s's setAssociatedNetwork: is %s: left alone\n", class_getName(classes[i]), types ? types : "untyped");
				break;
			}
			assoc[assoc_count].cls = classes[i];
			assoc[assoc_count].original = method_getImplementation(methods[j]);
			assoc_count++;
			method_setImplementation(methods[j], (IMP)set_associated);
			say("wifid: %s's setAssociatedNetwork: takes a blank network (no name, no BSSID) as none\n", class_getName(classes[i]));
			break;
		}
		free(methods);
	}
	free(classes);
	if (assoc_count == 0) {
		say("wifid: no class has setAssociatedNetwork: of its own: a blank associated network still stops auto-join\n");
	}
}

struct a80211req {                      /* drivers/board/apple80211.c's struct apple80211req */
	char name[16];
	int32_t type;
	int32_t value;
	uint32_t length;
	void *data;
};
#define A80211_GET              0xc02869c9u     /* SIOCGA80211: _IOWR('i', 201, struct apple80211req) */
#define ALREADY_ASSOCIATED      37

static int driver_last_r, driver_last_errno;

/* true: the driver says en0 has joined no network (its SSID is refused with ENXIO) */
static bool
driver_not_joined(void)
{
	struct a80211req request;
	uint8_t ssid[32];
	int s = socket(AF_INET, SOCK_DGRAM, 0), r, why;

	if (s < 0) {
		driver_last_r = -2;
		driver_last_errno = errno;
		return false;
	}
	memset(&request, 0, sizeof(request));
	strlcpy(request.name, "en0", sizeof(request.name));
	request.type = 1;                       /* APPLE80211_IOC_SSID */
	request.length = sizeof(ssid);
	request.data = ssid;
	r = ioctl(s, A80211_GET, &request);
	why = errno;
	close(s);
	driver_last_r = r;
	driver_last_errno = r < 0 ? why : 0;
	return r < 0 && why == ENXIO;
}

static IMP original_allow;
static IMP original_callout5;
static IMP original_callout4;

static long
error_code(id error)
{
	return error == nil ? 0 : ((long (*)(id, SEL))objc_msgSend)(error, sel_registerName("code"));
}

static BOOL
allow_auto_join(id self, SEL sel, long long trigger, id *error)
{
	static _Atomic unsigned told;
	static _Atomic unsigned seen;
	id local = nil;
	id *where = error != NULL ? error : &local;
	BOOL yes = ((BOOL (*)(id, SEL, long long, id *))original_allow)(self, sel, trigger, where);

	if (atomic_fetch_add(&seen, 1) < 6) {
		say("wifid: CoreWiFi's allow-auto-join (trigger %lld): %s, error %ld\n", trigger, yes ? "yes" : "NO", error_code(*where));
	}
	if (!yes && error_code(*where) == ALREADY_ASSOCIATED && driver_not_joined()) {
		if (atomic_fetch_add(&told, 1) < 6) {
			say("wifid: auto-join (trigger %lld) refused as 'already associated' while the driver has joined nothing: "
			    "allowed\n", trigger);
		}
		*where = nil;
		return YES;
	}
	return yes;
}

/* iOS 26/27 5-argument callout: -__calloutToAllowAutoJoinWithTrigger:error:reason: */
static BOOL
callout_allow5(id self, SEL sel, long long trigger, id *error, long long *reason)
{
	static _Atomic unsigned told;
	BOOL yes = ((BOOL (*)(id, SEL, long long, id *, long long *))original_callout5)(self, sel, trigger, error, reason);
	long code = error != NULL ? error_code(*error) : 0;
	bool override = false;

	if (!yes && ((reason != NULL && *reason == 11) || code == ALREADY_ASSOCIATED)) {
		override = driver_not_joined();
	}
	if (atomic_fetch_add(&told, 1) < 12) {
		say("wifid: wifid's own allow-auto-join (trigger %lld): %s, reason %lld, error %ld; the driver: %d/%d%s\n", trigger,
		    yes ? "yes" : "NO", reason != NULL ? *reason : -1, code, driver_last_r, driver_last_errno,
		    override ? ": nothing joined, ALLOWED" : "");
	}
	if (override) {
		if (reason != NULL) {
			*reason = 0;
		}
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	return yes;
}

/* iOS 18 4-argument callout: -__calloutToAllowAutoJoinWithTrigger:error: */
static BOOL
callout_allow4(id self, SEL sel, long long trigger, id *error)
{
	static _Atomic unsigned told;
	id local = nil;
	id *where = error != NULL ? error : &local;
	BOOL yes = ((BOOL (*)(id, SEL, long long, id *))original_callout4)(self, sel, trigger, where);
	long code = error_code(*where);
	bool override = false;

	if (!yes && code == ALREADY_ASSOCIATED) {
		override = driver_not_joined();
	}
	if (atomic_fetch_add(&told, 1) < 12) {
		say("wifid: wifid's own allow-auto-join (trigger %lld): %s, error %ld; the driver: %d/%d%s\n", trigger,
		    yes ? "yes" : "NO", code, driver_last_r, driver_last_errno,
		    override ? ": nothing joined, ALLOWED" : "");
	}
	if (override) {
		*where = nil;
		return YES;
	}
	return yes;
}

static _Atomic int allow_hooked;

static bool
hook_one(Class cls, const char *selector, unsigned args, IMP replacement, IMP *original, bool quiet_missing)
{
	Method method = class_getInstanceMethod(cls, sel_registerName(selector));
	const char *types = method != NULL ? method_getTypeEncoding(method) : NULL;

	if (method == NULL) {
		if (!quiet_missing) {
			say("wifid: CWFAutoJoinManager's %s is missing: left alone\n", selector);
		}
		return false;
	}
	/* (BOOL return -- 'B' or 'c' -- and the number of arguments, self and _cmd counted) */
	if (types == NULL || (types[0] != 'B' && types[0] != 'c') || method_getNumberOfArguments(method) != args) {
		say("wifid: CWFAutoJoinManager's %s is %s: left alone\n", selector, types ? types : "untyped");
		return false;
	}
	*original = method_getImplementation(method);
	method_setImplementation(method, replacement);
	say("wifid: CWFAutoJoinManager's %s (%s) watched\n", selector, types);
	return true;
}

static void
hook_allow(void)
{
	Class manager = objc_getClass("CWFAutoJoinManager");

	if (atomic_load(&allow_hooked) || manager == Nil || atomic_exchange(&allow_hooked, 1)) {
		return;
	}
	(void)hook_one(manager, "__allowAutoJoinWithTrigger:error:", 4, (IMP)allow_auto_join, &original_allow, false);
	if (!hook_one(manager, "__calloutToAllowAutoJoinWithTrigger:error:reason:", 5, (IMP)callout_allow5, &original_callout5, true)) {
		(void)hook_one(manager, "__calloutToAllowAutoJoinWithTrigger:error:", 4, (IMP)callout_allow4, &original_callout4, false);
	}
}

static void
added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	if (!atomic_load(&hooked)) {
		hook();
	}
	if (!atomic_load(&assoc_hooked)) {
		hook_associated();
	}
	if (!atomic_load(&allow_hooked)) {
		hook_allow();
	}
}

__attribute__((constructor))
static void
wifid_init(void)
{
	const char *name = getprogname();

	if (name == NULL || strcmp(name, "wifid") != 0) {
		return;
	}
	console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	hook();
	hook_associated();
	hook_allow();
	if (!atomic_load(&hooked) || !atomic_load(&assoc_hooked) || !atomic_load(&allow_hooked)) {
		_dyld_register_func_for_add_image(added);
	}
}
