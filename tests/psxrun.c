/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/perf_event.h>
#endif
#include "psx.h"
#include "disc.h"
#include "gles.h"
#include "glr.h"
#include "texrep.h"
#include "archive.h"

// psxrun bios frames [exe]: runs headless (bios "open" is the built-in one); PSXRUN_SHOTS=dir/prefix saves pictures at PSXRUN_AT=frame,frame...
// PSXRUN_PRESS="from-to:buttons,..." holds pad 1 buttons (hex, pad order: 0x0008 Start, 0x4000 Cross,
// 0x0010 Up, 0x0040 Down, ...) over those frames; "every/len@from:buttons" repeats from a frame on.


// PSXRUN_PROF=n (from frame n): samples where the emulation's thread is every 100 us of its CPU time (the drawing
// and disc threads aren't sampled), then prints the guest instructions the recompiled code spent it
// on and the host addresses outside it (for nm).
static uintptr_t profSamples[1 << 22];
static uint32_t profSeqs[1 << 22];
static volatile int profCount;
static timer_t profTimer;

// Every block the recompiler made, in order: a sample in its code is its if it was the last made there
// before the sample (the Fast mode throws blocks away and makes new ones in their place).
struct ProfBlock {
	uintptr_t start, end;
	uint32_t pc;
	int count;
	uint32_t words[32];
	uint16_t at[32];
};
static struct ProfBlock* profBlocks;
static int profBlockCount, profBlockRoom;
static volatile uint32_t profSeq;

// PSXRUN_PERFMAP: perf's map of the recompiled code, a symbol for each guest instruction (pc and opcode)
static FILE* perfMap;
static void perfCompiled(uint32_t pc, int count, const uint32_t* words, const uint8_t* start, const uint8_t* end,
                         const uint16_t* at) {
	for (int i = 0; i < count; i++) {
		uintptr_t a = (uintptr_t) start + at[i], z = i + 1 < count ? (uintptr_t) start + at[i + 1] : (uintptr_t) end;
		uint32_t w = words[i], op = w >> 26;
		if (z > a) fprintf(perfMap, "%lx %lx g%08x_%02x%s\n", (unsigned long) a, (unsigned long) (z - a), pc + 4 * i, op ? op : 0x40 | (w & 63), i + 1 == count ? "_end" : "");
	}
}

static void profCompiled(uint32_t pc, int count, const uint32_t* words, const uint8_t* start, const uint8_t* end,
                         const uint16_t* at) {
	if (profBlockCount == profBlockRoom) {
		profBlockRoom = profBlockRoom ? profBlockRoom * 2 : 65536;
		profBlocks = realloc(profBlocks, (size_t) profBlockRoom * sizeof *profBlocks);
	}
	struct ProfBlock* b = &profBlocks[profBlockCount++];
	b->start = (uintptr_t) start;
	b->end = (uintptr_t) end;
	b->pc = pc;
	b->count = count > 32 ? 32 : count;
	memcpy(b->words, words, (size_t) b->count * 4);
	memcpy(b->at, at, (size_t) b->count * 2);
	profSeq = (uint32_t) profBlockCount;
}

static void profHandler(int sig, siginfo_t* info, void* context) {
#if defined(__x86_64__)
	uintptr_t ip = ((ucontext_t*) context)->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
	uintptr_t ip = ((ucontext_t*) context)->uc_mcontext.pc;
#else
	uintptr_t ip = 0;
#endif
	if (profCount < (int) (sizeof profSamples / sizeof *profSamples)) {
		profSeqs[profCount] = profSeq;
		profSamples[profCount++] = ip;
	}
}

// PSXRUN_COUNT=1: the emulation thread's instructions and cycles from PSXRUN_FROM on (Linux), steadier
// than the time for comparing builds
static int counters[2] = { -1, -1 };
static void countStart(void) {
#if defined(__linux__)
	static const uint64_t events[2] = { PERF_COUNT_HW_INSTRUCTIONS, PERF_COUNT_HW_CPU_CYCLES };
	for (int c = 0; c < 2; c++) {
		struct perf_event_attr a = { .type = PERF_TYPE_HARDWARE, .size = sizeof a, .config = events[c], .exclude_kernel = 1, .exclude_hv = 1 };
		counters[c] = (int) syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
	}
#endif
}

static void countReport(void) {
	uint64_t n[2] = { 0, 0 };
	for (int c = 0; c < 2; c++) {
		if (counters[c] < 0 || read(counters[c], &n[c], sizeof n[c]) != sizeof n[c]) n[c] = 0;
	}
	if (counters[0] >= 0) fprintf(stderr, "count: %.4f G instructions, %.4f G cycles\n", n[0] / 1e9, n[1] / 1e9);
}

static void profStart(void) {
	struct sigaction sa = { 0 };
	sa.sa_sigaction = profHandler;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigaction(SIGPROF, &sa, NULL);
	struct sigevent ev = { 0 };
	ev.sigev_notify = SIGEV_THREAD_ID;
	ev.sigev_signo = SIGPROF;
	ev._sigev_un._tid = (pid_t) syscall(SYS_gettid);
	struct itimerspec t = { { 0, 100000 }, { 0, 100000 } };
	if (timer_create(CLOCK_THREAD_CPUTIME_ID, &ev, &profTimer) == 0) timer_settime(profTimer, 0, &t, NULL);
}

static int countDesc(const void* a, const void* b) {
	const uint64_t* x = a;
	const uint64_t* y = b;
	return x[1] < y[1] ? 1 : x[1] > y[1] ? -1 : 0;
}

