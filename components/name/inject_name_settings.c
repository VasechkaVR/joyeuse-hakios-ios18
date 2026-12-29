/*
 * libdarwin-name-settings.dylib: Settings never hangs on saving the phone's name (the kernel puts it into Settings,
 * executable "Preferences": etc/inject.conf). Adapted from melvincarroz/ios-hyper.
 *
 * Settings > General > About > Name calls Preferences.framework's SetDeviceName(name) on the main thread, which talks
 * synchronously to lockdownd over /var/run/lockdown.sock without a timeout. If lockdownd does not answer within
 * WAIT_SECONDS, we hand the rename off to /darwin/bin/net_test namewatch via a mobile-owned file and Darwin notification.
 * Only the name's length is ever logged. Lines on /dev/console: "darwin-name: Preferences[N]: ...".
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WAIT_SECONDS 2

/* Preferences.framework (PrivateFrameworks; the SDK's Preferences.tbd exports it) */
extern int SetDeviceName(CFStringRef name);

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

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

struct call {
	atomic_int references;          /* 2: the caller's and the thread's */
	CFStringRef name;               /* retained */
	dispatch_semaphore_t done;
	int result;                     /* written before done is signalled, read only after a wait that did not time out */
};

static void
call_release(struct call *call)
{
	if (atomic_fetch_sub(&call->references, 1) == 1) {
		CFRelease(call->name);
		dispatch_release(call->done);
		free(call);
	}
}

static void *
call_run(void *argument)
{
	struct call *call = argument;

	call->result = SetDeviceName(call->name);       /* (this library's own reference: not interposed) */
	dispatch_semaphore_signal(call->done);
	call_release(call);
	return NULL;
}

#define NAME_REQUEST      "/private/var/mobile/Library/Caches/com.darwin.name-request"
#define NAME_REQUEST_NOTE "com.darwin.name.request"
#define NAME_DONE_NOTE    "com.darwin.name.done"

static int
hand_over(CFStringRef name, long length)
{
	char text[1024], aside[sizeof(NAME_REQUEST) + 8];
	dispatch_semaphore_t done;
	double start = now();
	int fd, token = -1;
	size_t size;

	if (!CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8) || (size = strlen(text)) == 0) {
		say("namewatch: the name (%ld characters) does not fit: not saved", length);
		return -1;
	}
	snprintf(aside, sizeof(aside), "%s.XXXXXX", NAME_REQUEST);
	if ((fd = mkstemp(aside)) < 0) {
		say("namewatch: no request file (errno %d): not saved", errno);
		return -1;
	}
	if (write(fd, text, size) != (ssize_t)size || close(fd) != 0 || rename(aside, NAME_REQUEST) != 0) {
		say("namewatch: the request could not be written (errno %d): not saved", errno);
		unlink(aside);
		return -1;
	}
	/* (the semaphore is never released: a "done" that comes late may still signal it) */
	done = dispatch_semaphore_create(0);
	if (done == NULL || notify_register_dispatch(NAME_DONE_NOTE, &token,
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(int t) { (void)t; dispatch_semaphore_signal(done); }) !=
	    NOTIFY_STATUS_OK) {
		token = -1;
	}
	notify_post(NAME_REQUEST_NOTE);
	int ok = token >= 0 && dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
	if (token >= 0) {
		notify_cancel(token);
	}
	if (ok) {
		say("namewatch: the name (%ld characters) set by net_test in %.2f s", length, now() - start);
		return 0;
	}
	say("namewatch: no answer from net_test in 3 s: the name (%ld characters) perhaps not saved", length);
	return -1;
}

static int
darwin_set_device_name(CFStringRef name)
{
	struct call *call;
	pthread_attr_t attributes;
	pthread_t thread;
	double start = now();
	long length = name != NULL && CFGetTypeID(name) == CFStringGetTypeID() ? (long)CFStringGetLength(name) : -1;
	int result;

	if (name == NULL || (call = calloc(1, sizeof(*call))) == NULL) {
		say("SetDeviceName: %s: not saved", name == NULL ? "no name" : "no memory");
		return -1;
	}
	if ((call->done = dispatch_semaphore_create(0)) == NULL) {
		free(call);
		say("SetDeviceName: no semaphore: not saved");
		return -1;
	}
	call->name = CFRetain(name);
	atomic_init(&call->references, 2);
	if (pthread_attr_init(&attributes) != 0 || pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) != 0 ||
	    pthread_create(&thread, &attributes, call_run, call) != 0) {
		pthread_attr_destroy(&attributes);
		atomic_store(&call->references, 1);
		call_release(call);
		say("SetDeviceName: no thread: not saved");
		return -1;
	}
	pthread_attr_destroy(&attributes);
	if (dispatch_semaphore_wait(call->done, dispatch_time(DISPATCH_TIME_NOW, WAIT_SECONDS * NSEC_PER_SEC)) != 0) {
		say("lockdownd did not answer in %d s: the name (%ld characters) handed to net_test namewatch", WAIT_SECONDS, length);
		result = hand_over(name, length);
	} else {
		result = call->result;
		if (result == 0) {
			say("the name (%ld characters) handed to lockdownd, answered in %.2f s", length, now() - start);
		} else {
			say("SetDeviceName: %d after %.2f s (no connection to lockdownd, or an empty name): not saved", result,
			    now() - start);
		}
	}
	call_release(call);
	return result;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} darwin_name_settings_interpose[] = {
	{ (const void *)darwin_set_device_name, (const void *)SetDeviceName },
};
