/*
 * Host Clang ASan + LSan + UBSan unit test for:
 *   1. work/degas-userland-08i/src/inject_mad.c (dictionary/string/NULL/unexpected-type branching,
 *      extra-key preservation, refcount balance, MGCopyAnswer dev-fusing, and 2-query rate limit)
 *   2. work/degas-userland-08i/src/inject_quiesce.c (exact getprogname() match + forked pause/SIGTERM)
 *
 * Strictly aborts if CFStringGetCString() is EVER called on a non-CFString object (reproducing
 * iOS 27.2's -[__NSSingleEntryDictionaryI _getCString:maxLength:encoding:] crash condition).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- Minimal heap-backed, reference-counted CoreFoundation mock for ASan/LSan ---- */

typedef unsigned long CFTypeID;
typedef signed long CFIndex;
typedef uint32_t CFStringEncoding;

#define kCFStringEncodingUTF8 ((CFStringEncoding)0x08000100U)
#define kCFNumberIntType 9
#define kCFAllocatorDefault NULL

enum {
	MOCK_CF_TYPE_STRING = 101UL,
	MOCK_CF_TYPE_DICT   = 202UL,
	MOCK_CF_TYPE_NUMBER = 303UL,
	MOCK_CF_TYPE_OTHER  = 999UL,
};

struct mock_cf_base {
	CFTypeID type_id;
	int refcount;
	bool immortal;
};

typedef const void *CFTypeRef;
typedef const struct mock_cf_string *CFStringRef;
typedef const struct mock_cf_dict *CFDictionaryRef;
typedef struct mock_cf_dict *CFMutableDictionaryRef;
typedef const struct mock_cf_number *CFNumberRef;
typedef const void *CFAllocatorRef;

typedef struct {
	int dummy;
} CFDictionaryKeyCallBacks;

typedef struct {
	int dummy;
} CFDictionaryValueCallBacks;

static const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks = { 0 };
static const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks = { 0 };
static double kCFCoreFoundationVersionNumber = 5027.18; /* iOS 27.2 (24B119) */
static long g_live_heap_cf_objects = 0;
static long g_mg_passthrough_calls = 0;

struct mock_cf_string {
	struct mock_cf_base base;
	char *utf8;
};

struct mock_dict_entry {
	CFTypeRef key;
	CFTypeRef val;
};

struct mock_cf_dict {
	struct mock_cf_base base;
	size_t count;
	size_t cap;
	struct mock_dict_entry *entries;
};

struct mock_cf_number {
	struct mock_cf_base base;
	int value;
};

struct mock_cf_other {
	struct mock_cf_base base;
	uint64_t tag;
};

static CFTypeID CFStringGetTypeID(void)     { return MOCK_CF_TYPE_STRING; }
static CFTypeID CFDictionaryGetTypeID(void) { return MOCK_CF_TYPE_DICT; }
static CFTypeID CFNumberGetTypeID(void)     { return MOCK_CF_TYPE_NUMBER; }

static CFTypeID
CFGetTypeID(CFTypeRef cf)
{
	const struct mock_cf_base *b = (const struct mock_cf_base *)cf;

	assert(b != NULL && "CFGetTypeID(NULL) is undefined in CoreFoundation!");
	return b->type_id;
}

static CFTypeRef
CFRetain(CFTypeRef cf)
{
	struct mock_cf_base *b = (struct mock_cf_base *)(uintptr_t)cf;

	assert(b != NULL);
	if (!b->immortal) {
		assert(b->refcount > 0);
		b->refcount++;
	}
	return cf;
}

static void
CFRelease(CFTypeRef cf)
{
	struct mock_cf_base *b = (struct mock_cf_base *)(uintptr_t)cf;

	assert(b != NULL);
	if (b->immortal) {
		return;
	}
	assert(b->refcount > 0);
	b->refcount--;
	if (b->refcount == 0) {
		if (b->type_id == MOCK_CF_TYPE_STRING) {
			struct mock_cf_string *s = (struct mock_cf_string *)b;
			free(s->utf8);
			free(s);
		} else if (b->type_id == MOCK_CF_TYPE_DICT) {
			struct mock_cf_dict *d = (struct mock_cf_dict *)b;
			for (size_t i = 0; i < d->count; i++) {
				CFRelease(d->entries[i].key);
				CFRelease(d->entries[i].val);
			}
			free(d->entries);
			free(d);
		} else {
			free(b);
		}
		g_live_heap_cf_objects--;
	}
}

