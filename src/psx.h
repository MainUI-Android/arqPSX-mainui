/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PSX_H
#define PSX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "gfx-host.h"

// Clocks: the CPU runs at 33.8688 MHz (44100 * 768); everything is timed in CPU cycles.
#define CPU_HZ 33868800
#define RAM_SIZE (2 * 1024 * 1024)
#define RAM_MAX (8 * 1024 * 1024)  // the 8 MB of a development console's RAM
#define CODE_SHIFT 8  // codePage's pieces of RAM are 256 bytes
#define BIOS_SIZE (512 * 1024)

enum {
	IRQ_VBLANK, IRQ_GPU, IRQ_CDROM, IRQ_DMA, IRQ_TIMER0, IRQ_TIMER1, IRQ_TIMER2, IRQ_SIO0, IRQ_SIO1, IRQ_SPU, IRQ_LIGHTPEN
};


struct Cpu {
	uint32_t r[35];  // r[32] = hi, r[33] = lo, r[34] = where "no load in flight" commits
	uint32_t pc, next;
	uint32_t ldReg, ldValue;  // the load in flight; ldReg 34 = none
	uint8_t absorb[35], absorbWhich, readFudge, ldAbsorb;  // load latency the next instructions hide (Mednafen's ReadAbsorb)
	int clockPart;  // the interpreter at another CPU clock: hundredths of an instruction's cycle not yet counted
	bool branched, inDelay;   // the instruction just run was a jump or branch / this one is in its delay slot
	uint32_t sr, cause, epc, badVaddr, tar;
	uint32_t cop0[32];
	uint32_t biu;
	int64_t muldivDone;
	int64_t gteDone;
	struct { uint32_t tag, data; } icache[1024];
	uint32_t icacheGen[256];  // changes of each 4-word line, for the recompiler's blocks
	uint32_t icacheChanges;
};

struct Dma {
	uint32_t madr[7], bcr[7], chcr[7];
	uint32_t dpcr, dicr;
	int64_t doneAt[7];  // the cycle a running block or list transfer finishes (0: none)
	uint32_t remaining[7], cursor[7];  // MDEC transfers waiting on the MDEC
	bool listActive, listEnd;  // a GPU list being fed as the GPU takes it
	uint32_t listNext;  // its next node
	int64_t listAt;  // when it goes on
};

struct Timer {
	uint32_t counter, mode, target;
	bool irqDone;
	int counting;  // 1 counting, 0 paused, -1 waiting for the first vblank (sync mode 3)
	uint32_t div8;
};

struct GpuVertex {
	int32_t x, y;
	uint32_t u, v, r, g, b;
	float px, py, pw;  // PGXP's precise position and w, when precise (and validW)
	bool precise, validW;
};

