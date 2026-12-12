/* Linux AArch64 fastmem signal-handler ownership across core unload/reload.
 * Build: cmake --build build --target jit-handlers-test
 * Run: build/jit-handlers-test
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include "psx.h"

#define CHECK(test, message) do { if (!(test)) { fprintf(stderr, "FAIL: %s\n", message); exit(1); } } while (0)

#if defined(__aarch64__) && defined(__linux__)
static void original(int sig) {}
static void replacement(int sig, siginfo_t* info, void* context) {}

static struct sigaction action(int sig) {
	struct sigaction sa;
	CHECK(!sigaction(sig, NULL, &sa), "read signal handler");
	return sa;
}

static bool same(struct sigaction a, struct sigaction b) {
	if ((a.sa_flags & SA_SIGINFO) != (b.sa_flags & SA_SIGINFO)) return false;
	return a.sa_flags & SA_SIGINFO ? a.sa_sigaction == b.sa_sigaction : a.sa_handler == b.sa_handler;
}

static void cycle(unsigned replace) {
	const int signals[2] = { SIGSEGV, SIGBUS };
	struct sigaction expected[2] = { action(SIGSEGV), action(SIGBUS) };
	struct Psx* p = psxCreate();
	CHECK(p && p->jit, "create AArch64 JIT");
	for (unsigned i = 0; i < 2; i++) {
		CHECK(!same(action(signals[i]), expected[i]), "fastmem installed its signal handler");
		if (replace & (1u << i)) {
			struct sigaction next = { 0 };
			next.sa_sigaction = replacement;
			next.sa_flags = SA_SIGINFO;
			sigemptyset(&next.sa_mask);
			CHECK(!sigaction(signals[i], &next, NULL), "frontend replaces one handler");
			expected[i] = action(signals[i]);
		}
	}
	jitFree(p);
	for (unsigned i = 0; i < 2; i++) CHECK(same(action(signals[i]), expected[i]), "unload restores only handlers owned by the core");
	psxDestroy(p);
}

// A frontend (SDL in some builds) replaces both handlers after the game loaded: the next frame takes them
// back, and unloading leaves the frontend's.
static void reclaim(void) {
	const int signals[2] = { SIGSEGV, SIGBUS };
	struct Psx* p = psxCreate();
	CHECK(p && p->jit, "create AArch64 JIT");
	struct sigaction ours[2] = { action(SIGSEGV), action(SIGBUS) }, theirs[2];
	for (unsigned i = 0; i < 2; i++) {
		struct sigaction next = { 0 };
		next.sa_sigaction = replacement;
		next.sa_flags = SA_SIGINFO;
		sigemptyset(&next.sa_mask);
		CHECK(!sigaction(signals[i], &next, NULL), "frontend replaces the handler after load");
		theirs[i] = action(signals[i]);
	}
	jitClaimFaults(p);
	for (unsigned i = 0; i < 2; i++) CHECK(same(action(signals[i]), ours[i]), "the next frame takes the handler back");
	jitClaimFaults(p);
	for (unsigned i = 0; i < 2; i++) CHECK(same(action(signals[i]), ours[i]), "taking it back again changes nothing");
	jitFree(p);
	for (unsigned i = 0; i < 2; i++) CHECK(same(action(signals[i]), theirs[i]), "unload leaves the frontend's handler");
	psxDestroy(p);
}
#endif

int main(void) {
#if defined(__aarch64__) && defined(__linux__)
	setenv("PSX_JIT", "1", 1);
	setenv("PSX_GPU_THREAD", "0", 1);
	struct sigaction saved[2] = { action(SIGSEGV), action(SIGBUS) };
	struct sigaction initial = { 0 };
	initial.sa_handler = original;
	sigemptyset(&initial.sa_mask);
	CHECK(!sigaction(SIGSEGV, &initial, NULL) && !sigaction(SIGBUS, &initial, NULL), "install frontend handlers");
	for (unsigned replacementMask = 0; replacementMask < 4; replacementMask++) {
		cycle(replacementMask);
		cycle(0);  // Reload must install both traps after either frontend replacement.
	}
	reclaim();
	CHECK(!sigaction(SIGSEGV, &saved[0], NULL) && !sigaction(SIGBUS, &saved[1], NULL), "restore test process handlers");
	puts("PASS: eight fastmem unload/reload cycles restore handlers and preserve independent frontend replacements;"
	     " a handler replaced after load is taken back");
	return 0;
#else
	fputs("SKIP: fastmem signal handlers are Linux AArch64 only\n", stderr);
	return 77;
#endif
}
