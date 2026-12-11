/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// A loaded state is checked: a state saved here, with one field set past what the console can give
// it (as a state from a file or a netplay host can), loads with that field back in range, and the
// machine runs on from it without reading or writing outside its tables. Built with the sanitizers
// (-fsanitize=address,undefined) a run that does stops at the first such access. And a state saved,
// loaded and saved again is the same, byte for byte.
//
// Each case runs on its own: state-check-test <case>, the cases as in CMakeLists.txt. The machine runs
// in the Exact mode's interpreter, which the sanitizers see into, without the drawing or SPU threads.
//
// Build: cmake --build build --target state-check-test
// Run:   build/state-check-test cpu-load-register
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "disc.h"
#include "state-check.h"

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); exit(1); } } while (0)

const void* stateCheckField;
size_t stateCheckFound;

size_t stateCheckFind(struct Psx* p) {
	stateCheckFound = SIZE_MAX;
	if (stateCheckField) psxStateSize(p);
	return stateCheckFound;
}

static char folder[256];

// A disc of data sectors, each filled with its number
static struct Disc* makeDisc(void) {
	const char* tmp = getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
	snprintf(folder, sizeof folder, "%s/arq_psx-state-check-XXXXXX", tmp);
	CHECK(mkdtemp(folder), "make a folder for the disc");
	char bin[300], cue[300];
	snprintf(bin, sizeof bin, "%s/test.bin", folder);
	snprintf(cue, sizeof cue, "%s/test.cue", folder);
	FILE* f = fopen(bin, "wb");
	CHECK(f, "write the disc");
	static uint8_t sector[2048];
	for (unsigned i = 0; i < 600; i++) {
		memset(sector, (int) (i & 0xFF), sizeof sector);
		fwrite(sector, 1, sizeof sector, f);
	}
	fclose(f);
	f = fopen(cue, "w");
	CHECK(f, "write the cue sheet");
	fputs("FILE \"test.bin\" BINARY\n TRACK 01 MODE1/2048\n INDEX 01 00:00:00\n", f);
	fclose(f);
	struct Disc* disc = discOpen(cue);
	CHECK(disc, "open the disc");
	return disc;
}

static void removeDisc(struct Disc* disc) {
	char path[300];
	discClose(disc);
	snprintf(path, sizeof path, "%s/test.bin", folder);
	unlink(path);
	snprintf(path, sizeof path, "%s/test.cue", folder);
	unlink(path);
	rmdir(folder);
}

static struct Psx* machine(struct Disc* disc) {
	setenv("PSX_JIT", "0", 1);
	setenv("PSX_MODE", "exact", 1);
	setenv("PSX_GPU_THREAD", "0", 1);
	setenv("PSX_SPU_THREAD", "0", 1);
	struct Psx* p = psxCreate();
	CHECK(p, "create the machine");
	psxOpenBios(p);
	p->disc = disc;
	p->region = 'A';
	psxReset(p);
	return p;
}

static void destroy(struct Psx* p) {
	gpuFree(p);
	spuFree(p);
	jitFree(p);
	psxDestroy(p);
}

static uint8_t* save(struct Psx* p) {
	size_t n = psxStateSize(p);
	uint8_t* s = malloc(n);
	CHECK(s && psxSaveState(p, s, n), "save a state");
	return s;
}

// Loads the state with the n bytes at `at` set to v; returns the state saved again right after
static uint8_t* loadWith(struct Psx* p, uint8_t* s, size_t at, uint64_t v, size_t n) {
	size_t size = psxStateSize(p);
	CHECK(at != SIZE_MAX && at + n <= size, "the field is in the state");
	memcpy(s + at, &v, n);
	CHECK(psxLoadState(p, s, size), "load the state");
	return save(p);
}

static uint64_t field(const uint8_t* s, size_t at, size_t n) {
	uint64_t v = 0;
	memcpy(&v, s + at, n);
	return v;
}