struct Gpu {
	uint16_t* vram;  // vramStore, or the drawing thread's VRAM it shares with its partner
	uint16_t vramStore[512 * 1024];
	uint16_t clut[256];
	uint32_t clutTag, clutCount;
	struct { uint32_t xAnd, xAdd, yAnd, yAdd; } window;
	struct { uint16_t data[4]; uint32_t tag; } texCache[256];
	uint32_t dmaControl;
	int32_t clipX0, clipY0, clipX1, clipY1, offX, offY;
	uint16_t maskSet, maskEval;
	bool dither, drawDisplayed, texDisable, texDisableAllowChange;
	uint32_t tww, twh, twx, twy;
	uint32_t texPageX, texPageY, spriteFlip, abr, texMode;
	uint32_t fifo[32];
	int fifoRead, fifoCount;
	uint32_t readBuffer, readBufferEx;
	bool irq;
	int inCommand;  // 0 none, 1 VRAM write, 2 VRAM read, 4 quad's second triangle, 8 polyline
	uint32_t inCommandCode;
	struct GpuVertex quad[3];
	uint32_t quadClut;  // the quad's CLUT field, for its second triangle
	struct GpuVertex lineLast;
	uint32_t rwX, rwY, rwW, rwH, rwCurX, rwCurY;
	uint32_t displayX, displayY, hStart, hEnd, vStart, vEnd, displayMode;
	bool displayOff, phaseChange, inVblank, field, fieldReadout, skip;
	uint32_t curYOffset, curLineY;
	uint64_t clockCounter;
	uint32_t clockRatio;
	// gpuRun's last wake for the line edge, while the counters stay as it left them, and a line's cycles
	int64_t edgeAt, edgeClock, lineCycles;
	int64_t nextAt;  // the cycle gpuRun last asked for, while that holds until the next line edge (else 0)
	uint32_t edgeLine, edgeRatio, lineCyclesMode;
	uint32_t linesPerField, scanline, dotCounter, lineCounter, linePhase;
	int32_t drawTime;
	int64_t last;
	bool frameDone;
	bool drawPixels;  // false while another thread draws: this GPU only takes drawing's time
	bool roughTime;   // Fast and Balanced modes: drawing's time from each primitive's size, without the texture cache
	int8_t drawParity;  // a Fast mode drawing thread's lines (0 even, 1 odd), or -1 for all
	struct Glr* glr;  // the GL renderer this GPU's drawing goes to, instead of its VRAM
	uint8_t ditherLut[4][4][512];
	// Options, not the GPU's state: full-height 480i presentation (Exact preserves
	// field rendering), PAL games' display modes made NTSC ones
	bool progressive, forceNtsc;
	// Upscaled (the software renderer's internal resolution): the drawing thread's VRAM hiresScale
	// times the size, each drawing run into it first (hiresPass) from the same state, for the picture;
	// its textures are the native VRAM's
	uint16_t* hires;
	int hiresScale, hiresPart, hiresParts;  // (this drawing thread's share of its rows: by VRAM row)
	bool hiresPass;
	// PGXP: the RAM address each FIFO word came from (~0: none), and the precise vertices of the
	// polygon command being run, for the GL renderer
	uint32_t fifoAddr[32];
	struct PgxpVertex { float x, y, w; bool precise, validW; } pgxp[3];
	int pgxpCount;
	// The picture, as Mednafen makes it: 768 wide, up to 576 lines, with the line widths
	uint32_t frame[576 * 768];
	uint32_t lineWidth[576];
	int frameX, frameY, frameW, frameH;
};

struct Pad {
	uint16_t buttons;     // pressed bits in the pad's order (bit 0 Select ... bit 15 Square)
	bool dualShock;       // a DualShock (SCPH-1200) rather than the digital pad
	bool dualAnalog;      // a Dual Analog (SCPH-1180): the sticks always read, no configuration commands
	uint8_t axes[2][2];   // the DualShock's sticks, right then left, x then y (0-255, 128 centred)
	bool analogButton;    // its Analog button held
	// The DualShock's own state (Mednafen's dualshock.cpp): analog mode and its lock, the
	// configuration mode, Dual Analog style rumble until configured, the rumble mapping and motors
	bool analogMode, analogLocked, config, daRumble, analogButtonWas;
	uint8_t rumbleMap[6], rumble[2];
	int phase, txPos, txCount;
	uint8_t command, tx[8];
	bool dtr;
	// Or a mouse (Mednafen's mouse.cpp): motion gathered since it was last read, buttons (bit 0 right,
	// bit 1 left) held or pressed since; or a NeGcon (negcon.cpp): its twist and analog I, II and L
	bool mouse, negcon, gun, justifier;
	int32_t mouseX, mouseY;
	uint8_t mouseButtons, mouseHeld, mouseIdle;
	uint8_t twist, analog[3];
	// Or a GunCon (Mednafen's guncon.cpp): where its sensor sees the beam (8 MHz clocks from the line's
	// start, lines from vsync; 1, 10 off the screen), the trigger held or pulled since it was last read,
	// buttons A and B, and its off-screen shot's frames
	uint16_t gunX, gunY;
	bool trigger, triggerHeld, gunReload;
	uint8_t gunButtons, shotFrames;
	// A Justifier (Mednafen's justifier.cpp) shares those; the game turns its sensor on for each read,
	// and the light pen IRQ comes when the beam passes the line and dot it's aimed at
	bool hitDetect, aimed;
	int16_t aimLine;
	int32_t aimClocks;  // GPU clocks into the line
	// Or a Jogcon (a DualShock that reports ID E3): the jog wheel's position, the motor command the
	// game sends with each poll (mode bits 4-5, strength bits 0-3, requests 6-7), and its state
	// (the requests acknowledged, bits 6-7; turned left or right since the last poll, bits 0-1)
	bool jogcon;
	int16_t jogPos, jogWas;
	uint8_t jogCommand, jogState;
};

struct Memcard {
	uint8_t data[128 * 1024];
	bool present, fresh, dirty, dtr;
	int phase, txCount;
	uint8_t command, tx, xor, writeXor, rw[128];
	uint32_t address;
};

