/*
 * libhakios-mad.dylib: code of ours inside mobileactivationd.
 *
 * mobileactivationd's DeviceType::init reads four MobileGestalt fusing answers --
 * CertificateProductionStatus, EffectiveProductionStatusAp, CertificateSecurityMode and
 * EffectiveSecurityModeSEP -- and, when they read as a development-fused part (0, 0, 1, 1) or a
 * production-fused-demoted one, sets should_hactivate. dealwith_activation then short-circuits the
 * activation state straight to "Activated" ("Hactivation is enabled, short circuiting ...") with no
 * record and no certificate at all -- which is the state the App Store's copyActivationRecord insists
 * on (the forged-record path reaches only "FactoryActivated").
 *
 * This phone has no Secure Enclave to fuse, so those answers are ours to give. Through dyld's
 * interposing (__DATA,__interpose) this returns the development-fused answer for those four keys and
 * passes every other key through untouched. It is the mobileactivationd process alone that is told
 * this (getprogname guards it), so nothing else on the system sees a changed fusing state.
 *
 * Run 8H fix (iOS 27.2 / 24B119):
 *   - On iOS 27.2, -[MobileActivationDaemon getActivationStateWithCompletionBlock:] passes an
 *     NSDictionary / CFDictionaryRef (__NSSingleEntryDictionaryI, @{ @"ActivationState": ... })
 *     rather than iOS 16.5's CFStringRef. Passing a CFDictionaryRef into CFStringGetCString()
 *     crashed mobileactivationd with -[__NSSingleEntryDictionaryI _getCString:maxLength:encoding:]
 *     on every XPC query.
 *   - Safely handle state == NULL, CFGetTypeID(state) == CFDictionaryGetTypeID(), and
 *     CFGetTypeID(state) == CFStringGetTypeID() without ever casting a non-CFString to CFStringRef.
 *   - Pass a CFDictionaryRef containing @{ @"ActivationState": @"Activated" } (preserving any extra
 *     keys in state via CFDictionaryCreateMutableCopy, or constructing @{ @"ActivationState": @"Activated" }
 *     when state == NULL or non-string / iOS 27 kCFCoreFoundationVersionNumber >= 2000).
 *     Keep the CFStringRef fallback ONLY when state != NULL && CFGetTypeID(state) == CFStringGetTypeID().
 *   - Rate-limit say(...) query logging to at most the first 2 queries instead of spamming /dev/console.
 */
#ifndef HAKIOS_HOST_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <objc/runtime.h>
#include <objc/message.h>
#endif
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MAD_MAX_QUERY_LOGS 2U

static bool ours;
static unsigned int mad_mg_log_count;
static unsigned int mad_hactivate_log_count;
static unsigned int mad_state_log_count;

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	(void)write(2, line, (size_t)n);
#ifndef HAKIOS_HOST_TEST
	{
		int fd = open("/private/var/mobile/hakios_mad.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

		if (fd >= 0) {
			(void)write(fd, line, (size_t)n);
			close(fd);
		}
	}
#endif
}

extern CFTypeRef MGCopyAnswer(CFStringRef key);

/* the development-fused answer: the key's forced integer, or INT_MIN to leave the key alone */
static int
forced_answer(CFStringRef key)
{
	char name[64] = "";

	if (key == NULL || CFGetTypeID((CFTypeRef)key) != CFStringGetTypeID() ||
	    !CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8)) {
		return -2147483647 - 1;
	}
	if (strcmp(name, "CertificateProductionStatus") == 0) {
		return 0;
	}
	if (strcmp(name, "EffectiveProductionStatusAp") == 0) {
		return 0;
	}
	if (strcmp(name, "CertificateSecurityMode") == 0) {
		return 1;
	}
	if (strcmp(name, "EffectiveSecurityModeSEP") == 0) {
		return 1;
	}
	return -2147483647 - 1;
}