static void profReport(struct Psx* p) {
	timer_delete(profTimer);
	int n = profCount, inJit = 0;
	// guest opcode classes in recompiled code, and host addresses elsewhere (by 64-byte bucket)
	static uint64_t ops[64][2], host[1 << 16][2];
	int hosts = 0, guests = 0, versions[3] = { 0 };
	static uint64_t guest[4096][2], fns[64][2];
	int last = 0;  // samples in a block's last instruction, its way out included
	for (int i = 0; i < 64; i++) ops[i][0] = fns[i][0] = i;
	// Each sample's block: the compile log replayed in order, the code's owner by 16-byte unit
	uintptr_t base = ~(uintptr_t) 0, top = 0;
	for (int e = 0; e < profBlockCount; e++) {
		if (profBlocks[e].start < base) base = profBlocks[e].start;
		if (profBlocks[e].end > top) top = profBlocks[e].end;
	}
	int* owner = NULL;
	int* order = malloc((size_t) (n ? n : 1) * sizeof *order);
	uint32_t* samplePc = calloc((size_t) (n ? n : 1), sizeof *samplePc);
	uint32_t* sampleInstr = calloc((size_t) (n ? n : 1), sizeof *sampleInstr);
	if (profBlockCount) {
		owner = malloc(((top - base) / 16 + 1) * sizeof *owner);
		memset(owner, 0xff, ((top - base) / 16 + 1) * sizeof *owner);
		for (int i = 0; i < n; i++) order[i] = i;
		// samples by the compile count they were taken at (insertion sort on runs: they're nearly in order)
		for (int i = 1; i < n; i++) {
			int v = order[i], k = i;
			while (k > 0 && profSeqs[order[k - 1]] > profSeqs[v]) { order[k] = order[k - 1]; k--; }
			order[k] = v;
		}
		int applied = 0;
		for (int q = 0; q < n; q++) {
			int i = order[q];
			while (applied < (int) profSeqs[i] && applied < profBlockCount) {
				struct ProfBlock* e = &profBlocks[applied];
				for (uintptr_t u = (e->start - base) / 16; u <= (e->end - 1 - base) / 16; u++) owner[u] = applied;
				applied++;
			}
			uintptr_t a = profSamples[i];
			if (a < base || a >= top) continue;
			int e = owner[(a - base) / 16];
			if (e < 0 || a < profBlocks[e].start || a >= profBlocks[e].end) continue;
			struct ProfBlock* b = &profBlocks[e];
			int w = 0;
			while (w + 1 < b->count && a >= b->start + b->at[w + 1]) w++;
			samplePc[i] = b->pc + 4 * w;
			sampleInstr[i] = b->words[w];
			if (w == b->count - 1) last++;
		}
	}
	for (int i = 0; i < n; i++) {
		uint32_t instr = sampleInstr[i];
		int version = 0;
		uint32_t pc = samplePc[i];
		if (!pc) {
			uint32_t unused;
			pc = jitDescribe(p, (const void*) profSamples[i], &unused, &version) ? 1 : 0;
		}
		if (pc) {
			inJit++;
			if (pc > 1) versions[version]++;
			if (pc > 1) {
				int g;
				for (g = 0; g < guests && guest[g][0] != pc; g++) {}
				if (g == guests && guests < 4096) guest[guests++][0] = pc;
				if (g < 4096) guest[g][1]++;
			}
			ops[pc == 1 ? 63 : instr >> 26][1]++;
			if (pc > 1 && !(instr >> 26)) fns[instr & 63][1]++;
			continue;
		}
		uintptr_t a = profSamples[i];
		int k;
		for (k = 0; k < hosts && host[k][0] != a; k++) {}
		if (k == hosts && hosts < (1 << 16)) host[hosts++][0] = a;
		if (k < (1 << 16)) host[k][1]++;
	}
	qsort(ops, 64, sizeof ops[0], countDesc);
	fprintf(stderr, "prof versions: generic %d clean %d careful %d\n", versions[0], versions[1], versions[2]);
	fprintf(stderr, "prof: %d samples, %d in recompiled code, profReport at %lx\n", n, inJit, (unsigned long) (uintptr_t) profReport);
	for (int i = 0; i < 12 && ops[i][1]; i++) fprintf(stderr, "prof op %02x %.1f%%\n", (int) ops[i][0], 100.0 * ops[i][1] / n);
	qsort(fns, 64, sizeof fns[0], countDesc);
	for (int i = 0; i < 8 && fns[i][1]; i++) fprintf(stderr, "prof special %02x %.1f%%\n", (int) fns[i][0], 100.0 * fns[i][1] / n);
	fprintf(stderr, "prof last instruction %.1f%%\n", 100.0 * last / n);
	qsort(guest, guests, sizeof guest[0], countDesc);
	for (int i = 0; i < 30 && i < guests; i++) fprintf(stderr, "prof guest %08lx %lu\n", (unsigned long) guest[i][0], (unsigned long) guest[i][1]);
	qsort(host, hosts, sizeof host[0], countDesc);
	for (int i = 0; i < hosts; i++) fprintf(stderr, "prof host %lx %lu\n", (unsigned long) host[i][0], (unsigned long) host[i][1]);
	free(owner);
	free(order);
	free(samplePc);
	free(sampleInstr);
}

// The buttons held on a frame from PSXRUN_PRESS.
static uint16_t pressed(const char* script, int frame) {
	uint16_t held = 0;
	const char* s = script;
	while (s && *s) {
		int a = 0, b = 0, c = 0;
		unsigned mask = 0;
		if (sscanf(s, "%d/%d@%d:%x", &a, &b, &c, &mask) == 4) {
			if (frame >= c && (frame - c) % a < b) held |= mask;
		} else if (sscanf(s, "%d-%d:%x", &a, &b, &mask) == 3) {
			if (frame >= a && frame <= b) held |= mask;
		}
		s = strchr(s, ',');
		if (s) s++;
	}
	return held;
}