// The CD-ROM alone, its controller as the BIOS drives it (as tests/cd-speed.c does)
static void step(struct Psx* p, int64_t clocks) {
	for (int64_t end = p->cycles + clocks; p->cycles < end;) {
		p->cycles += 128;
		cdromRun(p);
	}
}
static unsigned cdIrq(struct Psx* p) {
	cdromWrite(p, 0, 1);
	return cdromRead(p, 3) & 7;
}
static void acknowledge(struct Psx* p) {
	while (cdromRead(p, 0) & 0x20) (void) cdromRead(p, 1);
	cdromWrite(p, 0, 1);
	cdromWrite(p, 3, 0x1F);
}
static void waitIrq(struct Psx* p, unsigned wanted) {
	int64_t end = p->cycles + CPU_HZ * 3;
	while (!cdIrq(p) && p->cycles < end) step(p, 128);
	CHECK(cdIrq(p) == wanted, "the CD-ROM's IRQ %u (not %u)", wanted, cdIrq(p));
}
static void command(struct Psx* p, unsigned cmd, const uint8_t* args, unsigned count) {
	cdromWrite(p, 0, 0);
	for (unsigned i = 0; i < count; i++) cdromWrite(p, 2, args[i]);
	cdromWrite(p, 1, (uint8_t) cmd);
	waitIrq(p, 3);
}
static void spinUp(struct Psx* p) {
	step(p, CPU_HZ * 2);
	if (cdIrq(p)) acknowledge(p);
}

// The CPU's load in flight is to a register past the 35 (commitLoad writes its value there)
static void cpuLoadRegister(void) {
	struct Psx* p = machine(NULL);
	for (int i = 0; i < 30; i++) psxRunFrame(p);
	uint8_t* s = save(p);
	size_t at = 8 + offsetof(struct Cpu, ldReg);
	uint8_t* again = loadWith(p, s, at, 0x10000, 4);
	for (int i = 0; i < 5; i++) psxRunFrame(p);
	uint32_t reg = (uint32_t) field(again, at, 4);
	CHECK(reg < 32 || reg == 34, "the load's register %u, not one of the 32 or none", reg);
	free(s);
	free(again);
	destroy(p);
}

// The CD-ROM reading, the sector pipe's place past its two sectors (a sector is copied there)
static void cdromSectorPipe(void) {
	struct Disc* disc = makeDisc();
	struct Psx* p = machine(disc);
	spinUp(p);
	const uint8_t location[] = { 0, 2, 0x20 };
	command(p, 0x02, location, 3);
	acknowledge(p);
	command(p, 0x06, NULL, 0);
	acknowledge(p);
	waitIrq(p, 1);
	acknowledge(p);
	uint8_t* s = save(p);
	size_t at = stateCheckCdrom(p, "SectorPipe_Pos");
	uint8_t* again = loadWith(p, s, at, 200, 1);
	step(p, CPU_HZ / 75 * 4);
	CHECK(field(again, at, 1) < 2, "the sector pipe's place %u, not one of its 2", (unsigned) field(again, at, 1));
	free(s);
	free(again);
	destroy(p);
	removeDisc(disc);
}

// The CD-ROM between a command's two phases, the command one without a second (its handler is null)
static void cdromCommand(void) {
	struct Disc* disc = makeDisc();
	struct Psx* p = machine(disc);
	spinUp(p);
	command(p, 0x1A, NULL, 0);  // GetID, answered in two
	acknowledge(p);
	uint8_t* s = save(p);
	size_t at = stateCheckCdrom(p, "PendingCommand");
	uint8_t* again = loadWith(p, s, at, 0x1F, 1);
	step(p, CPU_HZ / 10);
	free(s);
	free(again);
	destroy(p);
	removeDisc(disc);
}

// The MDEC loading its quantization tables, its place in them past the tables (a byte is written there)
static void mdecQuantIndex(void) {
	struct Psx* p = machine(NULL);
	mdecWrite(p, 0x1F801824, 0x80000000);
	mdecWrite(p, 0x1F801820, 0x40000001);
	p->cycles += 1024;
	mdecClock(p, NULL);
	uint8_t* s = save(p);
	size_t at = stateCheckMdec(p, "QMIndex");
	uint8_t* again = loadWith(p, s, at, 0x10000, 4);
	mdecWrite(p, 0x1F801820, 0x01020304);
	CHECK(field(again, at, 4) < 128, "the tables' place %u, not one of their 128", (unsigned) field(again, at, 4));
	free(s);
	free(again);
	destroy(p);
}