/* Constant CFSTR registry (immortal, cleaned up at end of main so LSan is 100% happy) */
struct cfstr_slot {
	const char *lit;
	struct mock_cf_string obj;
};
static struct cfstr_slot g_cfstrs[64];
static size_t g_cfstr_count = 0;

static CFStringRef
mock_cfstr(const char *lit)
{
	for (size_t i = 0; i < g_cfstr_count; i++) {
		if (strcmp(g_cfstrs[i].lit, lit) == 0) {
			return &g_cfstrs[i].obj;
		}
	}
	assert(g_cfstr_count < 64);
	g_cfstrs[g_cfstr_count].lit = lit;
	g_cfstrs[g_cfstr_count].obj.base.type_id = MOCK_CF_TYPE_STRING;
	g_cfstrs[g_cfstr_count].obj.base.refcount = 1;
	g_cfstrs[g_cfstr_count].obj.base.immortal = true;
	g_cfstrs[g_cfstr_count].obj.utf8 = (char *)(uintptr_t)lit;
	return &g_cfstrs[g_cfstr_count++].obj;
}

#define CFSTR(s) mock_cfstr(s)

static CFStringRef
mock_cfstring_create_heap(const char *utf8)
{
	struct mock_cf_string *s = calloc(1, sizeof(*s));

	assert(s != NULL);
	s->base.type_id = MOCK_CF_TYPE_STRING;
	s->base.refcount = 1;
	s->base.immortal = false;
	s->utf8 = strdup(utf8);
	assert(s->utf8 != NULL);
	g_live_heap_cf_objects++;
	return s;
}

static bool
mock_cf_equal(CFTypeRef a, CFTypeRef b)
{
	if (a == b) {
		return true;
	}
	if (a == NULL || b == NULL || CFGetTypeID(a) != CFGetTypeID(b)) {
		return false;
	}
	if (CFGetTypeID(a) == MOCK_CF_TYPE_STRING) {
		const struct mock_cf_string *sa = (const struct mock_cf_string *)a;
		const struct mock_cf_string *sb = (const struct mock_cf_string *)b;
		return strcmp(sa->utf8, sb->utf8) == 0;
	}
	return false;
}

static bool
CFStringGetCString(CFStringRef str, char *buffer, CFIndex bufferSize, CFStringEncoding encoding)
{
	(void)encoding;
	assert(str != NULL && "CFStringGetCString(NULL) crash!");
	/* CRITICAL ASSERTION: catches the exact Run 8G __NSSingleEntryDictionaryI bug! */
	if (str->base.type_id != MOCK_CF_TYPE_STRING) {
		fprintf(stderr, "FATAL: CFStringGetCString called on non-CFString type_id=%lu!\n",
		    str->base.type_id);
		abort();
	}
	assert(buffer != NULL && bufferSize > 0);
	size_t len = strlen(str->utf8);
	if (len + 1 > (size_t)bufferSize) {
		buffer[0] = '\0';
		return false;
	}
	memcpy(buffer, str->utf8, len + 1);
	return true;
}

static CFIndex
CFDictionaryGetCount(CFDictionaryRef dict)
{
	assert(dict != NULL && dict->base.type_id == MOCK_CF_TYPE_DICT);
	return (CFIndex)dict->count;
}

static const void *
CFDictionaryGetValue(CFDictionaryRef dict, const void *key)
{
	assert(dict != NULL && dict->base.type_id == MOCK_CF_TYPE_DICT);
	for (size_t i = 0; i < dict->count; i++) {
		if (mock_cf_equal(dict->entries[i].key, key)) {
			return dict->entries[i].val;
		}
	}
	return NULL;
}

static void
CFDictionarySetValue(CFMutableDictionaryRef dict, const void *key, const void *value)
{
	assert(dict != NULL && dict->base.type_id == MOCK_CF_TYPE_DICT);
	assert(key != NULL && value != NULL);
	for (size_t i = 0; i < dict->count; i++) {
		if (mock_cf_equal(dict->entries[i].key, key)) {
			CFRetain(value);
			CFRelease(dict->entries[i].val);
			dict->entries[i].val = value;
			return;
		}
	}
	if (dict->count == dict->cap) {
		size_t new_cap = dict->cap ? dict->cap * 2 : 4;
		struct mock_dict_entry *ne = realloc(dict->entries, new_cap * sizeof(*ne));
		assert(ne != NULL);
		dict->entries = ne;
		dict->cap = new_cap;
	}
	dict->entries[dict->count].key = CFRetain(key);
	dict->entries[dict->count].val = CFRetain(value);
	dict->count++;
}