// A multitap in a port (Mednafen's multitap.cpp): sub-port A is the port's own pad and card, B-D its
// pads here. Its full read mode gives all four pads' replies in one transfer.
struct Tap {
	bool on, dtr, mcMode, full, fullSetting, prevFull, commandError;
	int selected, byteCounter;
	uint8_t command, fmDp, sb[4][8], buffer[4][8];
	struct Pad pad[3];
};

struct Sio {
	uint32_t mode, control, baud;
	uint8_t txBuffer, rxBuffer;
	bool txPending, txBusy, rxAvail, irq;
	int64_t doneAt, dsrAt, dsrUntil;
	struct Pad pad[2];
	struct Memcard card[2];
	struct Tap tap[2];
	uint16_t sio1[3];  // mode, control, baud
};

struct Disc;
struct GpuThread;
struct GpuGl;

// How closely the emulation follows the hardware: Fast (the default) as PCSX-ReARMed does, Balanced as
// SwanStation does, Exact as Mednafen does.
enum { MODE_FAST, MODE_BALANCED, MODE_EXACT };


struct Psx {
	struct Cpu cpu;
	int64_t cycles;     // CPU cycles since power-on
	uint32_t dmaSteal;  // cycles each CPU data read loses while a GPU block transfer runs (Mednafen's)
	int64_t nextEvent;  // the earliest cycle anything besides the CPU has to run at
	uint32_t eventCount;  // psxEvents' runs (the recompiler's idle loops see one go by)
	// The Fast mode's polling loops: the last 4 reads of GPUSTAT (0) and timer 1 (1), each's instruction,
	// time and registers
	struct Poll {
		uint32_t pc, events, regs[34];
		uint64_t hash;
		int64_t at;
	} poll[2][4];
	uint8_t pollNext[2];
	uint32_t ioReads;  // device register reads (the Fast mode's waiting loops see one go by)
	bool dmaWriting;  // RAM's being written by DMA (or a state, or a cheat), not the CPU
	// The frontend runs frames again from states (run-ahead, rewind, netplay's rollbacks), so a run from a
	// state must go the same each time: the Fast mode's loop records are kept by address, not by block, and
	// forgotten at saves too; keepCached, which hangs on when blocks were compiled, is off
	bool replayed;
	uint32_t skipPc;  // the instruction the last skip was at, and the cycle it went to
	int64_t skipAt;
	// (RAM, the BIOS and the scratchpad each start a page: the recompiler maps them, see psxCreate)
	uint8_t ram[RAM_MAX] __attribute__((aligned(4096)));
	uint32_t ramMask;  // RAM_SIZE - 1 (mirrored every 2 MB), or a development console's 8 MB less one
	uint8_t bios[BIOS_SIZE] __attribute__((aligned(4096)));
	uint8_t scratch[1024] __attribute__((aligned(4096)));
	uint8_t scratchPage[3072];  // the rest of the scratchpad's page
	int memFd;  // the file the state is in (shared memory the recompiler maps its parts of), or -1
	uint32_t memControl[9], ramSize, cacheControl;
	uint16_t iStat, iMask;
	struct Dma dma;
	struct Timer timer[3];
	int64_t timersAt;  // the cycle the timers have counted to
	int64_t timersDue;  // nothing the timers do is due before this cycle
	int64_t timersEvent;  // and their next IRQ's cycle
	bool timersQuiet;  // no timer IRQ is coming: timersEvent is only the latest wake
	bool vblank, hretrace;
	struct Gpu gpu;
	struct GpuThread* gpuThread;  // draws for the GPU, unless PSX_GPU_THREAD=0
	int gpuWorkers;  // the Fast and Balanced modes' drawing threads, 1 or 2 (PSX_GPU_WORKERS)
	int softScale;   // the software renderer's internal resolution (1-4), set before the GPU resets
	bool pictureLate;  // upscaled, the software renderer's picture shown a frame late, drawn alongside the next
	bool pictureLateAll;  // and not upscaled too
	struct GpuGl* gpuGl;  // the GL renderer's side, drawing the picture as well
	bool softPicture;  // the software renderer's picture made too, with the GL renderer on
	// GPU only (gpuSetGpuOnly): with the GPU renderer on and a drawing thread, the software renderer
	// doesn't draw. Its VRAM, which is the emulation's, falls behind (vramStale) until something reads it,
	// such as gpuVram for a save state. That reads the GPU renderer's VRAM back at 1x (counted in
	// vramReadBacks). A CPU read (a transfer from VRAM) reads back only its rectangle (counted in
	// vramRectReads), once for all the draws left out so far (vramLeftOut). In auto mode (gpuOnlyAuto) it
	// gives up for good (gpuOnlyGaveUp) and the software renderer draws again if reading VRAM back took
	// more than 1 ms a frame over 120 frames (readNs). That happens when a game reads VRAM often, or when
	// rewind, run-ahead or netplay save states. Each read waits for the GPU, and reading all of VRAM is
	// much slower than reading a rectangle.
	bool gpuOnly, vramStale, gpuOnlyAuto, gpuOnlyGaveUp;
	unsigned vramReadBacks, vramRectReads, vramLeftOut, rectRead[5], windowFrames;
	int64_t readNs;
	bool pictureOff;  // a frame the frontend won't show: no picture made
	// Frame skip, Fast and Balanced: after each buffer the game draws, frameSkip more not drawn (-1:
	// one when skipAdvice says so). Only drawings outside the buffer shown are left out, so a skipped
	// buffer is never shown (shownDrawn false while it is)
	int frameSkip, skipRun;
	bool skipAdvice, skipActive, skipPrimitive, skippedAny, shownDrawn;
	uint32_t skipDecided;
	bool picture565;   // the picture's pixels are RGB565 (rows of FB_WIDTH of them), not XRGB8888
	int mode;  // MODE_*, from PSX_MODE (fast, balanced or exact) or the frontend
	int cpuClock;  // the CPU's clock, percent of the hardware's
	int cdReadSpeed, cdSeekSpeed;  // data reads/seeks this many times faster (1: hardware; seek 0: Instant)
	bool cdMute;  // the CD's own audio (CD-DA and XA) silent
	uint8_t codePage[RAM_MAX >> CODE_SHIFT];  // 64-byte pieces of RAM the Fast mode's recompiled code came from
	struct Sio sio;
	struct Disc* disc;
	uint32_t frames;
	int64_t frameStart;  // the cycle the current frame began
	int traceIo;  // I/O accesses still to print
	bool logCd, logDma, logGpu;  // PSX_CDLOG, PSX_DMALOG, PSX_GPULOG
	uint32_t* pcRing;  // debugging: the last 256 PCs, when set
	uint32_t pcRingAt, pcStop;
	uint32_t watch;  // debugging: physical address whose writes are printed (0: none)
	void* jit;  // the recompiler, when there is one
	bool pal;
	char region;  // the disc's: 'A', 'E' or 'I'
	bool fastBoot;  // the next time the BIOS calls its shell, the shell returns at once (no intro)
	uint32_t exeEntry;
	uint8_t* exe;
	size_t exeSize;
	char tty[256];
	int ttyLength;
	bool ttyOut;  // PSX_TTY: the BIOS's console output goes to stderr
	uint32_t gp0Address;  // the RAM address of the GP0 words a DMA transfer is writing (~0: none)
	int cropLines[2], cropDots[2];  // the picture's lines cut at the top and bottom, and pixels at the left and right
	uint16_t libcryptSeen;  // LibCrypt's sectors whose subchannel Q the game has read
	bool libcryptMissing;  // a LibCrypt check ran on an image without its subchannel (no .sbi)
	// A Justifier's light pen: the line (-1: none) and GPU clocks into it the beam lights its sensor,
	// and the cycle that IRQ is due (0: none)
	int lightpenLine;
	int32_t lightpenClocks;
	int64_t lightpenAt;
};