static CFTypeRef
watched_MGCopyAnswer(CFStringRef key)
{
	int forced = ours ? forced_answer(key) : (-2147483647 - 1);

	if (forced != (-2147483647 - 1)) {
		unsigned int idx = __atomic_fetch_add(&mad_mg_log_count, 1, __ATOMIC_RELAXED);

		if (idx < MAD_MAX_QUERY_LOGS) {
			char name[64] = "";

			CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
			say("hakios: mad: MGCopyAnswer(%s) -> forced %d (dev-fused)\n", name, forced);
		}
		return CFNumberCreate(NULL, kCFNumberIntType, &forced);
	}
	return MGCopyAnswer(key);
}

#ifndef HAKIOS_HOST_TEST
__attribute__((used)) static struct {
	const void *ours, *theirs;
} interposed[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)watched_MGCopyAnswer, (const void *)MGCopyAnswer },
};

/*
 * Because iOS 27's mobileactivationd reads the fusing keys under obfuscated MobileGestalt names,
 * -[DeviceType should_hactivate] is hooked directly to answer YES.
 */
static char (*old_should_hactivate)(id, SEL);

static char
new_should_hactivate(id self, SEL _cmd)
{
	unsigned int idx = __atomic_fetch_add(&mad_hactivate_log_count, 1, __ATOMIC_RELAXED);

	(void)self;
	(void)_cmd;
	if (idx < MAD_MAX_QUERY_LOGS) {
		say("hakios: mad: -[DeviceType should_hactivate] -> forced YES\n");
	}
	return 1;
}
#endif

/*
 * Type-safe state normalization for -[MobileActivationDaemon getActivationStateWithCompletionBlock:].
 * Never casts a non-CFString to CFStringRef. Sets *needs_release = true when caller owns +1 CF ref.
 */
