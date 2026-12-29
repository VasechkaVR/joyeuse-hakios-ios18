/*
 * libdarwin-name.dylib: the phone's name is never reset by lockdownd (the kernel puts it into lockdownd: etc/inject.conf).
 * Adapted from melvincarroz/ios-hyper.
 *
 * Settings > General > About > Name saves through lockdownd (Preferences' SetDeviceName -> lockdown_set_value(NULL,
 * "DeviceName") -> SCPreferencesSetComputerName + SetHostName + SetLocalHostName, Commit, Apply). At every start
 * lockdownd calls SCDynamicStoreCreate + SCDynamicStoreCopyComputerName, and if NULL falls back to
 * MGCopyAnswer("MarketingDeviceFamilyName") ("iPhone"/"iPad") and writes it over the owner's name.
 *
 * Here, in lockdownd only:
 * - SCDynamicStoreCreate: retries up to 30 s while configd is still coming up;
 * - SCDynamicStoreCopyComputerName: when configd gives no name, reads
 *   /private/var/preferences/SystemConfiguration/preferences.plist (System/System/ComputerName);
 *   if that file cannot be read after 10 s, exits with status 75 rather than overwriting the name
 *   (launchd restarts it). Only the name's length is ever logged. Lines on /dev/console: "darwin-name: ...".
 */
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* SystemConfiguration, not in the SDK's headers here */
typedef const struct __SCDynamicStore *SCDynamicStoreRef;
extern SCDynamicStoreRef SCDynamicStoreCreate(CFAllocatorRef allocator, CFStringRef name, void *callout, void *context);
extern CFStringRef SCDynamicStoreCopyComputerName(SCDynamicStoreRef store, CFStringEncoding *encoding);
extern int SCError(void);

#define PREFS_FILE "/private/var/preferences/SystemConfiguration/preferences.plist"

static void
say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "darwin-name: %s[%d]: ", getprogname(), getpid()), fd;
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

/*
 * The name configd keeps on the flash, read from its file: 1 and *name (retained) if there is one, 0 if there is none (no
 * file, or no ComputerName in it), -1 if that cannot be told (the file there but not readable, or not a property list).
 */
static int
stored_name(CFStringRef *name)
{
	int fd = open(PREFS_FILE, O_RDONLY | O_CLOEXEC), result = -1;
	struct stat sb;

	*name = NULL;
	if (fd < 0) {
		return errno == ENOENT ? 0 : -1;
	}
	if (fstat(fd, &sb) != 0 || sb.st_size <= 0 || sb.st_size > 16 * 1024 * 1024) {
		close(fd);
		return -1;
	}
	UInt8 *bytes = malloc((size_t)sb.st_size);
	ssize_t got = 0;
	while (bytes != NULL && got < sb.st_size) {
		ssize_t n = read(fd, bytes + got, (size_t)(sb.st_size - got));
		if (n <= 0) {
			break;
		}
		got += n;
	}
	close(fd);
	if (bytes == NULL || got != sb.st_size) {
		free(bytes);
		return -1;
	}
	CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, bytes, got, kCFAllocatorMalloc);
	if (data == NULL) {
		free(bytes);
		return -1;
	}
	CFPropertyListRef plist = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
	CFRelease(data);
	if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		goto done;
	}
	CFTypeRef system = CFDictionaryGetValue(plist, CFSTR("System"));
	if (system == NULL) {
		result = 0;
		goto done;
	}
	if (CFGetTypeID(system) != CFDictionaryGetTypeID()) {
		goto done;
	}
	CFTypeRef inner = CFDictionaryGetValue(system, CFSTR("System"));
	if (inner == NULL) {
		result = 0;
		goto done;
	}
	if (CFGetTypeID(inner) != CFDictionaryGetTypeID()) {
		goto done;
	}
	CFTypeRef value = CFDictionaryGetValue(inner, CFSTR("ComputerName"));
	if (value == NULL || (CFGetTypeID(value) == CFStringGetTypeID() && CFStringGetLength(value) == 0)) {
		result = 0;
	} else if (CFGetTypeID(value) == CFStringGetTypeID()) {
		*name = CFRetain(value);
		result = 1;
	}
done:
	if (plist != NULL) {
		CFRelease(plist);
	}
	return result;
}

static SCDynamicStoreRef
darwin_store_create(CFAllocatorRef allocator, CFStringRef name, void *callout, void *context)
{
	SCDynamicStoreRef store = SCDynamicStoreCreate(allocator, name, callout, context);

	for (int i = 0; store == NULL && i < 60; i++) {
		if (i == 0) {
			say("no session with configd (SCError %d): asked again for up to 30 s", SCError());
		}
		usleep(500000);
		store = SCDynamicStoreCreate(allocator, name, callout, context);
	}
	if (store == NULL) {
		say("still no session with configd after 30 s (SCError %d)", SCError());
	}
	return store;
}

static CFStringRef
darwin_copy_computer_name(SCDynamicStoreRef store, CFStringEncoding *encoding)
{
	CFStringRef name = SCDynamicStoreCopyComputerName(store, encoding);
	int error, kept;

	if (name != NULL) {
		say("configd gives the name (%ld characters)", (long)CFStringGetLength(name));
		return name;
	}
	error = SCError();
	for (int i = 0; (kept = stored_name(&name)) < 0 && i < 20; i++) {
		usleep(500000);
		if ((name = SCDynamicStoreCopyComputerName(store, encoding)) != NULL) {
			say("configd gives the name (%ld characters), after %d tries", (long)CFStringGetLength(name), i + 1);
			return name;
		}
	}
	if (kept > 0) {
		say("configd gives no name (SCError %d): the name kept in preferences.plist taken (%ld characters)", error,
		    (long)CFStringGetLength(name));
		if (encoding != NULL) {
			*encoding = kCFStringEncodingUTF8;
		}
		return name;
	}
	if (kept == 0) {
		say("configd gives no name (SCError %d) and preferences.plist has none: lockdownd's default stands", error);
		return NULL;
	}
	say("configd gives no name (SCError %d) and preferences.plist cannot be read: lockdownd ends here rather than reset "
	    "the name (launchd starts it again)", error);
	_exit(75);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} darwin_name_interpose[] = {
	{ (const void *)darwin_store_create, (const void *)SCDynamicStoreCreate },
	{ (const void *)darwin_copy_computer_name, (const void *)SCDynamicStoreCopyComputerName },
};