static CFDictionaryRef
CFDictionaryCreate(CFAllocatorRef allocator, const void **keys, const void **values,
    CFIndex numValues, const CFDictionaryKeyCallBacks *keyCallBacks,
    const CFDictionaryValueCallBacks *valueCallBacks)
{
	(void)allocator;
	(void)keyCallBacks;
	(void)valueCallBacks;
	assert(numValues >= 0);
	struct mock_cf_dict *d = calloc(1, sizeof(*d));
	assert(d != NULL);
	d->base.type_id = MOCK_CF_TYPE_DICT;
	d->base.refcount = 1;
	d->base.immortal = false;
	g_live_heap_cf_objects++;
	for (CFIndex i = 0; i < numValues; i++) {
		CFDictionarySetValue(d, keys[i], values[i]);
	}
	return d;
}

static CFMutableDictionaryRef
CFDictionaryCreateMutableCopy(CFAllocatorRef allocator, CFIndex capacity, CFDictionaryRef theDict)
{
	(void)allocator;
	(void)capacity;
	assert(theDict != NULL && theDict->base.type_id == MOCK_CF_TYPE_DICT);
	struct mock_cf_dict *d = calloc(1, sizeof(*d));
	assert(d != NULL);
	d->base.type_id = MOCK_CF_TYPE_DICT;
	d->base.refcount = 1;
	d->base.immortal = false;
	g_live_heap_cf_objects++;
	for (size_t i = 0; i < theDict->count; i++) {
		CFDictionarySetValue(d, theDict->entries[i].key, theDict->entries[i].val);
	}
	return d;
}

static CFNumberRef
CFNumberCreate(CFAllocatorRef allocator, int theType, const void *valuePtr)
{
	(void)allocator;
	assert(theType == kCFNumberIntType && valuePtr != NULL);
	struct mock_cf_number *n = calloc(1, sizeof(*n));
	assert(n != NULL);
	n->base.type_id = MOCK_CF_TYPE_NUMBER;
	n->base.refcount = 1;
	n->base.immortal = false;
	n->value = *(const int *)valuePtr;
	g_live_heap_cf_objects++;
	return n;
}

static CFTypeRef
mock_create_other_type(uint64_t tag)
{
	struct mock_cf_other *o = calloc(1, sizeof(*o));
	assert(o != NULL);
	o->base.type_id = MOCK_CF_TYPE_OTHER;
	o->base.refcount = 1;
	o->base.immortal = false;
	o->tag = tag;
	g_live_heap_cf_objects++;
	return o;
}

CFTypeRef
MGCopyAnswer(CFStringRef key)
{
	(void)key;
	g_mg_passthrough_calls++;
	return NULL;
}

/* ---- Include the ACTUAL production C implementations ---- */
#define HAKIOS_HOST_TEST 1
#include "src/inject_mad.c"
#include "src/inject_quiesce.c"

static void
assert_dict_is_activated(CFTypeRef out)
{
	assert(out != NULL);
	assert(CFGetTypeID(out) == CFDictionaryGetTypeID());
	CFTypeRef val = CFDictionaryGetValue((CFDictionaryRef)out, CFSTR("ActivationState"));
	assert(val != NULL);
	assert(CFGetTypeID(val) == CFStringGetTypeID());
	char buf[64] = "";
	assert(CFStringGetCString((CFStringRef)val, buf, sizeof(buf), kCFStringEncodingUTF8));
	assert(strcmp(buf, "Activated") == 0);
}