// A save state being written (load false) or read: the parts each copy their state through stateBytes,
// in the same order both ways. With data NULL only pos counts, for the size.
struct SaveState {
	uint8_t* data;
	size_t pos;
	bool load;
	uint32_t version;  // the layout's: 0 the current one, else an older one being loaded
};

static inline void stateBytes(struct SaveState* s, void* v, size_t n) {
	if (s->data) {
		if (s->load) memcpy(v, s->data + s->pos, n);
		else memcpy(s->data + s->pos, v, n);
	}
	s->pos += n;
}
#define STATE(s, v) stateBytes(s, &(v), sizeof(v))

// A loaded state is checked. A state can come from a file or a netplay host, so once one is put back
// each part brings what it says into the range the console can give it: what picks from a table or
// a buffer, counts toward something or waits for a cycle, and every bool. The checks run once a load,
// never in the emulation's loop, and change nothing in a state the core saved itself.

// Bools a state set, each 0 or 1 again (read as bytes: a bool holding anything else can't be read)
_Static_assert(sizeof(bool) == 1, "a bool is a byte");
static inline void stateBools(bool* const* b, size_t n) {
	for (size_t i = 0; i < n; i++) {
		uint8_t v;
		memcpy(&v, b[i], 1);
		v = v != 0;
		memcpy(b[i], &v, 1);
	}
}
#define STATE_BOOLS(...) stateBools((bool* const[]) { __VA_ARGS__ }, sizeof((bool* const[]) { __VA_ARGS__ }) / sizeof(bool*))