static CFTypeRef
mad_prepare_activated_state(CFTypeRef state, const void *err, bool *needs_release)
{
	unsigned int log_idx = __atomic_fetch_add(&mad_state_log_count, 1, __ATOMIC_RELAXED);
	CFTypeID tid = (state != NULL) ? CFGetTypeID(state) : 0;
	bool is_dict = (state != NULL && tid == CFDictionaryGetTypeID());
	bool is_str = (state != NULL && !is_dict && tid == CFStringGetTypeID());

	*needs_release = false;

	if (log_idx < MAD_MAX_QUERY_LOGS) {
		char desc[160];

		if (state == NULL) {
			snprintf(desc, sizeof(desc), "(nil)");
		} else if (is_str) {
			char str_buf[128];

			if (CFStringGetCString((CFStringRef)state, str_buf, sizeof(str_buf), kCFStringEncodingUTF8)) {
				snprintf(desc, sizeof(desc), "\"%s\"", str_buf);
			} else {
				snprintf(desc, sizeof(desc), "<unreadable CFString>");
			}
		} else if (is_dict) {
			CFTypeRef cur = CFDictionaryGetValue((CFDictionaryRef)state, CFSTR("ActivationState"));
			long count = (long)CFDictionaryGetCount((CFDictionaryRef)state);

			if (cur == NULL) {
				snprintf(desc, sizeof(desc), "dict{<no ActivationState>, keys=%ld}", count);
			} else if (CFGetTypeID(cur) == CFStringGetTypeID()) {
				char val_buf[96];

				if (!CFStringGetCString((CFStringRef)cur, val_buf, sizeof(val_buf), kCFStringEncodingUTF8)) {
					snprintf(val_buf, sizeof(val_buf), "<unreadable>");
				}
				snprintf(desc, sizeof(desc), "dict{ActivationState=\"%s\", keys=%ld}", val_buf, count);
			} else {
				snprintf(desc, sizeof(desc), "dict{ActivationState=<type %lu>, keys=%ld}",
				    (unsigned long)CFGetTypeID(cur), count);
			}
		} else {
			snprintf(desc, sizeof(desc), "<unexpected CFTypeID %lu>", (unsigned long)tid);
		}
		say("hakios: mad: getActivationState[%u] -> %s (err %p); forcing Activated%s\n",
		    log_idx + 1U, desc, err,
		    (log_idx + 1U == MAD_MAX_QUERY_LOGS) ? " (suppressing further query logs)" : "");
	}

	/* Keep CFStringRef fallback ONLY when state != NULL && CFGetTypeID(state) == CFStringGetTypeID() */
	if (is_str) {
		return (CFTypeRef)CFSTR("Activated");
	}

	/* When state is a CFDictionaryRef, preserve all extra keys via mutable copy */
	if (is_dict) {
		CFMutableDictionaryRef out_mut = CFDictionaryCreateMutableCopy(
		    kCFAllocatorDefault, 0, (CFDictionaryRef)state);

		if (out_mut != NULL) {
			CFDictionarySetValue(out_mut, CFSTR("ActivationState"), CFSTR("Activated"));
			*needs_release = true;
			return (CFTypeRef)out_mut;
		}
	}

	/*
	 * state == NULL, unexpected non-dict/non-string CFTypeRef, or mutable-copy OOM fallback
	 * (including iOS 27 where kCFCoreFoundationVersionNumber >= 2000.0):
	 * construct @{ @"ActivationState": @"Activated" }.
	 */
	{
		const void *keys[1] = { CFSTR("ActivationState") };
		const void *vals[1] = { CFSTR("Activated") };
		CFDictionaryRef out_dict = CFDictionaryCreate(
		    kCFAllocatorDefault, keys, vals, 1,
		    &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		if (out_dict != NULL) {
			*needs_release = true;
			return (CFTypeRef)out_dict;
		}
	}

	if (kCFCoreFoundationVersionNumber < 2000.0) {
		return (CFTypeRef)CFSTR("Activated");
	}
	return NULL;
}

#ifndef HAKIOS_HOST_TEST
static void (*old_get_state)(id, SEL, void (^)(id, id));

static void
new_get_state(id self, SEL _cmd, void (^block)(id, id))
{
	if (block == NULL) {
		old_get_state(self, _cmd, NULL);
		return;
	}
	void (^wrapped)(id, id) = ^(id state, id err) {
		bool needs_release = false;
		CFTypeRef out = mad_prepare_activated_state((CFTypeRef)state, (const void *)err, &needs_release);

		block((id)out, NULL);
		if (needs_release && out != NULL) {
			CFRelease(out);
		}
	};
	old_get_state(self, _cmd, wrapped);
}

__attribute__((constructor))
static void
hakios_mad_init(void)
{
	const char *name = getprogname();

	ours = name != NULL && strcmp(name, "mobileactivationd") == 0;
	if (!ours) {
		return;
	}
	say("hakios: mad: ours is in, loaded by \"%s\" (CF %.1f)\n", name, kCFCoreFoundationVersionNumber);
	{
		Class device_type = objc_getClass("DeviceType");
		Method m = device_type != Nil ? class_getInstanceMethod(device_type,
		    sel_registerName("should_hactivate")) : NULL;

		if (m != NULL) {
			old_should_hactivate = (char (*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_should_hactivate);
			say("hakios: mad: -[DeviceType should_hactivate] hooked to answer YES\n");
		} else {
			say("hakios: mad: DeviceType/should_hactivate NOT found (class %s)\n",
			    device_type != Nil ? "there" : "MISSING");
		}
	}
	{
		Class daemon = objc_getClass("MobileActivationDaemon");
		Method g = daemon != Nil ? class_getInstanceMethod(daemon,
		    sel_registerName("getActivationStateWithCompletionBlock:")) : NULL;

		if (g != NULL) {
			old_get_state = (void (*)(id, SEL, void (^)(id, id)))method_getImplementation(g);
			method_setImplementation(g, (IMP)new_get_state);
			say("hakios: mad: -[MobileActivationDaemon getActivationStateWithCompletionBlock:] hooked\n");
		} else {
			say("hakios: mad: getActivationStateWithCompletionBlock: NOT found (daemon %s)\n",
			    daemon != Nil ? "there" : "MISSING");
		}
	}
}
#endif
