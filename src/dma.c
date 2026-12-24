/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psx.h"

// The seven DMA channels: 0 MDEC in, 1 MDEC out, 2 GPU, 3 CD-ROM, 4 SPU, 5 expansion, 6 ordering
// table clear. A transfer runs whole when it starts and holds the CPU for its words.

enum { MDEC_IN, MDEC_OUT, GPU, CDROM, SPU, PIO, OTC };

static void updateIrq(struct Psx* p) {
	struct Dma* d = &p->dma;
	bool before = d->dicr >> 31;
	// Any pending flag raises it while the master enable is on, whatever the channel enables say now
	// (Mednafen's dma.cpp; flags are only set for channels enabled when they finish).
	bool master = (d->dicr & 0x8000) || ((d->dicr & 0x800000) && (d->dicr >> 24 & 0x7F));
	d->dicr = (d->dicr & 0x7FFFFFFF) | (uint32_t) master << 31;
	if (master && !before) {
		psxIrq(p, IRQ_DMA);
	}
}

static uint32_t ramRead(struct Psx* p, uint32_t address) {
	uint32_t v;
	memcpy(&v, p->ram + (address & p->ramMask & ~3u), 4);
	return v;
}

static void ramWrite(struct Psx* p, uint32_t address, uint32_t v) {
	if (p->watch && (address & 0x1FFFFC) == p->watch) fprintf(stderr, "dma write %06x = %08x frame %u ch? chcr1 %08x madr1 %06x bcr1 %08x\n", address, v, p->frames, p->dma.chcr[1], p->dma.madr[1], p->dma.bcr[1]);
	memcpy(p->ram + (address & p->ramMask & ~3u), &v, 4);
	p->dmaWriting = true;
	psxCodeWrite(p, address & p->ramMask & ~3u);
	p->dmaWriting = false;
}

static uint32_t deviceRead(struct Psx* p, int channel) {
	switch (channel) {
	case MDEC_OUT: { uint32_t offset; return mdecDmaRead(p, &offset); }
	case GPU: return gpuRead(p, 0x1F801810);
	case CDROM: return cdromDmaRead(p);
	case SPU: return spuDmaRead(p);
	}
	return 0xFFFFFFFF;
}

static void deviceWrite(struct Psx* p, int channel, uint32_t v) {
	switch (channel) {
	case MDEC_IN: mdecDmaWrite(p, v); break;
	case GPU: gpuGp0(p, v); break;
	case SPU: spuDmaWrite(p, v); break;
	}
}

// Clock cost of a word on each channel and of each block or list node (Mednafen's dma.cpp).
static int wordCost(int channel, uint32_t chcr) {
	int extra = channel == CDROM ? 8 : channel == SPU ? 47 : 0;
	int chop = chcr & 0x100 ? 7 : 0;
	return 1 + (extra > chop ? extra : chop);
}

static void finish(struct Psx* p, int channel) {
	struct Dma* d = &p->dma;
	if (channel == GPU) p->dmaSteal = 0;
	d->chcr[channel] &= ~0x11000000u;
	if (d->dicr & 1u << (16 + channel)) {
		d->dicr |= 1u << (24 + channel);
	}
	if (p->logDma) fprintf(stderr, "dma%d done dicr=%08x at %lld frame %u\n", channel, d->dicr, (long long) (p->cycles - p->frameStart), p->frames);
	updateIrq(p);
}

static void mdecPump(struct Psx* p);