int
main(void)
{
	/* Redirect fd 2 temporarily during rate-limit test to count exact log lines */
	int saved_stderr = dup(2);
	int pipefd[2];
	assert(saved_stderr >= 0);
	assert(pipe(pipefd) == 0);
	assert(fcntl(pipefd[0], F_SETFL, O_NONBLOCK) == 0);
	assert(dup2(pipefd[1], 2) == 2);

	/* 1. iOS 27.2 single-entry CFDictionaryRef (@{ @"ActivationState": @"Unactivated" }) */
	{
		CFStringRef unact = mock_cfstring_create_heap("Unactivated");
		const void *k[1] = { CFSTR("ActivationState") };
		const void *v[1] = { unact };
		CFDictionaryRef in = CFDictionaryCreate(NULL, k, v, 1,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFRelease(unact);

		bool needs_rel = false;
		CFTypeRef out = mad_prepare_activated_state(in, NULL, &needs_rel);
		assert(needs_rel == true);
		assert_dict_is_activated(out);
		assert(CFDictionaryGetCount((CFDictionaryRef)out) == 1);

		/* Input dictionary must remain untouched ("Unactivated") */
		char orig_buf[32] = "";
		CFTypeRef orig_val = CFDictionaryGetValue(in, CFSTR("ActivationState"));
		assert(CFStringGetCString((CFStringRef)orig_val, orig_buf, sizeof(orig_buf), kCFStringEncodingUTF8));
		assert(strcmp(orig_buf, "Unactivated") == 0);

		CFRelease(out);
		CFRelease(in);
		assert(g_live_heap_cf_objects == 0);
	}

	/* 2. Multi-key CFDictionaryRef (extra keys must be preserved!) + non-string value inside dict */
	{
		CFStringRef extra_v = mock_cfstring_create_heap("24B119");
		int num_raw = 7;
		CFNumberRef num_v = CFNumberCreate(NULL, kCFNumberIntType, &num_raw);
		const void *k[3] = { CFSTR("ActivationState"), CFSTR("LastBuildActivated"), CFSTR("RetryCount") };
		const void *v[3] = { CFSTR("FactoryActivated"), extra_v, num_v };
		CFDictionaryRef in = CFDictionaryCreate(NULL, k, v, 3,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFRelease(extra_v);
		CFRelease(num_v);

		bool needs_rel = false;
		CFTypeRef out = mad_prepare_activated_state(in, (const void *)0xdeadbeefUL, &needs_rel);
		assert(needs_rel == true);
		assert_dict_is_activated(out);
		assert(CFDictionaryGetCount((CFDictionaryRef)out) == 3);

		CFTypeRef kept_build = CFDictionaryGetValue((CFDictionaryRef)out, CFSTR("LastBuildActivated"));
		assert(kept_build != NULL && CFGetTypeID(kept_build) == CFStringGetTypeID());
		char b_buf[32] = "";
		assert(CFStringGetCString((CFStringRef)kept_build, b_buf, sizeof(b_buf), kCFStringEncodingUTF8));
		assert(strcmp(b_buf, "24B119") == 0);

		CFTypeRef kept_num = CFDictionaryGetValue((CFDictionaryRef)out, CFSTR("RetryCount"));
		assert(kept_num != NULL && CFGetTypeID(kept_num) == CFNumberGetTypeID());
		assert(((const struct mock_cf_number *)kept_num)->value == 7);

		CFRelease(out);
		CFRelease(in);
		assert(g_live_heap_cf_objects == 0);
	}

	/* 3. CFDictionaryRef missing ActivationState key OR with non-string ActivationState value */
	{
		int bad_val = 99;
		CFNumberRef bad_num = CFNumberCreate(NULL, kCFNumberIntType, &bad_val);
		const void *k[1] = { CFSTR("ActivationState") };
		const void *v[1] = { bad_num };
		CFDictionaryRef in = CFDictionaryCreate(NULL, k, v, 1,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFRelease(bad_num);

		bool needs_rel = false;
		CFTypeRef out = mad_prepare_activated_state(in, NULL, &needs_rel);
		assert(needs_rel == true);
		assert_dict_is_activated(out);
		CFRelease(out);
		CFRelease(in);
		assert(g_live_heap_cf_objects == 0);
	}

	/* 4. iOS 16.5 CFStringRef fallback (ONLY when state != NULL && CFGetTypeID == CFStringGetTypeID) */
	{
		CFStringRef in_str = mock_cfstring_create_heap("Unactivated");
		bool needs_rel = true;
		CFTypeRef out = mad_prepare_activated_state(in_str, NULL, &needs_rel);
		assert(needs_rel == false);
		assert(out != NULL && CFGetTypeID(out) == CFStringGetTypeID());
		char s_buf[32] = "";
		assert(CFStringGetCString((CFStringRef)out, s_buf, sizeof(s_buf), kCFStringEncodingUTF8));
		assert(strcmp(s_buf, "Activated") == 0);
		CFRelease(in_str);
		assert(g_live_heap_cf_objects == 0);
	}

	/* 5. NULL state input -> constructs @{ @"ActivationState": @"Activated" } */
	{
		bool needs_rel = false;
		CFTypeRef out = mad_prepare_activated_state(NULL, NULL, &needs_rel);
		assert(needs_rel == true);
		assert_dict_is_activated(out);
		assert(CFDictionaryGetCount((CFDictionaryRef)out) == 1);
		CFRelease(out);
		assert(g_live_heap_cf_objects == 0);
	}

	/* 6. Unexpected CFTypeID inputs (CFNumberRef & custom type 999) -> 0 crash, returns Activated dict */
	{
		int x = 1234;
		CFNumberRef in_num = CFNumberCreate(NULL, kCFNumberIntType, &x);
		CFTypeRef in_other = mock_create_other_type(0xcafebabeULL);

		bool needs_rel = false;
		CFTypeRef out1 = mad_prepare_activated_state(in_num, NULL, &needs_rel);
		assert(needs_rel == true);
		assert_dict_is_activated(out1);
		CFRelease(out1);

		needs_rel = false;
		CFTypeRef out2 = mad_prepare_activated_state(in_other, NULL, &needs_rel);
		assert(needs_rel == true);
		assert_dict_is_activated(out2);
		CFRelease(out2);

		CFRelease(in_num);
		CFRelease(in_other);
		assert(g_live_heap_cf_objects == 0);
	}

	/* 7. Stress 1000 mixed queries & verify rate-limit logged EXACTLY 2 lines! */
	for (int i = 0; i < 1000; i++) {
		bool needs_rel = false;
		CFTypeRef out = NULL;
		if ((i & 3) == 0) {
			const void *k[1] = { CFSTR("ActivationState") };
			const void *v[1] = { CFSTR("Unactivated") };
			CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 1,
			    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			out = mad_prepare_activated_state(d, NULL, &needs_rel);
			CFRelease(d);
			assert_dict_is_activated(out);
		} else if ((i & 3) == 1) {
			out = mad_prepare_activated_state(CFSTR("Unactivated"), NULL, &needs_rel);
			assert(CFGetTypeID(out) == CFStringGetTypeID());
		} else if ((i & 3) == 2) {
			out = mad_prepare_activated_state(NULL, NULL, &needs_rel);
			assert_dict_is_activated(out);
		} else {
			CFTypeRef oth = mock_create_other_type((uint64_t)i);
			out = mad_prepare_activated_state(oth, NULL, &needs_rel);
			CFRelease(oth);
			assert_dict_is_activated(out);
		}
		if (needs_rel && out != NULL) {
			CFRelease(out);
		}
	}
	assert(g_live_heap_cf_objects == 0);

	/* Drain pipe and count lines written by mad_prepare_activated_state */
	char log_capture[4096] = "";
	ssize_t nread = read(pipefd[0], log_capture, sizeof(log_capture) - 1);
	assert(nread > 0);
	log_capture[nread] = '\0';
	int newlines = 0;
	for (ssize_t i = 0; i < nread; i++) {
		if (log_capture[i] == '\n') {
			newlines++;
		}
	}
	assert(newlines == 2 && "Expected say() rate-limit to emit at most 2 query log lines!");

	/* Restore real stderr */
	assert(dup2(saved_stderr, 2) == 2);
	close(saved_stderr);
	close(pipefd[0]);
	close(pipefd[1]);

	/* 8. Test watched_MGCopyAnswer dev-fusing + non-string key safety */
	{
		ours = true;
		CFTypeRef r0 = watched_MGCopyAnswer(CFSTR("CertificateProductionStatus"));
		assert(r0 != NULL && CFGetTypeID(r0) == CFNumberGetTypeID());
		assert(((const struct mock_cf_number *)r0)->value == 0);
		CFRelease(r0);

		CFTypeRef r1 = watched_MGCopyAnswer(CFSTR("EffectiveProductionStatusAp"));
		assert(r1 != NULL && ((const struct mock_cf_number *)r1)->value == 0);
		CFRelease(r1);

		CFTypeRef r2 = watched_MGCopyAnswer(CFSTR("CertificateSecurityMode"));
		assert(r2 != NULL && ((const struct mock_cf_number *)r2)->value == 1);
		CFRelease(r2);

		CFTypeRef r3 = watched_MGCopyAnswer(CFSTR("EffectiveSecurityModeSEP"));
		assert(r3 != NULL && ((const struct mock_cf_number *)r3)->value == 1);
		CFRelease(r3);

		/* Non-matching key & non-string key & NULL key */
		assert(watched_MGCopyAnswer(CFSTR("ProductType")) == NULL);
		assert(watched_MGCopyAnswer(NULL) == NULL);
		CFTypeRef bogus_key = mock_create_other_type(42);
		assert(watched_MGCopyAnswer((CFStringRef)bogus_key) == NULL);
		CFRelease(bogus_key);
		assert(g_mg_passthrough_calls == 3);
		assert(g_live_heap_cf_objects == 0);
	}

	/* 9. Test inject_quiesce.c exact 5-daemon target matching + forked child pause()/SIGTERM lifecycle */
	{
		const char *targets[5] = {
			"bluetoothd",
			"safetyalertsd",
			"spaceattributiond",
			"destinationd",
			"navd",
		};
		for (size_t ti = 0; ti < 5; ti++) {
			assert(hakios_should_quiesce(targets[ti]) == true);
		}

		assert(hakios_should_quiesce(NULL) == false);
		assert(hakios_should_quiesce("") == false);
		assert(hakios_should_quiesce("BlueTool") == false);
		assert(hakios_should_quiesce("bluetoothaudiod") == false);
		assert(hakios_should_quiesce("bluetoothuserd") == false);
		assert(hakios_should_quiesce("bluetoothd_helper") == false);
		assert(hakios_should_quiesce("destination") == false);
		assert(hakios_should_quiesce("destinationd_helper") == false);
		assert(hakios_should_quiesce("nav") == false);
		assert(hakios_should_quiesce("navd_helper") == false);
		assert(hakios_should_quiesce("navigated") == false);
		assert(hakios_should_quiesce("iapd") == false);
		assert(hakios_should_quiesce("iap2d") == false);
		assert(hakios_should_quiesce("locationd") == false);
		assert(hakios_should_quiesce("gpsd") == false);
		assert(hakios_should_quiesce("Maps") == false);
		assert(hakios_should_quiesce("mobileactivationd") == false);
		assert(hakios_should_quiesce("SpringBoard") == false);
		assert(hakios_should_quiesce("launchd") == false);

		for (size_t ti = 0; ti < 5; ti++) {
			int qpipe[2];
			assert(pipe(qpipe) == 0);
			pid_t child = fork();
			assert(child >= 0);
			if (child == 0) {
				close(qpipe[0]);
				dup2(qpipe[1], 2);
				close(qpipe[1]);
				hakios_quiesce_park_forever(targets[ti]);
				_exit(99);
			}
			close(qpipe[1]);
			char qbuf[256] = "";
			ssize_t qn = read(qpipe[0], qbuf, sizeof(qbuf) - 1);
			close(qpipe[0]);
			assert(qn > 0);
			qbuf[qn] = '\0';

			char expected[256];
			snprintf(expected, sizeof(expected), "hakios: quiesced %s[%d]\n", targets[ti], (int)child);
			assert(strcmp(qbuf, expected) == 0);

			/* Verify child is still alive (parked in pause()), then terminate cleanly with SIGTERM */
			int status = 0;
			pid_t w0 = waitpid(child, &status, WNOHANG);
			assert(w0 == 0 && "Quiesced child exited prematurely instead of blocking in pause()!");

			assert(kill(child, SIGTERM) == 0);
			pid_t w1 = waitpid(child, &status, 0);
			assert(w1 == child);
			assert(WIFEXITED(status) && WEXITSTATUS(status) == SIGTERM);
		}
	}

	printf("ALL ASAN+UBSAN UNIT TESTS PASSED:\n");
	printf("  - inject_mad: dict (1-key, multi-key, non-string val), string fallback, NULL, unexpected CFTypeID\n");
	printf("  - inject_mad: rate-limited query logs = %d lines across 1,006 queries\n", newlines);
	printf("  - inject_mad: live heap CF objects = %ld (0 leaks)\n", g_live_heap_cf_objects);
	printf("  - inject_quiesce: exact 5-daemon filter (bluetoothd, safetyalertsd, spaceattributiond, destinationd, navd) + forked pause()/SIGTERM verified\n");
	return 0;
}