static void savePpm(struct Psx* p, const char* path) {
	static uint32_t pixels[576 * 768];
	int w, h;
	gpuDisplay(p, pixels, &w, &h);
	FILE* f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (int i = 0; i < w * h; i++) {
		uint8_t rgb[3] = { pixels[i] >> 16, pixels[i] >> 8, pixels[i] };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

static void saveVram(const uint16_t* pixels, const char* path) {
	FILE* f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6\n1024 512\n255\n");
	for (int i = 0; i < 1024 * 512; i++) {
		uint16_t c = pixels[i];
		uint8_t rgb[3] = { (uint8_t) ((c & 31) << 3), (uint8_t) (((c >> 5) & 31) << 3), (uint8_t) (((c >> 10) & 31) << 3) };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

// (Run where the renderer's GL is, with gpuGlRun.)
static void saveGlPicture(struct Glr* glr, void* arg) {
	const char* path = arg;
	int w, h;
	glrPictureSize(glr, &w, &h);
	uint32_t* pixels = malloc((size_t) w * h * 4);
	FILE* f = pixels ? fopen(path, "wb") : NULL;
	if (f) {
		glrReadPicture(glr, pixels);
		fprintf(f, "P6\n%d %d\n255\n", w, h);
		for (int i = 0; i < w * h; i++) {
			uint8_t rgb[3] = { pixels[i] >> 16, pixels[i] >> 8, pixels[i] };
			fwrite(rgb, 1, 3, f);
		}
		fclose(f);
	}
	free(pixels);
}

static void readGlVram(struct Glr* glr, void* vram) {
	glrReadVram(glr, vram);
}

struct ReadPicture { uint32_t* pixels; size_t size; };
static void readGlPicture(struct Glr* glr, void* arg) {
	struct ReadPicture* picture = arg;
	int w, h;
	glrPictureSize(glr, &w, &h);
	size_t size = (size_t) w * h * sizeof *picture->pixels;
	if (size > picture->size) {
		uint32_t* pixels = realloc(picture->pixels, size);
		if (!pixels) { fprintf(stderr, "GPU readback allocation failed\n"); exit(1); }
		picture->pixels = pixels; picture->size = size;
	}
	glrReadPicture(glr, picture->pixels);
}

static double milliseconds(struct timespec a, struct timespec b) {
	return (b.tv_sec - a.tv_sec) * 1000.0 + (b.tv_nsec - a.tv_nsec) / 1e6;
}

static void finishGl(struct Glr* glr, void* arg) {
	(void) arg;
	gfxFinish(glrDevice(glr));
}

static void deviceName(struct Glr* glr, void* name) {
	snprintf(name, 256, "%s", gfxCaps(glrDevice(glr))->renderer);
}

// PSXRUN_GPUTIME=1 reports the GL renderer's GPU time per frame (from its timer queries), and the CPU
// time of the emulation's thread and of everything else (the renderer, the driver), from PSXRUN_FROM on.
// PSXRUN_GPUTIME=2 also splits the GPU time by kind of work (glrGpuTimes), where the timers can overlap.
struct GpuTime {
	bool on;
	uint64_t nanoseconds, frames, parts[GLR_TIMES];
};

static void gpuTimeOn(struct Glr* glr, void* arg) {
	((struct GpuTime*) arg)->on = glrTiming(glr, true);
}

static void gpuTimeRead(struct Glr* glr, void* arg) {
	struct GpuTime* t = arg;
	glrGpuTime(glr, true, &t->nanoseconds, &t->frames);
	glrGpuTimes(glr, t->parts);
}

static double threadCpu(void) {
	struct timespec t;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
	return (double) t.tv_sec + t.tv_nsec / 1e9;
}

static void glOptions(struct Glr* glr, void* options) {
	glrOptions(glr, (int) (intptr_t) options);
}

static void glTexrep(struct Glr* glr, void* t) {
	glrTexrep(glr, t);
}

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: psxrun bios frames [exe]\n");
		return 1;
	}
	struct Psx* p = psxCreate();
	if (!strcmp(argv[1], "open")) psxOpenBios(p);
	else if (!psxLoadBios(p, argv[1])) {
		fprintf(stderr, "can't read the BIOS %s\n", argv[1]);
		return 1;
	}
	const char* image = argc > 3 ? argv[3] : NULL;
	size_t n = image ? strlen(image) : 0;
	// A disc in a .zip or .7z: unpacked into RAM for the run (PSXRUN_ZIP=compressed: LZ4-compressed;
	// =inplace: read in place; =storage: unpacked to /tmp)
	struct Archive* archive = NULL;
	if (image && archiveIs(image)) {
		const char* how = getenv("PSXRUN_ZIP") ? getenv("PSXRUN_ZIP") : "";
		enum ArchiveMode mode = !strcmp(how, "compressed") ? ARCHIVE_RAM_COMPRESSED : !strcmp(how, "inplace") ? ARCHIVE_IN_PLACE :
		                        !strcmp(how, "storage") ? ARCHIVE_STORAGE : ARCHIVE_RAM;
		char error[512], text[512];
		archive = archiveOpen(image, mode, NULL, error, sizeof error);
		if (!archive) {
			fprintf(stderr, "%s: %s\n", image, error);
			return 1;
		}
		archiveDescribe(archive, text, sizeof text);
		fprintf(stderr, "zip: %s\n", text);
		image = archiveImage(archive);
		n = strlen(image);
	}
	if (image && !(n > 4 && !strcasecmp(image + n - 4, ".exe"))) {
		p->disc = discOpen(image);
		if (!p->disc) {
			fprintf(stderr, "can't read the disc %s\n", image);
			return 1;
		}
		p->region = discRegion(p->disc);
		p->pal = p->region == 'E';
		image = NULL;
	}
	// PSXRUN_DISC=image: that disc in the drive while an EXE runs (ps1-tests' cdrom tests)
	if (image && getenv("PSXRUN_DISC")) {
		p->disc = discOpen(getenv("PSXRUN_DISC"));
		if (!p->disc) {
			fprintf(stderr, "can't read the disc %s\n", getenv("PSXRUN_DISC"));
			return 1;
		}
	}
	sioFormatCard(&p->sio.card[0]);
	// PSXRUN_PROGRESSIVE=1: 480i drawn and shown whole
	p->gpu.progressive = getenv("PSXRUN_PROGRESSIVE") && strcmp(getenv("PSXRUN_PROGRESSIVE"), "0");
	// PSXRUN_CROP=top,bottom,left,right: the line and pixel offsets (the GL picture's)
	if (getenv("PSXRUN_CROP")) sscanf(getenv("PSXRUN_CROP"), "%d,%d,%d,%d", &p->cropLines[0], &p->cropLines[1], &p->cropDots[0], &p->cropDots[1]);
	// PSXRUN_NTSC=1: a PAL game at NTSC timing
	if (getenv("PSXRUN_NTSC")) {
		p->pal = false;
		p->gpu.forceNtsc = true;
	}
	// PSXRUN_CARD1=file, PSXRUN_CARD2=file: the cards from those files (card 2 is in only then),
	// written back to file.out at the end when the game wrote to them
	const char* cardFiles[2] = { getenv("PSXRUN_CARD1"), getenv("PSXRUN_CARD2") };
	for (int i = 0; i < 2; i++) {
		if (!cardFiles[i]) continue;
		sioFormatCard(&p->sio.card[i]);
		FILE* f = fopen(cardFiles[i], "rb");
		if (f && fread(p->sio.card[i].data, 1, sizeof p->sio.card[i].data, f) != sizeof p->sio.card[i].data) sioFormatCard(&p->sio.card[i]);
		if (f) fclose(f);
	}
	// PSXRUN_TAP=1, 2 or 3: a multitap in port 1, port 2 or both (its other pads digital, nothing pressed)
	int taps = getenv("PSXRUN_TAP") ? atoi(getenv("PSXRUN_TAP")) : 0;
	p->sio.tap[0].on = taps & 1;
	p->sio.tap[1].on = taps & 2;
	// PSXRUN_PAD=negcon, mouse, gun, justifier or jogcon: that in port 1 (a NeGcon's twist centred; a gun aimed at the
	// display's middle, PSXRUN_PRESS's Circle its trigger, Start A, Cross B)
	if (getenv("PSXRUN_PAD")) {
		p->sio.pad[0].negcon = !strcmp(getenv("PSXRUN_PAD"), "negcon");
		p->sio.pad[0].mouse = !strcmp(getenv("PSXRUN_PAD"), "mouse");
		p->sio.pad[0].gun = !strcmp(getenv("PSXRUN_PAD"), "gun");
		p->sio.pad[0].justifier = !strcmp(getenv("PSXRUN_PAD"), "justifier");
		p->sio.pad[0].jogcon = !strcmp(getenv("PSXRUN_PAD"), "jogcon");
		p->sio.pad[0].dualAnalog = !strcmp(getenv("PSXRUN_PAD"), "dualanalog");
		p->sio.pad[0].twist = 128;
	}
	// PSXRUN_DUALSHOCK=1: a DualShock in port 1 (PSXRUN_ANALOG=1: in analog mode), sticks centred
	p->sio.pad[0].dualShock = getenv("PSXRUN_DUALSHOCK") && strcmp(getenv("PSXRUN_DUALSHOCK"), "0");
	p->sio.pad[0].analogMode = getenv("PSXRUN_ANALOG") && strcmp(getenv("PSXRUN_ANALOG"), "0");
	memset(p->sio.pad[0].axes, 128, sizeof p->sio.pad[0].axes);
	// PSXRUN_RAM8=1: a development console's 8 MB of RAM
	psxRam8(p, getenv("PSXRUN_RAM8") && strcmp(getenv("PSXRUN_RAM8"), "0"));
	psxReset(p);
	if (image) {
		FILE* f = fopen(image, "rb");
		if (!f) return 1;
		fseek(f, 0, SEEK_END);
		p->exeSize = ftell(f);
		fseek(f, 0, SEEK_SET);
		p->exe = malloc(p->exeSize);
		if (fread(p->exe, 1, p->exeSize, f) != p->exeSize) return 1;
		fclose(f);
	}
	int frames = atoi(argv[2]);
	const char* shots = getenv("PSXRUN_SHOTS");
	const char* at = getenv("PSXRUN_AT");
	const char* wavPath = getenv("PSXRUN_WAV");
	FILE* wav = wavPath ? fopen(wavPath, "wb") : NULL;
	uint32_t wavBytes = 0;
	if (wav) fwrite("RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0\x44\xac\0\0\x10\xb1\x02\0\x04\0\x10\0data\0\0\0\0", 1, 44, wav);
	static int16_t audio[4096 * 2];
	clock_t start = clock();
	struct timespec wallStart;
	clock_gettime(CLOCK_MONOTONIC, &wallStart);
	if (getenv("PSXRUN_WATCH")) p->watch = strtoul(getenv("PSXRUN_WATCH"), NULL, 16);
	if (getenv("PSXRUN_PCSTOP")) {
		p->pcRing = calloc(256, 4);
		p->pcStop = strtoul(getenv("PSXRUN_PCSTOP"), NULL, 16);
	}
	// PSX_RENDERER=gl or vulkan: the GPU renderer also draws a picture (at PSX_SCALE times) on gfx's GL or
	// Vulkan, saved next to the software one (prefix-gl-frame.ppm). PSXRUN_GLVRAM=file saves its VRAM at
	// the end. PSXRUN_SHADER_CACHE=dir keeps compiled programs and pipelines in dir.
	if (getenv("PSXRUN_SHADER_CACHE")) glesCacheDir(getenv("PSXRUN_SHADER_CACHE"));
	const char* renderer = getenv("PSX_RENDERER");
	if (renderer && (!strcmp(renderer, "gl") || !strcmp(renderer, "vulkan"))) {
		char error[256] = "";
		// PSXRUN_FETCH=1 or 0: on GPUs that can read what they draw over, blend semi-transparency in the
		// shader always, or only where the blend unit can't (glrFetch). Unset, it does what suits the API.
		if (getenv("PSXRUN_FETCH")) glrFetch = atoi(getenv("PSXRUN_FETCH"));
		// The renderer on a thread of its own unless PSX_GL_THREAD=0
		bool threaded = !getenv("PSX_GL_THREAD") || strcmp(getenv("PSX_GL_THREAD"), "0");
		p->softPicture = shots != NULL;
		// The renderer's device is gfx on psxrun's own EGL context with no window, or on its own Vulkan
		// device (PSXRUN_VALIDATION=1 adds the validation layer and counts its errors). Each frame is
		// flushed, as it would be when a frontend shows it.
		static struct GfxOwnHost own;
		own = (struct GfxOwnHost) { .vulkan = !strcmp(renderer, "vulkan"), .application = "psxrun", .cacheDirectory = getenv("PSXRUN_SHADER_CACHE"),
			                        .validation = getenv("PSXRUN_VALIDATION") && strcmp(getenv("PSXRUN_VALIDATION"), "0") };
		struct GfxHost host = gfxOwnHost(&own);
		if (!gpuGlStart(p, &host, getenv("PSX_SCALE") ? atoi(getenv("PSX_SCALE")) : 1, threaded, error, sizeof error)) {
			fprintf(stderr, "GPU renderer: %s\n", error);
			return 1;
		}
		// PSXRUN_GPUONLY=1: only the GPU renderer draws, and VRAM is read back from it when something reads
		// it (gpuSetGpuOnly). There's no software picture then. =auto works like the core's Auto, giving up
		// if VRAM is read back on most frames.
		if (getenv("PSXRUN_GPUONLY") && strcmp(getenv("PSXRUN_GPUONLY"), "0")) {
			p->gpuOnlyAuto = !strcmp(getenv("PSXRUN_GPUONLY"), "auto");
			gpuSetGpuOnly(p, true);
		}
		// PSXRUN_TEXTURES=dir, PSXRUN_TEXDUMP=dir: texture replacement and dump folders (PSXRUN_TEXPRELOAD=1: preloaded)
		if (getenv("PSXRUN_TEXTURES") || getenv("PSXRUN_TEXDUMP")) gpuGlRun(p, glTexrep, texrepCreate(getenv("PSXRUN_TEXTURES"), getenv("PSXRUN_TEXDUMP"), getenv("PSXRUN_TEXPRELOAD") != NULL));
		// PSX_GLOPTS=n: the renderer's GLR_* options
		if (getenv("PSX_GLOPTS")) gpuGlRun(p, glOptions, (void*) (intptr_t) atoi(getenv("PSX_GLOPTS")));
		char name[256];
		gpuGlRun(p, deviceName, name);
		fprintf(stderr, "GPU renderer on %s\n", name);
	}
	struct GpuTime gpuTime = { 0 };
	bool timing = p->gpuGl && getenv("PSXRUN_GPUTIME") && strcmp(getenv("PSXRUN_GPUTIME"), "0");
	if (timing) {
		gpuGlRun(p, gpuTimeOn, &gpuTime);
		if (!gpuTime.on) fprintf(stderr, "no GPU timers on this renderer\n");
	}
	double emulationCpu = threadCpu();
	// PSXRUN_PROF=n: profiles from frame n on (1: the whole run)
	int profFrom = getenv("PSXRUN_PROF") ? atoi(getenv("PSXRUN_PROF")) : 0;
	if (profFrom) jitCompiled = profCompiled;
	if (getenv("PSXRUN_PERFMAP")) {
		char name[64];
		snprintf(name, sizeof name, "/tmp/perf-%d.map", (int) getpid());
		perfMap = fopen(name, "w");
		if (perfMap) {
			setvbuf(perfMap, NULL, _IOLBF, 0);
			jitCompiled = perfCompiled;
		}
	}
	int traceAt = getenv("PSXRUN_TRACE_AT") ? atoi(getenv("PSXRUN_TRACE_AT")) : -1;
	// PSXRUN_SAVE=frame:file saves a state after that frame; PSXRUN_LOAD=file starts from one, at the
	// frame after it; PSXRUN_RELOAD=1 saves and loads one after every frame (=2: and saves it again, to
	// compare); PSXRUN_REWIND=frame goes back to PSXRUN_SAVE's state after that frame, once
	const char* saveAt = getenv("PSXRUN_SAVE");
	const char* reload = getenv("PSXRUN_RELOAD");
	size_t stateSize = psxStateSize(p);
	uint8_t* state = malloc(stateSize);
	uint8_t* saved = malloc(stateSize);
	int rewind = getenv("PSXRUN_REWIND") ? atoi(getenv("PSXRUN_REWIND")) : 0;
	uint8_t* again = NULL;
	int reloadChecked = 0, reloadDiffers = 0;
	// PSXRUN_FASTBOOT=1: no BIOS intro
	p->fastBoot = p->disc && getenv("PSXRUN_FASTBOOT") && strcmp(getenv("PSXRUN_FASTBOOT"), "0");
	// PSX_PGXP=memory|cpu[,cache][,perspective][,culling]: PGXP for the GL renderer; PSXRUN_WIDE=q16: the
	// widescreen hack's X scale (49152 for 16:9)
	psxPgxp(getenv("PSX_PGXP"));
	if (getenv("PSXRUN_WIDE")) GTE_SetWidescreen(atoi(getenv("PSXRUN_WIDE")));
	// PSXRUN_CLOCK=percent: the recompiled CPU's clock
	if (getenv("PSXRUN_CLOCK")) p->cpuClock = atoi(getenv("PSXRUN_CLOCK"));
	// PSXRUN_CDREAD=n, PSXRUN_CDSEEK=n: data reads/seeks n times faster (seek 0 or Instant: no seek delay)
	if (getenv("PSXRUN_CDREAD")) {
		p->cdReadSpeed = atoi(getenv("PSXRUN_CDREAD"));
		if (p->cdReadSpeed < 1) p->cdReadSpeed = 1;
	}
	if (getenv("PSXRUN_CDSEEK")) {
		const char* value = getenv("PSXRUN_CDSEEK");
		p->cdSeekSpeed = !strcmp(value, "Instant") ? 0 : atoi(value);
		if (p->cdSeekSpeed < 0) p->cdSeekSpeed = 1;
	}
	// PSXRUN_CHEAT=code;code...: GameShark codes on
	if (getenv("PSXRUN_CHEAT")) {
		char codes[4096];
		snprintf(codes, sizeof codes, "%s", getenv("PSXRUN_CHEAT"));
		unsigned n = 0;
		for (char* code = strtok(codes, ";"); code; code = strtok(NULL, ";"), n++) {
			if (!cheatSet(n, true, code)) fprintf(stderr, "can't read the cheat %s\n", code);
		}
	}
	// PSXRUN_AIM=x,y: where a gun points (-32767 to 32767 across the display; default its middle)
	int aimX = 0, aimY = 0;
	if (getenv("PSXRUN_AIM")) sscanf(getenv("PSXRUN_AIM"), "%d,%d", &aimX, &aimY);
	int first = 1;
	if (getenv("PSXRUN_LOAD")) {
		FILE* f = fopen(getenv("PSXRUN_LOAD"), "rb");
		if (!f || fread(state, 1, stateSize, f) != stateSize || !psxLoadState(p, state, stateSize)) {
			fprintf(stderr, "can't load the state %s\n", getenv("PSXRUN_LOAD"));
			return 1;
		}
		fclose(f);
		p->exe = NULL;
		first = (int) p->frames + 1;
	}
	// PSXRUN_FROM=n: the fps and CPU time count from frame n on (as lrshot's LR_FROM)
	int from = getenv("PSXRUN_FROM") ? atoi(getenv("PSXRUN_FROM")) : 0;
	// PSXRUN_PICTURE=1: the picture each frame, as a frontend takes it
	bool picture = getenv("PSXRUN_PICTURE") && strcmp(getenv("PSXRUN_PICTURE"), "0");
	bool picsum = picture && getenv("PSXRUN_PICSUM");
	uint64_t pictureSum = 0xCBF29CE484222325ull;
	// Optional frame timing and synchronous GPU readback for renderer benchmarks. Readback
	// includes completion of GPU work, rather than measuring only command submission throughput.
	const char* timingPath = getenv("PSXRUN_TIMINGS");
	FILE* timings = timingPath ? fopen(timingPath, "w") : NULL;
	if (timingPath && !timings) { perror(timingPath); return 1; }
	if (timings) fputs("frame,emulate_ms,render_ms,readback_ms,total_ms\n", timings);
	bool readback = getenv("PSXRUN_GLREADBACK") && strcmp(getenv("PSXRUN_GLREADBACK"), "0");
	bool finish = getenv("PSXRUN_GLFINISH") && strcmp(getenv("PSXRUN_GLFINISH"), "0");
	struct ReadPicture readPicture = { 0 };
	for (int i = first; i <= frames; i++) {
		struct timespec t0, t1, t2, t3;
		if (timings) clock_gettime(CLOCK_MONOTONIC, &t0);
		if (i == from) {
			if (getenv("PSXRUN_COUNT")) countStart();
			start = clock();
			clock_gettime(CLOCK_MONOTONIC, &wallStart);
			emulationCpu = threadCpu();
			if (gpuTime.on) gpuGlRun(p, gpuTimeOn, &gpuTime);
		}
		p->sio.pad[0].buttons = pressed(getenv("PSXRUN_PRESS"), i);
		if (p->sio.pad[0].gun) {
			uint16_t b = p->sio.pad[0].buttons;
			sioGunInput(p, &p->sio.pad[0], aimX, aimY, false, (b & 0x2000 ? 1 : 0) | (b & 8 ? 2 : 0) | (b & 0x4000 ? 4 : 0));
		}
		if (p->sio.pad[0].justifier) {
			uint16_t b = p->sio.pad[0].buttons;
			sioJustifierInput(p, &p->sio.pad[0], aimX, aimY, false, (b & 0x2000 ? 1 : 0) | (b & 0x4000 ? 2 : 0) | (b & 8 ? 4 : 0));
		}
		if (i == profFrom) profStart();
		if (i == traceAt) p->traceIo = getenv("PSXRUN_TRACE_N") ? atoi(getenv("PSXRUN_TRACE_N")) : 200;
		// PSXRUN_GLLOG=file: the GL primitives of the last frame; with PSXRUN_GLCHECK=n, of the first
		// frame after which GL's VRAM has more than n pixels unlike the software renderer's (then stops).
		const char* glLog = getenv("PSXRUN_GLLOG");
		bool glCheck = p->gpuGl && getenv("PSXRUN_GLCHECK");
		if (glLog && (i == frames || glCheck)) glrLogFile = fopen(glLog, "w");
		psxRunFrame(p);
		if (timings) clock_gettime(CLOCK_MONOTONIC, &t1);
		if (picture) {
			int w, h, pitch;
			const uint8_t* pic = gpuPicture(p, &w, &h, &pitch);
			// PSXRUN_PICSUM=1: a sum of every picture, for comparing builds
			if (picsum) {
				int bytes = p->picture565 ? 2 : 4;
				for (int y = 0; y < h; y++) {
					for (int x = 0; x < w * bytes; x++) pictureSum = (pictureSum ^ pic[y * pitch + x]) * 0x100000001B3ull;
				}
				pictureSum = (pictureSum ^ (uint64_t) (w << 16 | h)) * 0x100000001B3ull;
			}
		}
		struct Glr* glr = gpuGlFrame(p);
		if (finish && glr) gpuGlRun(p, finishGl, NULL);
		if (timings) clock_gettime(CLOCK_MONOTONIC, &t2);
		if (readback && glr) gpuGlRun(p, readGlPicture, &readPicture);
		if (timings) {
			clock_gettime(CLOCK_MONOTONIC, &t3);
			fprintf(timings, "%d,%.6f,%.6f,%.6f,%.6f\n", i, milliseconds(t0, t1), milliseconds(t1, t2),
				milliseconds(t2, t3), milliseconds(t0, t3));
		}
		if (glrLogFile) {
			fclose(glrLogFile);
			glrLogFile = NULL;
		}
		if (glCheck) {
			static uint16_t glVram[1024 * 512];
			gpuGlRun(p, readGlVram, glVram);
			const uint16_t* sw = gpuVram(p);
			int differ = 0;
			for (int k = 0; k < 1024 * 512; k++) differ += (glVram[k] & 0x7FFF) != (sw[k] & 0x7FFF);
			if (differ > atoi(getenv("PSXRUN_GLCHECK"))) {
				fprintf(stderr, "frame %d: %d pixels differ\n", i, differ);
				saveVram(sw, "glcheck-sw.ppm");
				saveVram(glVram, "glcheck-gl.ppm");
				break;
			}
		}
		int n = spuSamples(audio);
		if (wav) {
			fwrite(audio, 4, n, wav);
			wavBytes += n * 4;
		}
		if (shots && at) {
			char key[16];
			snprintf(key, sizeof key, ",%d,", i);
			char list[1024];
			snprintf(list, sizeof list, ",%s,", at);
			if (strstr(list, key)) {
				char path[512];
				snprintf(path, sizeof path, "%s-%05d.ppm", shots, i);
				if (!p->gpuOnly) savePpm(p, path);
				if (glr) {
					snprintf(path, sizeof path, "%s-gl-%05d.ppm", shots, i);
					gpuGlRun(p, saveGlPicture, path);
				}
			}
		}
		if (saveAt && atoi(saveAt) == i && strchr(saveAt, ':')) {
			FILE* f = fopen(strchr(saveAt, ':') + 1, "wb");
			if (!f || !psxSaveState(p, state, stateSize) || fwrite(state, 1, stateSize, f) != stateSize) {
				fprintf(stderr, "can't save the state\n");
				return 1;
			}
			fclose(f);
			memcpy(saved, state, stateSize);
		}
		if (i == rewind) {
			rewind = 0;
			if (!psxLoadState(p, saved, stateSize)) return 1;
			i = (int) p->frames;
			continue;
		}
		if (reload && strcmp(reload, "0") && (!psxSaveState(p, state, stateSize) || !psxLoadState(p, state, stateSize))) {
			fprintf(stderr, "frame %d: the state didn't load\n", i);
			return 1;
		}
		// PSXRUN_RELOAD=2: each state loaded is saved again, and must be the same
		if (reload && !strcmp(reload, "2")) {
			if (!again) again = malloc(stateSize);
			if (!psxSaveState(p, again, stateSize)) return 1;
			size_t at = 0;
			while (at < stateSize && again[at] == state[at]) at++;
			if (at < stateSize && !reloadDiffers++) fprintf(stderr, "frame %d: saved again, the state differs at byte %zu\n", i, at);
			reloadChecked++;
		}
		const char* ram = getenv("PSXRUN_RAM");
		int every = getenv("PSXRUN_RAM_EVERY") ? atoi(getenv("PSXRUN_RAM_EVERY")) : 0;
		if (ram && every && i % every == 0) {
			char path[512];
			snprintf(path, sizeof path, "%s-%05d.ram", ram, i);
			FILE* f = fopen(path, "wb");
			if (f) {
				fwrite(p->ram, 1, p->ramMask + 1, f);
				fclose(f);
			}
		}
	}
	if (timings) fclose(timings);
	free(readPicture.pixels);
	gpuSync(p);
	emulationCpu = threadCpu() - emulationCpu;
	if (gpuTime.on) gpuGlRun(p, gpuTimeRead, &gpuTime);
	double cpu = (double) (clock() - start) / CLOCKS_PER_SEC;
	struct timespec wallEnd;
	clock_gettime(CLOCK_MONOTONIC, &wallEnd);
	double secs = (double) (wallEnd.tv_sec - wallStart.tv_sec) + (wallEnd.tv_nsec - wallStart.tv_nsec) / 1e9;
	const char* vram = getenv("PSXRUN_VRAM");
	if (vram) saveVram(gpuVram(p), vram);
	if (p->gpuGl && getenv("PSXRUN_GLVRAM")) {
		static uint16_t glVram[1024 * 512];
		gpuGlRun(p, readGlVram, glVram);
		saveVram(glVram, getenv("PSXRUN_GLVRAM"));
	}
	if (wav) {
		uint32_t riff = wavBytes + 36;
		fseek(wav, 4, SEEK_SET);
		fwrite(&riff, 4, 1, wav);
		fseek(wav, 40, SEEK_SET);
		fwrite(&wavBytes, 4, 1, wav);
		fclose(wav);
	}
	if (p->gpuGl && getenv("PSXRUN_GLSTATS")) {
		uint64_t st[GLR_STATS];
		glrStats(gpuGlFrame(p), st);
		double f = st[GLR_FRAMES] ? (double) st[GLR_FRAMES] : 1;
		fprintf(stderr, "gl per frame: %.1f flushes, %.1f draws, %.0f vertices, %.1f sample copies, %.1f fills, %.1f copies, %.1f uploads\n",
		        st[GLR_FLUSHES] / f, st[GLR_DRAWS] / f, st[GLR_VERTICES] / f, st[GLR_SYNCS] / f, st[GLR_FILLS] / f, st[GLR_COPIES] / f, st[GLR_UPLOADS] / f);
	}
	if (getenv("PSXRUN_PROF")) profReport(p);
	if (getenv("PSXRUN_JITDUMP")) jitDump(p, getenv("PSXRUN_JITDUMP"));
	if (getenv("PSXRUN_JITSTATS")) {
		uint64_t s[6];
		jitStats(p, s);
		fprintf(stderr, "jit: %llu entries, %llu declined, %llu compiled, %llu stale, %llu uncached, %llu flushes\n",
			(unsigned long long) s[0], (unsigned long long) s[1], (unsigned long long) s[2], (unsigned long long) s[3], (unsigned long long) s[4], (unsigned long long) s[5]);
	}
	if (picsum) fprintf(stderr, "picsum %016llx\n", (unsigned long long) pictureSum);
	if (reloadChecked) fprintf(stderr, "reload: %d of %d states saved again differ\n", reloadDiffers, reloadChecked);
	countReport();
	if (p->libcryptMissing) fprintf(stderr, "LibCrypt disc without its .sbi: the game fails its copy check\n");
	fprintf(stderr, "%d frames in %.2f s (%.1f fps), %.2f s CPU, pc %08x\n", frames, secs, (from > first ? frames - from + 1 : frames) / secs, cpu, p->cpu.pc);
	if (p->gpuOnly || p->gpuOnlyGaveUp) {
		fprintf(stderr, "GPU only: VRAM read back from the GPU renderer %u times whole, %u rectangles%s\n", p->vramReadBacks, p->vramRectReads,
		        p->gpuOnlyGaveUp ? "; given up (Auto)" : "");
	}
	if (timing) {
		int const counted = from > first ? frames - from + 1 : frames;
		fprintf(stderr, "timing: emulation thread %.3f ms CPU a frame, other threads %.3f ms", emulationCpu * 1e3 / counted, (cpu - emulationCpu) * 1e3 / counted);
		if (gpuTime.frames) fprintf(stderr, ", GPU %.3f ms a frame (%llu frames)", gpuTime.nanoseconds / 1e6 / (double) gpuTime.frames, (unsigned long long) gpuTime.frames);
		if (gpuTime.frames && !strcmp(getenv("PSXRUN_GPUTIME"), "2")) {
			double const f = (double) gpuTime.frames * 1e6;
			fprintf(stderr, "; of it, draws %.3f ms, sample copies %.3f, fills, copies and uploads %.3f, the picture %.3f", gpuTime.parts[GLR_TIME_DRAWS] / f,
			        gpuTime.parts[GLR_TIME_SYNCS] / f, gpuTime.parts[GLR_TIME_WRITES] / f, gpuTime.parts[GLR_TIME_PICTURE] / f);
		}
		fprintf(stderr, "\n");
	}
	if (getenv("PSXRUN_STATE")) {
		fprintf(stderr, "sr %08x cause %08x epc %08x istat %03x imask %03x dicr %08x\n", p->cpu.sr, p->cpu.cause, p->cpu.epc, p->iStat, p->iMask, p->dma.dicr);
		fprintf(stderr, "gpu inCommand %d code %08x fifo %d drawTime %d dmaControl %u fifo0 %08x rw %u,%u %ux%u cur %u,%u\n", p->gpu.inCommand, p->gpu.inCommandCode, p->gpu.fifoCount, p->gpu.drawTime, p->gpu.dmaControl, p->gpu.fifo[p->gpu.fifoRead & 31], p->gpu.rwX, p->gpu.rwY, p->gpu.rwW, p->gpu.rwH, p->gpu.rwCurX, p->gpu.rwCurY);
		for (int c = 0; c < 7; c++) fprintf(stderr, "dma%d chcr %08x madr %06x bcr %08x doneAt %lld\n", c, p->dma.chcr[c], p->dma.madr[c], p->dma.bcr[c], (long long) p->dma.doneAt[c]);
		for (int i = 0; i < 16; i++) {
			cpuRun(p, p->cycles + 1);
			fprintf(stderr, "pc %08x ", p->cpu.pc);
		}
		fprintf(stderr, "\n");
	}
	if (shots && !at) {
		char path[512];
		snprintf(path, sizeof path, "%s-%05d.ppm", shots, frames);
		savePpm(p, path);
	}
	for (int i = 0; i < 2; i++) {
		if (!cardFiles[i] || !p->sio.card[i].dirty) continue;
		char path[512];
		snprintf(path, sizeof path, "%s.out", cardFiles[i]);
		FILE* f = fopen(path, "wb");
		if (f) {
			fwrite(p->sio.card[i].data, 1, sizeof p->sio.card[i].data, f);
			fclose(f);
		}
	}
	// Let go of the renderer's device, which reports its validation or GL errors
	gpuGlStop(p);
	gpuFree(p);
	spuFree(p);
	return 0;
}