// A GPU list starts each node only when the GPU's FIFO is ready (Mednafen's ChCan), then moves the
// node's words, so a busy GPU holds the list back while the CPU runs. Each header costs 10 clocks
// (15 with data). The Fast mode runs the whole list at once, ahead of the drawing time it adds up,
// and ends it when the drawing before its last node would be done.
static void gpuListPump(struct Psx* p) {
	struct Dma* d = &p->dma;
	bool fast = p->mode == MODE_FAST;
	gpuRun(p);
	int64_t cost = 0, wait = 0, before = 0;
	while (cost < (fast ? 1 << 20 : 2048)) {
		if (d->listEnd) {
			int64_t done = cost + 1;
			if (fast && before > done) done = before;
			d->listActive = false;
			d->listAt = 0;
			d->doneAt[GPU] = p->cycles + done;
			psxSchedule(p, d->doneAt[GPU]);
			return;
		}
		if (!gpuDmaCanWrite(p)) {
			wait = p->gpu.drawTime < 0 ? (1 - (int64_t) p->gpu.drawTime) / 2 : p->mode == MODE_FAST ? 256 : 32;
			break;
		}
		uint32_t header = ramRead(p, d->listNext);
		uint32_t address = d->listNext + 4, n = header >> 24;
		d->listNext = header & 0xFFFFFF;
		d->listEnd = header & 0x800000;
		d->madr[GPU] = d->listNext;
		uint32_t words[255];
		for (uint32_t i = 0; i < n; i++) {
			words[i] = ramRead(p, address + i * 4);
		}
		before = (1 - (int64_t) p->gpu.drawTime) / 2;
		p->gp0Address = address;
		gpuGp0Words(p, words, n);
		p->gp0Address = ~0u;
		cost += (n ? 15 : 10) + n * wordCost(GPU, d->chcr[GPU]);
	}
	d->listAt = p->cycles + (cost > wait ? cost : wait);
	psxSchedule(p, d->listAt);
}

static void run(struct Psx* p, int channel) {
	struct Dma* d = &p->dma;
	uint32_t chcr = d->chcr[channel];
	uint32_t address = d->madr[channel] & 0xFFFFFC;
	int step = chcr & 2 ? -4 : 4;
	bool toDevice = chcr & 1;
	int sync = chcr >> 9 & 3;
	uint32_t words = 0;
	int64_t clocks = 0;
	if (channel == OTC) {
		uint32_t count = d->bcr[channel] & 0xFFFF;
		if (count == 0) count = 0x10000;
		for (uint32_t i = 0; i < count; i++) {
			ramWrite(p, address, i == count - 1 ? 0xFFFFFF : (address - 4) & p->ramMask & ~3u);
			address -= 4;
		}
		words = count;
	} else if (sync == 2) {
		// Linked list (GPU): each node is a header (next address, word count) and its words.
		// Linked list (GPU): fed node by node while the GPU's FIFO takes words (gpuListPump).
		d->listActive = true;
		d->listEnd = false;
		d->listNext = address;
		gpuListPump(p);
		return;
	} else if ((channel == MDEC_IN || channel == MDEC_OUT) && sync == 1) {
		uint32_t size = d->bcr[channel] & 0xFFFF, blocks = d->bcr[channel] >> 16;
		d->remaining[channel] = (size ? size : 0x10000) * (blocks ? blocks : 0x10000);
		d->cursor[channel] = address;
		d->bcr[channel] &= 0xFFFF;
		mdecClock(p, NULL);
		mdecPump(p);
		psxSchedule(p, p->cycles + 128);
		return;
	} else {
		uint32_t count;
		if (sync == 0) {
			count = d->bcr[channel] & 0xFFFF;
			if (count == 0) count = 0x10000;
		} else {
			uint32_t size = d->bcr[channel] & 0xFFFF, blocks = d->bcr[channel] >> 16;
			count = (size ? size : 0x10000) * (blocks ? blocks : 0x10000);
			d->bcr[channel] &= 0xFFFF;
		}
		uint32_t i = 0;
		// (to the GPU, runs of RAM at once, as a list's nodes go)
		while (toDevice && channel == GPU && step == 4 && i < count) {
			uint32_t at = address & p->ramMask & ~3u, n = (p->ramMask + 1 - at) / 4;
			if (n > count - i) n = count - i;
			p->gp0Address = address;
			gpuGp0Words(p, (const uint32_t*) (p->ram + at), n);
			p->gp0Address = ~0u;
			address += n * 4;
			i += n;
		}
		for (; i < count; i++) {
			if (toDevice) {
				if (channel == GPU) p->gp0Address = address;
				deviceWrite(p, channel, ramRead(p, address));
				p->gp0Address = ~0u;
			} else if (channel == MDEC_OUT) {
				uint32_t offset;
				uint32_t v = mdecDmaRead(p, &offset);
				ramWrite(p, address + (offset << 2), v);
			} else {
				ramWrite(p, address, deviceRead(p, channel));
			}
			address += step;
		}
		if (sync == 1) {
			d->madr[channel] = address & 0xFFFFFF;
			uint32_t blocks = count / ((d->bcr[channel] & 0xFFFF) ? (d->bcr[channel] & 0xFFFF) : 0x10000);
			clocks += blocks * 7;
		}
		words = count;
		clocks += (int64_t) count * wordCost(channel, chcr);
	}
	if (channel == OTC) {
		clocks = words;
	}
	if (sync == 0) {
		// Immediate transfers hold the CPU.
		p->cycles += clocks;
		finish(p, channel);
	} else {
		// Block and linked-list transfers run beside the CPU; the channel is busy until they're done.
		// In the Exact mode, while a GPU block transfer runs, each CPU data read waits a block's words
		// less one.
		d->doneAt[channel] = p->cycles + clocks;
		psxSchedule(p, d->doneAt[channel]);
		if (channel == GPU && sync == 1 && p->mode == MODE_EXACT) {
			uint32_t steal = d->bcr[GPU] & 0xFFFF;
			p->dmaSteal = steal > 201 ? 200 : steal ? steal - 1 : 0;
		}
	}
}