static inline int64_t stateClamp(int64_t v, int64_t lo, int64_t hi) {
	return v < lo ? lo : v > hi ? hi : v;
}

// A cycle a state says something is due at, or last ran at (ahead 0): not before power-on (cycle 0)
// and no further ahead of the CPU's cycle now than it can be.
static inline void stateCycle(int64_t* at, int64_t now, int64_t ahead) {
	*at = stateClamp(*at, 0, now + ahead);
}

// psx.c
struct Psx* psxCreate(void);
void psxDestroy(struct Psx* p);
int psxMode(const char* name);
void psxPgxp(const char* modes);
bool psxLoadBios(struct Psx* p, const char* path);
// arqPSX's own BIOS (bios/), built in
void psxOpenBios(struct Psx* p);
void psxReset(struct Psx* p);
void psxRunFrame(struct Psx* p);
void psxEvents(struct Psx* p);
void psxSchedule(struct Psx* p, int64_t at);
void psxIrq(struct Psx* p, int irq);
bool psxLoadExe(struct Psx* p, const uint8_t* data, size_t size);
size_t psxStateSize(struct Psx* p);
size_t psxStateSizeAt(struct Psx* p, const void* data, size_t size);
bool psxSaveState(struct Psx* p, void* data, size_t size);
bool psxLoadState(struct Psx* p, const void* data, size_t size);

// cheat.c: GameShark codes, run at the start of each frame. cheatSet is false for a code it can't read.
void cheatReset(void);
bool cheatSet(unsigned index, bool enabled, const char* code);
void cheatApply(struct Psx* p);

// cpu.c
void cpuReset(struct Psx* p);
// After a state is loaded, into range (cpuLoaded, dmaLoaded, timersLoaded, sioLoaded; psx.c calls them)
void cpuLoaded(struct Psx* p);
void cpuRun(struct Psx* p, int64_t until);
void cpuStep(struct Psx* p);
uint32_t cpuFetch(struct Psx* p, uint32_t address);
bool cpuIrqPending(struct Psx* p);
void cpuExecute(struct Psx* p, uint32_t pc, uint32_t instr);
// Whether PGXP follows this instruction through the interpreter (its CPU mode, or a register move).
bool cpuPgxpTracked(uint32_t instr);
int cpuJitExecute(struct Psx* p, uint32_t pc, uint32_t instr, int delay);
int cpuJitLoad(struct Psx* p, uint32_t pc, uint32_t instr, int delay);
void cpuJitWaitMuldiv(struct Psx* p);
void cpuJitDivide(struct Psx* p, uint32_t s, uint32_t t, int sign);
bool jitCreate(struct Psx* p);
void jitFree(struct Psx* p);
void jitClaimFaults(struct Psx* p);
void jitFlush(struct Psx* p);
// What the Fast mode's loop skipping has seen and the lines keepCached left in the cache, forgotten (a
// state loaded, or saved while frames are run again from states; see jit.c)
void jitForgetLoops(struct Psx* p);
// The recompiler after the RAM's size changed
void jitRamSize(struct Psx* p);
// A development console's 8 MB of RAM, or the 2 MB (restart)
void psxRam8(struct Psx* p, bool on);
bool jitRun(struct Psx* p, int64_t until);
void jitInvalidate(struct Psx* p, uint32_t offset);
uint32_t jitDescribe(struct Psx* p, const void* address, uint32_t* instr, int* version);
// Called after each block is made, when set (psxrun's profiler): its guest pc and words, its code and
// each instruction's offset in it.
extern void (*jitCompiled)(uint32_t pc, int count, const uint32_t* words, const uint8_t* start, const uint8_t* end,
                           const uint16_t* at);