// Voice 0 about to decode, the place it writes its next 4 samples past its 32 (they're written there)
static void spuDecodePosition(void) {
	struct Psx* p = machine(NULL);
	uint8_t* s = save(p);
	size_t at = stateCheckSpu(p, "Voices[0].DecodeWritePos");
	uint8_t* again = loadWith(p, s, at, 0x10000, 4);
	step(p, 768 * 8);
	CHECK(field(again, at, 4) < 32, "the decoder's place %u, not one of its 32", (unsigned) field(again, at, 4));
	free(s);
	free(again);
	destroy(p);
}

// The reverb's resampler, its place past its ring (each sample is written there)
static void spuReverbPosition(void) {
	struct Psx* p = machine(NULL);
	uint8_t* s = save(p);
	size_t at = stateCheckSpu(p, "RvbResPos");
	uint8_t* again = loadWith(p, s, at, 0x10000, 4);
	step(p, 768 * 8);
	CHECK(field(again, at, 4) < 64, "the resampler's place %u, not one of its 64", (unsigned) field(again, at, 4));
	free(s);
	free(again);
	destroy(p);
}

// The GPU with no lines in a field (the line count divides by it)
static void gpuLines(void) {
	struct Psx* p = machine(NULL);
	for (int i = 0; i < 2; i++) psxRunFrame(p);
	uint8_t* s = save(p);
	// (the GPU's registers come just before the SPU's voices)
	size_t gpu = stateCheckSpu(p, "Voices") - (offsetof(struct Gpu, ditherLut) - offsetof(struct Gpu, clut));
	size_t at = gpu + offsetof(struct Gpu, linesPerField) - offsetof(struct Gpu, clut);
	uint8_t* again = loadWith(p, s, at, 0, 4);
	for (int i = 0; i < 2; i++) psxRunFrame(p);
	uint32_t lines = (uint32_t) field(again, at, 4);
	CHECK(lines >= 262 && lines <= 314, "a field's %u lines", lines);
	free(s);
	free(again);
	destroy(p);
}

// States saved, loaded and saved again, while the BIOS reads the disc: the same bytes
static void roundTrip(void) {
	struct Disc* disc = makeDisc();
	struct Psx* p = machine(disc);
	size_t size = psxStateSize(p);
	for (int i = 1; i <= 300; i++) {
		psxRunFrame(p);
		if (i % 5) continue;
		uint8_t* s = save(p);
		CHECK(psxLoadState(p, s, size), "load the state of frame %d", i);
		uint8_t* again = save(p);
		size_t at = 0;
		while (at < size && s[at] == again[at]) at++;
		CHECK(at == size, "frame %d: saved again, the state differs at byte %zu", i, at);
		free(s);
		free(again);
	}
	destroy(p);
	removeDisc(disc);
}

int main(int argc, char** argv) {
	static const struct { const char* name; void (*run)(void); } cases[] = {
		{ "cpu-load-register", cpuLoadRegister }, { "cdrom-sector-pipe", cdromSectorPipe }, { "cdrom-command", cdromCommand },
		{ "mdec-quant-index", mdecQuantIndex }, { "spu-decode-position", spuDecodePosition },
		{ "spu-reverb-position", spuReverbPosition }, { "gpu-lines", gpuLines }, { "round-trip", roundTrip },
	};
	for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
		if (argc > 1 && !strcmp(argv[1], cases[i].name)) {
			cases[i].run();
			printf("%s: passed\n", cases[i].name);
			return 0;
		}
	}
	fprintf(stderr, "usage: state-check-test <case>, one of:");
	for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) fprintf(stderr, " %s", cases[i].name);
	fprintf(stderr, "\n");
	return 1;
}