// The MDEC's channels move words only while the MDEC takes or gives them; a waiting channel stays busy
// and goes on when the other side makes room.
static void mdecPump(struct Psx* p) {
	struct Dma* d = &p->dma;
	bool progress = true, fast = p->mode == MODE_FAST;
	while (progress) {
		progress = false;
		for (int channel = MDEC_OUT; channel >= MDEC_IN; channel--) {
			uint32_t moved = 0;
			int step = d->chcr[channel] & 2 ? -4 : 4;
			// (the Fast mode moves the words the MDEC can take or give in one go, then runs it)
			if (fast && channel == MDEC_IN) {
				uint32_t n = mdecWriteRoom(p);
				if (n > d->remaining[channel]) n = d->remaining[channel];
				for (uint32_t i = 0; i < n; i++) {
					mdecDmaWriteOnly(p, ramRead(p, d->cursor[channel]));
					d->cursor[channel] += step;
				}
				d->remaining[channel] -= n;
				moved = n;
			} else if (fast) {
				uint32_t n = mdecReadRoom(p), words[32], offsets[32];
				if (n > d->remaining[channel]) n = d->remaining[channel];
				if (n > 32) n = 32;
				mdecDmaReadMany(p, words, offsets, n);
				for (uint32_t i = 0; i < n; i++) {
					ramWrite(p, d->cursor[channel] + (offsets[i] << 2), words[i]);
					d->cursor[channel] += step;
				}
				d->remaining[channel] -= n;
				moved = n;
			}
			while (!fast && d->remaining[channel]) {
				if (channel == MDEC_IN) {
					if (!mdecCanWrite(p)) break;
					mdecDmaWrite(p, ramRead(p, d->cursor[channel]));
				} else {
					if (!mdecCanRead(p)) break;
					uint32_t offset;
					uint32_t v = mdecDmaRead(p, &offset);
					ramWrite(p, d->cursor[channel] + (offset << 2), v);
				}
				d->cursor[channel] += step;
				d->remaining[channel]--;
				moved++;
			}
			if (fast && moved) mdecKick(p);
			if (moved) {
				progress = true;
				d->madr[channel] = d->cursor[channel] & 0xFFFFFF;
				if (!d->remaining[channel]) {
					d->doneAt[channel] = p->cycles + (int64_t) moved * wordCost(channel, d->chcr[channel]) + 7;
					psxSchedule(p, d->doneAt[channel]);
				}
			}
		}
	}
}

static void maybeStart(struct Psx* p, int channel);

void dmaRun(struct Psx* p) {
	mdecClock(p, p->dma.remaining[MDEC_IN] || p->dma.remaining[MDEC_OUT] ? mdecPump : NULL);
	if (p->dma.remaining[MDEC_IN] || p->dma.remaining[MDEC_OUT] || mdecBusy(p)) {
		// (the Fast mode runs the MDEC in longer steps)
		psxSchedule(p, p->cycles + (p->mode == MODE_FAST ? 1024 : 128));
	}
	struct Dma* d = &p->dma;
	if (d->listActive) {
		if (p->cycles >= d->listAt) {
			gpuListPump(p);
		} else {
			psxSchedule(p, d->listAt);
		}
	}
	for (int i = 0; i < 7; i++) {
		if (d->doneAt[i]) {
			if (p->cycles >= d->doneAt[i]) {
				d->doneAt[i] = 0;
				finish(p, i);
			} else {
				psxSchedule(p, d->doneAt[i]);
			}
		}
	}
}