void jitStats(struct Psx* p, uint64_t* out);
void jitDump(struct Psx* p, const char* path);

// gte.c (Mednafen's)
void GTE_Init(void);
void GTE_Power(void);
int32_t GTE_Instruction(uint32_t instr);
typedef int32_t GteCommand(uint32_t instr);
GteCommand* GTE_CommandFunction(uint32_t instr);
void GTE_WriteCR(unsigned int which, uint32_t value);
uint32_t GTE_ReadCR(unsigned int which);
void GTE_WriteDR(unsigned int which, uint32_t value);
uint32_t GTE_ReadDR(unsigned int which);
enum { GTE_MOVE_32, GTE_MOVE_S16, GTE_MOVE_U16, GTE_MOVE_32_TWICE };
void* GTE_DataPlace(unsigned int which, bool write, int* how);
uint32_t* GTE_ControlPlace(unsigned int which, void** second);
void gteState(struct SaveState* s);
// The widescreen hack: the GTE's screen X scaled by aspect_q16 / 65536 (0: off).
void GTE_SetWidescreen(int32_t aspect_q16);

// bus.c
uint32_t busRead32(struct Psx* p, uint32_t address);
uint16_t busRead16(struct Psx* p, uint32_t address);
uint8_t busRead8(struct Psx* p, uint32_t address);
void busWrite32(struct Psx* p, uint32_t address, uint32_t value);
void busWrite16(struct Psx* p, uint32_t address, uint32_t value);
void busWrite8(struct Psx* p, uint32_t address, uint32_t value);

// dma.c
uint32_t dmaRead(struct Psx* p, uint32_t address);
void dmaWrite(struct Psx* p, uint32_t address, uint32_t value);
void dmaRun(struct Psx* p);
void dmaLoaded(struct Psx* p);

// timers.c
uint32_t timerRead(struct Psx* p, uint32_t address);
void timerWrite(struct Psx* p, uint32_t address, uint32_t value);
void timersRun(struct Psx* p);
void timersHblank(struct Psx* p);
void timersVblank(struct Psx* p, bool in);
void timersDots(struct Psx* p, uint32_t dots);
void timersHretrace(struct Psx* p, bool in);
void timersLoaded(struct Psx* p);

// gpu.c
void gpuReset(struct Psx* p);
void gpuSync(struct Psx* p);
void gpuFree(struct Psx* p);
const uint16_t* gpuVram(struct Psx* p);
void gpuSetGpuOnly(struct Psx* p, bool on);
// The GPU renderer (glr.h) draws the picture at scale on a gfx device made by its host (Arqulators'
// gfx-host.h, which hosts the renderers of every emulator). It runs on a thread of its own (threaded)
// or on the emulation's thread. The host's frame callback gets the renderer after each picture.
// gpuGlFrame makes the frame's picture. gpuGlRun runs fn with the renderer on the device's thread
// (glr.h's calls go through it), and gpuGlPost queues fn there without waiting for it.
struct Glr;
bool gpuGlStart(struct Psx* p, const struct GfxHost* host, int scale, bool threaded, char* error, size_t errorSize);
void gpuGlStop(struct Psx* p);
struct Glr* gpuGlFrame(struct Psx* p);
void gpuGlRun(struct Psx* p, void (*fn)(struct Glr*, void*), void* arg);
void gpuGlPost(struct Psx* p, void (*fn)(struct Glr*, void*), void* arg);
uint32_t gpuRead(struct Psx* p, uint32_t address);
void gpuWrite(struct Psx* p, uint32_t address, uint32_t value);
void gpuGp0(struct Psx* p, uint32_t word);
void gpuGp0Words(struct Psx* p, const uint32_t* w, uint32_t n);
void gpuRun(struct Psx* p);
void gpuPoll(struct Psx* p);
void gpuPollSkip(struct Psx* p, int which);
int gpuDisplay(struct Psx* p, uint32_t* out, int* width, int* height);
// The picture in place, until the next frame runs: pitch bytes a row, its pixels as picture565 says.
const void* gpuPicture(struct Psx* p, int* width, int* height, int* pitch);
// The picture's scale against the console's (the software renderer's internal resolution).
int gpuPictureScale(struct Psx* p);
bool gpuPictureChanged(struct Psx* p);
void gpuPictureForget(struct Psx* p);
int64_t gpuNextEvent(struct Psx* p);
// The part of gpuPicture's picture the game's display area covers.
void gpuDisplayArea(struct Psx* p, int* x, int* y, int* width, int* height);
void gpuState(struct Psx* p, struct SaveState* s);
uint32_t gpuDotClock(struct Psx* p);