// After a state is put back (the cycle count already checked): a transfer's end and a list's next
// node due within 2^40 cycles (every RAM address it reads or writes is masked as it goes).
__attribute__((cold)) void dmaLoaded(struct Psx* p) {
	struct Dma* d = &p->dma;
	for (int i = 0; i < 7; i++) stateCycle(&d->doneAt[i], p->cycles, (int64_t) 1 << 40);
	stateCycle(&d->listAt, p->cycles, (int64_t) 1 << 40);
	STATE_BOOLS(&d->listActive, &d->listEnd);
}

static void maybeStart(struct Psx* p, int channel) {
	struct Dma* d = &p->dma;
	uint32_t chcr = d->chcr[channel];
	if (!(d->dpcr & 8u << (channel * 4)) || !(chcr & 0x01000000) || d->remaining[channel]) {
		return;
	}
	if (d->doneAt[channel] || (channel == GPU && d->listActive)) {
		// A write while the transfer runs only updates the register; the transfer goes on.
		return;
	}
	// Sync mode 0 starts on the trigger, or for the GPU on its DMA request (ps1-tests dma/chopping)
	if ((chcr >> 9 & 3) == 0 && !(chcr & 0x10000000) && !(channel == GPU && p->gpu.dmaControl)) {
		return;
	}
	run(p, channel);
}

uint32_t dmaRead(struct Psx* p, uint32_t address) {
	struct Dma* d = &p->dma;
	int channel = address >> 4 & 7;
	if (channel == 7) {
		return address & 4 ? d->dicr : d->dpcr;
	}
	switch (address & 0xC) {
	case 0: return d->madr[channel];
	case 4: return d->bcr[channel];
	case 8: return d->chcr[channel];
	}
	return 0;
}

void dmaWrite(struct Psx* p, uint32_t address, uint32_t value) {
	struct Dma* d = &p->dma;
	int channel = address >> 4 & 7;
	if (channel == 7) {
		if (address & 4) {
			d->dicr = (d->dicr & 0xFF000000) & ~(value & 0x7F000000);
			d->dicr |= value & 0x00FF803F;
			updateIrq(p);
			if (p->logDma) fprintf(stderr, "dicr w %08x -> %08x pc %08x at %lld frame %u\n", value, d->dicr, p->cpu.pc, (long long) (p->cycles - p->frameStart), p->frames);
		} else {
			d->dpcr = value;
			for (int i = 0; i < 7; i++) maybeStart(p, i);
		}
		return;
	}
	if (channel == GPU && d->doneAt[GPU] > p->cycles && !d->listActive && (d->chcr[GPU] >> 9 & 3) == 1) {
		// The channel set up again while a block transfer runs: the CPU waits for it first
		p->cycles = d->doneAt[GPU];
		d->doneAt[GPU] = 0;
		finish(p, GPU);
	}
	switch (address & 0xC) {
	case 0: d->madr[channel] = value & 0xFFFFFF; break;
	case 4: d->bcr[channel] = value; break;
	case 8:
		if (p->logDma) fprintf(stderr, "dma%d chcr=%08x madr=%06x bcr=%08x at %lld doneAt %lld dpcr %08x\n", channel, value, d->madr[channel], d->bcr[channel], (long long) p->cycles, (long long) d->doneAt[channel], d->dpcr);
		if (channel == OTC) {
			value = (value & 0x51000000) | 2;
		}
		d->chcr[channel] = value & 0x71770703;
		if (!(value & 0x01000000)) {
			d->remaining[channel] = 0;
			d->doneAt[channel] = 0;
			if (channel == GPU) {
				d->listActive = false;
				p->dmaSteal = 0;
			}
		}
		maybeStart(p, channel);
		break;
	}
}