// sio.c
uint32_t sioRead(struct Psx* p, uint32_t address, int size);
void sioWrite(struct Psx* p, uint32_t address, uint32_t value, int size);
void sioRun(struct Psx* p);
void sioLoaded(struct Psx* p);
void sioFormatCard(struct Memcard* c);
// The pads as at power-on (their kind and what's pressed kept).
void sioPowerPads(struct Psx* p);
// Player n's pad (0-7): port 1's, then its multitap's, then port 2's and its multitap's; NULL when
// it isn't plugged in.
struct Pad* sioPlayer(struct Psx* p, int n);
// After a frame's input: a DualShock's Analog button changes its mode.
void sioPadInput(struct Pad* d);
// A mouse's motion and buttons (bit 0 right, bit 1 left) this frame.
void sioMouseInput(struct Pad* d, int dx, int dy, uint8_t buttons);
// A GunCon aimed at x, y across the display (-32767 to 32767 edge to edge), or off it; buttons bit 0
// trigger, 1 A, 2 B, 3 an off-screen shot.
void sioGunInput(struct Psx* p, struct Pad* d, int x, int y, bool offscreen, uint8_t buttons);
// The same for a Justifier: buttons bit 0 trigger, 1 its other button, 2 Start, 3 an off-screen shot.
void sioJustifierInput(struct Psx* p, struct Pad* d, int x, int y, bool offscreen, uint8_t buttons);
// A DualShock's motors as the game drives them (0-255): the large one and the small one.
void sioPadRumble(const struct Pad* d, uint8_t* large, uint8_t* small);

// spu.c
void spuReset(struct Psx* p);
void spuFree(struct Psx* p);
uint16_t spuRead(struct Psx* p, uint32_t address);
void spuWrite(struct Psx* p, uint32_t address, uint16_t value);
void spuDmaWrite(struct Psx* p, uint32_t value);
uint32_t spuDmaRead(struct Psx* p);
void spuRun(struct Psx* p);
void SPU_Power(void);
int32_t SPU_UpdateFromCDC(int32_t clocks);
bool spuIrqArmed(void);
int spuSamples(int16_t* out);
void spuState(struct SaveState* s);
void spuSettle(bool load);
void gpuFrameStarts(struct Psx* p);

// cdrom.c
void cdromReset(struct Psx* p);
uint8_t cdromRead(struct Psx* p, uint32_t address);
void cdromWrite(struct Psx* p, uint32_t address, uint8_t value);
uint32_t cdromDmaRead(struct Psx* p);
bool cdromDmaCanRead(struct Psx* p);
void CDC_GetCDAudio(int32_t samples[2]);
void cdromRun(struct Psx* p);
void cdromPlayback(uint8_t* status,uint8_t* track,int* sector);
void cdromSetDisc(struct Psx* p, struct Disc* disc, bool trayOpen);
void cdromState(struct SaveState* s);
void cdromState2(struct SaveState* s);

// mdec.c
uint32_t mdecRead(struct Psx* p, uint32_t address);
void mdecWrite(struct Psx* p, uint32_t address, uint32_t value);
uint32_t mdecDmaRead(struct Psx* p, uint32_t* offset);
void mdecDmaWriteOnly(struct Psx* p, uint32_t value);
void mdecKick(struct Psx* p);
void mdecReset(struct Psx* p);
bool gpuDmaCanWrite(struct Psx* p);
bool mdecCanWrite(struct Psx* p);
bool mdecCanRead(struct Psx* p);
uint32_t mdecWriteRoom(struct Psx* p);
uint32_t mdecReadRoom(struct Psx* p);
void mdecDmaReadMany(struct Psx* p, uint32_t* words, uint32_t* offsets, uint32_t n);
void mdecClock(struct Psx* p, void (*step)(struct Psx*));
bool mdecBusy(struct Psx* p);
void mdecDmaWrite(struct Psx* p, uint32_t value);
void mdecState(struct Psx* p, struct SaveState* s);

#endif

// RAM at offset was written: recompiled code from it is out of date (the Fast mode).
static inline void psxCodeWrite(struct Psx* p, uint32_t offset) {
	if (p->codePage[(offset & p->ramMask) >> CODE_SHIFT]) jitInvalidate(p, offset);
}
