/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Exercise the built-in BIOS through its public MIPS call vectors, with generated
 * code and disposable cards. No commercial BIOS or game is needed.
 */
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include "psx.h"
#include "disc.h"
#include <unistd.h>

#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); exit(1); } checks++; } while (0)
static unsigned checks;
static const uint32_t entry = 0x80010000, mailbox = 0x001ef000, dataAt = 0x001d0000;
static uint32_t callReturn=0x80010000;
static bool cutFinalWrite;
static int badWriteSector=-1;
static int cutMetadataSector=-1;
static bool injectOtherDma, injectedOtherDma;

static int call(struct Psx* p, unsigned table, unsigned function, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
	uint32_t zero = 0;
	memcpy(p->ram + mailbox + 4, &zero, 4);
	p->cpu.pc = table;
	p->cpu.next = table + 4;
	p->cpu.r[9] = function;
	p->cpu.r[4] = a; p->cpu.r[5] = b; p->cpu.r[6] = c; p->cpu.r[7] = d;
	p->cpu.r[31] = callReturn;
	p->cpu.branched = p->cpu.inDelay = false;
	p->cpu.ldReg = 34;
	int64_t until = p->cycles + CPU_HZ * 5;
	while (p->cycles < until) {
		cpuRun(p, p->cycles + 128);
		if (cutFinalWrite && p->sio.card[0].command == 'W' && p->sio.card[0].address == 63 && p->sio.card[0].phase >= 2048 && p->sio.card[0].phase < 2176) {
			p->sio.card[0].present = false;
			cutFinalWrite = false;
		}
  struct Memcard* card=&p->sio.card[0];
  if (cutMetadataSector>=0 && card->command=='W' && card->address==(uint32_t)cutMetadataSector && card->phase>=2048 && card->phase<2176) { card->present=false; cutMetadataSector=-1; }
  if (badWriteSector>=0 && card->command=='W' && card->address==(uint32_t)badWriteSector && card->phase==2177) card->writeXor=card->xor^0xff;
		uint32_t marker;
		memcpy(&marker, p->ram + mailbox + 4, 4);
		if (marker == 0xaced0000 && (p->cpu.pc == entry + 16 || p->cpu.pc == entry + 20)) {
			int result;
			memcpy(&result, p->ram + mailbox, 4);
			return result;
		}
	}
	fprintf(stderr, "TIMEOUT: %02x:%02x pc=%08x sr=%08x\n", table, function, p->cpu.pc, p->cpu.sr);
	exit(1);
}

static struct Psx* createStack(uint32_t stack) {
	struct Psx* p = psxCreate();
	CHECK(p, "create emulator");
	psxOpenBios(p);
	sioFormatCard(&p->sio.card[0]);
	sioFormatCard(&p->sio.card[1]);
	psxReset(p);
	uint8_t exe[0x818] = "PS-X EXE";
	uint32_t address = entry, length = 24;
	memcpy(exe + 0x10, &address, 4); memcpy(exe + 0x18, &address, 4);
	memcpy(exe + 0x1c, &length, 4); memcpy(exe + 0x30, &stack, 4);
	uint32_t code[] = {
		0x3c08801f,  /* lui t0,0x801f */
		0xad02f000,  /* sw v0,-0x1000(t0) */
		0x3c0aaced,  /* lui t2,0xaced */
		0xad0af004,  /* sw t2,-0x0ffc(t0) */
		0x08004004,  /* j 0x80010010 */
		0,
	};
	memcpy(exe + 0x800, code, sizeof code);
	p->exe = exe; p->exeSize = sizeof exe;
	for (int i = 0; i < 120; i++) {
		psxRunFrame(p);
		if (!p->exe) break;
	}
	CHECK(!p->exe, "boot generated executable through open BIOS");
	/* Wait until the trampoline is outside an interrupt handler. */
	for (int i = 0; i < 100000 && p->cpu.pc != entry + 16 && p->cpu.pc != entry + 20; i++) cpuRun(p, p->cycles + 128);
	return p;
}

static struct Psx* create(void) {
	return createStack(0x801ff000);
}

static void destroy(struct Psx* p) {
	gpuFree(p);
	spuFree(p);
	jitFree(p);
	psxDestroy(p);
}

static uint32_t string(struct Psx* p, const char* s) {
	strcpy((char*) p->ram + dataAt, s);
	return 0x80000000 | dataAt;
}


static void idle(struct Psx* p, int frames) {
	for (int i = 0; i < frames; i++) {
  if (badWriteSector<0 && !injectOtherDma) psxRunFrame(p);
  else {
   int64_t end=p->cycles+CPU_HZ/60;
   while (p->cycles<end) {
    cpuRun(p,p->cycles+128);
    struct Memcard* card=&p->sio.card[0];
    if (card->command=='W' && card->address==(uint32_t)badWriteSector && card->phase==2177) card->writeXor=card->xor^0xff;
    if (injectOtherDma && !injectedOtherDma && (p->dma.dicr & (1u<<27))) { p->dma.dicr|=(1u<<26)|(1u<<18); p->iStat|=8; injectedOtherDma=true; }
   }
  }
 }
	int64_t until = p->cycles + CPU_HZ;
	while (p->cpu.pc != entry + 16 && p->cpu.pc != entry + 20 && p->cycles < until) cpuRun(p, p->cycles + 128);
	CHECK(p->cpu.pc == entry + 16 || p->cpu.pc == entry + 20, "return to generated idle loop after interrupts");
}

static uint32_t event(struct Psx* p, uint32_t cls, uint32_t spec) {
	uint32_t e = call(p, 0xb0, 8, cls, spec, 0x2000, 0);
	CHECK(e != UINT32_MAX, "open card event");
	CHECK(call(p, 0xb0, 0xc, e, 0, 0, 0), "enable card event");
	return e;
}

static void start(struct Psx* p) {
	call(p, 0xb0, 0x4a, 0, 0, 0, 0);
	call(p, 0xb0, 0x4b, 0, 0, 0, 0);
}

static int testEvent(struct Psx* p, uint32_t e) { return call(p, 0xb0, 0xb, e, 0, 0, 0); }

static void formatting(struct Psx* p) {
	for (int port = 0; port < 2; port++) {
		for (int fill = 0; fill <= 255; fill += 255) {
			memset(p->sio.card[port].data, fill, 131072);
			CHECK(call(p, 0xb0, 0x41, string(p, port ? "bu10:" : "bu00:"), 0, 0, 0) == 1, "format blank card returns success");
			uint8_t* bytes = p->sio.card[port].data;
			CHECK(bytes[0] == 'M' && bytes[1] == 'C' && bytes[127] == 14, "format writes MC header and checksum");
			CHECK(!memcmp(bytes, bytes + 63 * 128, 128), "format writes header copy to sector 63");
			for (int frame = 1; frame <= 35; frame++) {
				uint8_t* b = bytes + frame * 128;
				uint8_t sum = 0;
				for (int j = 0; j < 127; j++) sum ^= b[j];
				CHECK(sum == b[127], "format writes valid metadata checksums");
				if (frame <= 15) CHECK(b[0] == 0xa0 && b[8] == 255 && b[9] == 255, "format creates fifteen free blocks");
				else CHECK(b[0] == 255 && b[1] == 255 && b[2] == 255 && b[3] == 255, "format clears broken-sector mappings");
			}
			CHECK(bytes[8192] == fill && bytes[131071] == fill, "format leaves file data sectors untouched");
		}
	}
}

static void failure(struct Psx* p) {
	memset(p->sio.card[0].data, 0xa5, 131072);
	cutFinalWrite = true;
	CHECK(call(p, 0xb0, 0x41, string(p, "bu00:"), 0, 0, 0) == 0, "format fails when card is removed before final write");
	CHECK(!cutFinalWrite, "fault injection reached final format write");
 CHECK(p->sio.card[0].data[0]!='M' || p->sio.card[0].data[1]!='C',"interrupted format does not publish a valid filesystem signature");
 p->sio.card[0].present=true; p->sio.card[0].fresh=true;
 CHECK(call(p,0xb0,0x41,string(p,"bu00:"),0,0,0)==1,"interrupted format can be retried successfully");
	p->sio.card[1].present = false;
	CHECK(call(p, 0xb0, 0x41, string(p, "bu10:"), 0, 0, 0) == 0, "format fails on absent card");
}

static void transfers(struct Psx* p) {
	start(p);
	int fd = call(p, 0xb0, 0x32, string(p, "bu00:BASCUS-00000TEST"), (2 << 16) | 0x202, 0, 0);
	CHECK(fd >= 0, "create a two-block save file");
	uint32_t ptr = 0x80000000 | (dataAt + 128);
	for (int i = 0; i < 16384; i++) p->ram[dataAt + 128 + i] = (uint8_t) (i * 7 + i / 128);
	CHECK(call(p, 0xb0, 0x35, fd, ptr, 16384, 0) == 16384, "synchronous write crosses file block boundary");
	CHECK(call(p, 0xb0, 0x33, fd, 0, 0, 0) == 0, "seek to file start");
	memset(p->ram + dataAt + 128, 0, 16384);
	CHECK(call(p, 0xb0, 0x34, fd, ptr, 16384, 0) == 16384, "synchronous read crosses file block boundary");
	for (int i = 0; i < 16384; i++) CHECK(p->ram[dataAt + 128 + i] == (uint8_t) (i * 7 + i / 128), "save data round trips");
	call(p, 0xb0, 0x36, fd, 0, 0, 0);
	fd = call(p, 0xb0, 0x32, string(p, "bu00:BASCUS-00000TEST"), 0x8003, 0, 0);
	CHECK(fd >= 0, "reopen save asynchronously");
	uint32_t sw = event(p, 0xf4000001, 4), file = event(p, fd, 4);
	memset(p->ram + dataAt + 128, 0x7b, 256);
	CHECK(call(p, 0xb0, 0x35, fd, ptr, 256, 0) == 0, "asynchronous write returns zero when queued");
	CHECK(!testEvent(p, sw) && !testEvent(p, file), "asynchronous write does not complete before sector IRQs");
	CHECK(call(p, 0xb0, 0x36, fd, 0, 0, 0) == -1, "cannot recycle file handle during pending save");
	idle(p, 8);
	CHECK(testEvent(p, sw) == 1 && testEvent(p, file) == 1, "asynchronous write delivers software and file events");
	CHECK(call(p, 0xb0, 0x33, fd, 0, 0, 0) == 0, "seek async file to start");
	memset(p->ram + dataAt + 128, 0, 256);
	CHECK(call(p, 0xb0, 0x34, fd, ptr, 256, 0) == 0, "asynchronous read returns zero when queued");
	idle(p, 8);
	CHECK(testEvent(p, sw) == 1 && testEvent(p, file) == 1, "asynchronous read delivers both events");
	for (int i = 0; i < 256; i++) CHECK(p->ram[dataAt + 128 + i] == 0x7b, "asynchronous data round trips");
	CHECK(call(p, 0xb0, 0x34, fd, ptr, 0, 0) == 0, "zero-length asynchronous read succeeds");
	CHECK(testEvent(p, sw) == 1, "zero-length read delivers software completion");
	uint32_t error = event(p, 0xf4000001, 0x100);
	CHECK(call(p, 0xb0, 0x34, fd, ptr, 128, 0) == 0, "queue read before card removal");
	p->sio.card[0].present = false;
	idle(p, 4);
	CHECK(testEvent(p, error) == 1 && !testEvent(p, sw) && !testEvent(p, file), "card removal reports timeout without false success");
}

static void checksum(struct Psx* p) {
	/* Keep the MC signature while corrupting a directory checksum. */
	p->sio.card[0].data[128 + 127] ^= 1;
	CHECK(call(p, 0xb0, 0x32, string(p, "bu00:BASCUS-00000TEST"), 0x10200, 0, 0) == -1, "corrupt directory is rejected before allocation");
}

static void renameAcrossCards(struct Psx* p) {
	CHECK(call(p, 0xb0, 0x32, string(p, "bu00:BASCUS-00000TEST"), 0x10200, 0, 0) >= 0, "create file for rename test");
	uint32_t old = string(p, "bu00:BASCUS-00000TEST"), to = 0x80000000 | (dataAt + 128);
	strcpy((char*) p->ram + dataAt + 128, "bu10:BASCUS-00000OTHER");
	CHECK(call(p, 0xb0, 0x44, old, to, 0, 0) == 0, "rename cannot move a file across cards");
}


static void loading(struct Psx* p) {
	start(p);
	p->sio.card[0].fresh = p->sio.card[1].fresh = false;
	uint32_t sw = event(p, 0xf4000001, 4);
	CHECK(call(p, 0xa0, 0xac, 0, 0, 0, 0) == 1, "queue directory load on slot 1");
	CHECK(call(p, 0xa0, 0xab, 0, 0, 0, 0) == 0, "busy directory rejects overlapping info call");
	CHECK(call(p, 0xb0, 0x41, string(p, "bu00:"), 0, 0, 0) == 0, "busy directory rejects formatting");
	idle(p, 10);
	CHECK(call(p, 0xa0, 0xac, 0x10, 0, 0, 0) == 1, "queue independent directory load on slot 2");
	int completions = 0;
	for (int i = 0; i < 90; i++) { idle(p, 1); completions += testEvent(p, sw); }
	CHECK(completions == 2, "both staggered directory loads deliver completion");
	CHECK(call(p, 0xa0, 0xab, 0, 0, 0, 0) == 1, "slot 1 released after directory completion");
	idle(p, 4);
	CHECK(testEvent(p, sw), "info call still completes after directory load");
	CHECK(call(p, 0xb0, 0x4e, 0, 1024, 0x80000000 | dataAt, 0) == 0, "reject sector beyond 128 KB card");
}

static void allocation(struct Psx* p) {
	CHECK(call(p, 0xb0, 0x32, string(p, "bu00:TOOBIG"), 0x100200, 0, 0) == -1, "reject allocation larger than fifteen blocks");
	CHECK(call(p, 0xb0, 0x32, string(p, "bu00:SIGNED"), 0xffff0200, 0, 0) == -1, "reject signed high-word allocation without stack indexing");
	int fd = call(p, 0xb0, 0x32, string(p, "bu00:SMALL"), 0x10200, 0, 0);
	CHECK(fd >= 0, "valid creation still works after invalid allocation");
	call(p, 0xb0, 0x36, fd, 0, 0, 0);
	uint32_t out = 0x80000000 | (dataAt + 128);
	CHECK(call(p, 0xb0, 0x42, string(p, "bu00:*"), out, 0, 0) == (int) out, "find newly created file");
	uint32_t lba;
	memcpy(&lba, p->ram + dataAt + 128 + 32, 4);
	CHECK(lba == 64, "directory listing returns physical sector LBA");
}

static void damagedChain(struct Psx* p) {
	uint8_t* f = p->sio.card[0].data + 128;
	memset(f, 0, 128); f[0] = 0x51; f[5] = 0x20;
	strcpy((char*) f + 10, "LOOP");
	for (int i = 0; i < 127; i++) f[127] ^= f[i];
	CHECK(call(p, 0xb0, 0x45, string(p, "bu00:LOOP"), 0, 0, 0) == 0, "reject self-referencing erase chain without hanging");
	CHECK(f[0] == 0x51, "bad erase chain leaves allocation untouched");
}


static uint32_t word(struct Psx* p, unsigned at);
static void isoRecord(uint8_t* r, uint32_t lba, uint32_t size, int flags, const char* name) {
 int n=(int)strlen(name); memset(r,0,34+n); r[0]=(uint8_t)((33+n+1)&~1);
 memcpy(r+2,&lba,4); memcpy(r+10,&size,4); r[25]=(uint8_t)flags; r[28]=1; r[32]=(uint8_t)n; memcpy(r+33,name,n);
 if (!strcmp(name,".") || !strcmp(name,"..")) { r[0]=34; r[32]=1; r[33]=name[1] ? 1 : 0; }
}

static void cdReads(struct Psx* p) {
	char folder[] = "/tmp/arq_psx-bios-cd-XXXXXX";
	CHECK(mkdtemp(folder), "create generated disc folder");
	char bin[256], cue[256];
	snprintf(bin, sizeof bin, "%s/test.bin", folder);
	snprintf(cue, sizeof cue, "%s/test.cue", folder);
	FILE* f = fopen(bin, "wb"); CHECK(f, "create generated disc");
	uint8_t bytes[2048];
	for (uint32_t sector = 0; sector < 450; sector++) {
		memcpy(bytes, &sector, 4);
		for (unsigned i = 4; i < sizeof bytes; i++) bytes[i] = (uint8_t) (sector + i);
		if (sector==16) {
 memset(bytes,0,sizeof bytes); bytes[0]=1; memcpy(bytes+1,"CD001",5); bytes[6]=1;
 isoRecord(bytes+156,18,2048,2,".");
 }
 if (sector==18) {
 memset(bytes,0,sizeof bytes);
 isoRecord(bytes,18,2048,2,"."); isoRecord(bytes+34,18,2048,2,"..");
 isoRecord(bytes+68,40,4096,0,"TEST.BIN;1"); isoRecord(bytes+112,42,2048,0,"OTHER.BIN;1");
 }
 CHECK(fwrite(bytes, 1, sizeof bytes, f) == sizeof bytes, "write generated disc sector");
	}
	fclose(f); f = fopen(cue, "w"); CHECK(f, "create generated cue");
	fputs("FILE \"test.bin\" BINARY\n TRACK 01 MODE1/2048\n INDEX 01 00:00:00\n", f); fclose(f);
	struct Disc* disc = discOpen(cue); CHECK(disc, "open generated disc");
	p->disc = disc; p->cdReadSpeed = 16; p->cdSeekSpeed = 0;
	cdromSetDisc(p, disc, false); idle(p, 80);
 CHECK(call(p,0xa0,0x54,0,0,0,0)==1,"initialize BIOS CD driver on generated disc");
	CHECK(call(p, 0xa0, 0xa5, 8, 20, 0x80000000 | dataAt, 0) == 8, "open BIOS reads multiple sectors at 16x with Instant seeking");
	for (unsigned sector = 20; sector < 28; sector++) {
		uint8_t* got = p->ram + dataAt + (sector - 20) * 2048;
		uint32_t number; memcpy(&number, got, 4);
		CHECK(number == sector, "BIOS byte FIFO reads retain sector order under acceleration");
		for (unsigned i = 4; i < sizeof bytes; i++) CHECK(got[i] == (uint8_t) (sector + i), "BIOS accelerated read preserves every payload byte");
	}
	CHECK(call(p, 0xa0, 0xa5, 128, 20, 0x80100000, 0) == 128, "large accelerated BIOS read completes");
	for (unsigned sector = 20; sector < 148; sector++) {
		uint8_t* got = p->ram + 0x100000 + (sector - 20) * 2048;
		uint32_t number; memcpy(&number, got, 4);
		if (number != sector) fprintf(stderr, "sector %u returned %u\n", sector, number);
		CHECK(number == sector, "large accelerated read retains sector order");
		for (unsigned i = 4; i < sizeof bytes; i++) CHECK(got[i] == (uint8_t) (sector + i), "large accelerated read retains data");
	}
	const unsigned locations[] = { 17, 42, 15, 128, 20, 449 };
	for (unsigned at = 0; at < sizeof locations / sizeof *locations; at++) {
		unsigned target = locations[at];
		CHECK(call(p, 0xa0, 0xa5, 1, target, 0x80000000 | dataAt, 0) == 1, "repeated single-sector reads finish Pause before the next command");
		uint32_t number; memcpy(&number, p->ram + dataAt, 4);
		CHECK(number == target, "repeated seek/read/pause retains requested sector");
	}

 CHECK(call(p,0xa0,0xa4,string(p,"cdrom:\\TEST.BIN;1"),0,0,0)==40,"CdGetLbn resolves ISO extent");
 CHECK(call(p,0xa0,0xa4,string(p,"cdrom:\\MISSING.BIN;1"),0,0,0)==-1,"CdGetLbn missing file returns deterministic error");
 uint32_t out=0x80000000|(dataAt+128);
 CHECK(call(p,0xb0,0x42,string(p,"cdrom:*.BIN;1"),out,0,0)==(int)out,"list ISO files");
 int fd=call(p,0xb0,0x32,string(p,"cdrom:TEST.BIN;1"),1,0,0);
 CHECK(fd>=0,"open ISO file during listing");
 CHECK(call(p,0xb0,0x34,fd,0x80100000,1,0)==-1 && call(p,0xb0,0x54,0,0,0,0)==22,"CD file read enforces 2048-byte alignment");
 CHECK(call(p,0xb0,0x35,fd,0x80100000,2048,0)==0,"CD file writes return zero");
 CHECK(call(p,0xb0,0x34,fd,0x80100000,2048,0)==2048,"read file between directory entries");
 int nextResult=call(p,0xb0,0x43,out,0,0,0);
 CHECK(nextResult==(int)out && !strcmp((char*)p->ram+dataAt+128,"OTHER.BIN;1"),"directory iterator survives shared sector buffer use");
 call(p,0xb0,0x36,fd,0,0,0);
 uint32_t done=event(p,0xf0000003,0x20), dma=event(p,0xf0000003,0x10);
 uint32_t statusAt=0x80000000|(dataAt+256);
 memset(p->ram+dataAt+256,0xff,4);
 CHECK(call(p,0xa0,0x7c,statusAt,0,0,0)==1,"queue asynchronous GetStatus");
 idle(p,2); CHECK(testEvent(p,done),"async GetStatus completes through IRQ event");
 CHECK(p->ram[dataAt+256]!=255,"async GetStatus writes response byte");
 CHECK(call(p,0xa0,0xa6,0,0,0,0)==p->ram[dataAt+256],"blocking CdGetStatus returns byte without pointer argument");
 // 2048-byte ReadN and ReadS, plus both documented raw DMA sizes.
 const unsigned modes[]={0x80,0x180,0xa0,0x90};
 for (unsigned i=0;i<4;i++) {
  p->ram[dataAt+256]=0; p->ram[dataAt+257]=2; p->ram[dataAt+258]=0x20;
  CHECK(call(p,0xa0,0x78,statusAt,0,0,0)==1,"queue asynchronous seek");
  CHECK(call(p,0xa0,0x81,0x80,0,0,0)==0,"busy async engine rejects overlapping command");
  idle(p,6); CHECK(testEvent(p,done),"seek completion event");
  memset(p->ram+0x100000,0xcc,12000);
  int64_t before=p->cycles;
  CHECK(call(p,0xa0,0x7e,4,0x80100000,modes[i],0)==1,"queue asynchronous sector DMA");
  CHECK(p->cycles-before<CPU_HZ/100,"async read returns before disk transfer");
  idle(p,20); CHECK(testEvent(p,done),"asynchronous read completes");
  CHECK(testEvent(p,dma),"final DMA delivers transfer event");
  unsigned size=modes[i]&0x10 ? 2328 : modes[i]&0x20 ? 2340 : 2048;
  CHECK(p->ram[0x100000+4*size]==0xcc,"DMA respects documented sector size");
  if (size==2048) for (unsigned j=0;j<4;j++) CHECK(word(p,0x100000+j*size)==20+j,"asynchronous DMA payload stays in sector order");
 }


 const uint32_t dmaCallback[]={0x3c08bf80,0x8d0910f4,0,0x00094a00,0x00094a02,0x3c0a0400,0x012a4825,0xad0910f4,0x3c08801d,0x24090001,0xad090700,0x03e00008,0};
 memcpy(p->ram+0x11200,dmaCallback,sizeof dmaCallback); jitFlush(p);
 uint32_t other=call(p,0xb0,8,0xf0000004,0x1000,0x1000,0x80011200); CHECK(other!=UINT32_MAX,"open shared DMA callback"); call(p,0xb0,0xc,other,0,0,0);
 call(p,0xc0,0xd,3,1,0,0);
 p->ram[dataAt+256]=0; p->ram[dataAt+257]=2; p->ram[dataAt+258]=0x20;
 CHECK(call(p,0xa0,0x78,statusAt,0,0,0)==1,"seek before simultaneous DMA fixture"); idle(p,6); testEvent(p,done);
 CHECK(call(p,0xa0,0x7e,2,0x80100000,0x80,0)==1,"start simultaneous DMA fixture");
 injectOtherDma=true; injectedOtherDma=false; idle(p,20); injectOtherDma=false;
 CHECK(injectedOtherDma && word(p,dataAt+1792)==1,"other DMA callback runs when CD and GPU interrupts are pending together");
 CHECK(testEvent(p,dma) && testEvent(p,done),"CD transfer also completes with shared DMA interrupt");
 call(p,0xb0,9,other,0,0,0); call(p,0xc0,0xd,3,0,0,0);
 uint32_t errors=event(p,0xf0000003,0x8000);
 p->ram[dataAt+256]=0; p->ram[dataAt+257]=0x99; p->ram[dataAt+258]=0;
 CHECK(call(p,0xa0,0x78,statusAt,0,0,0)==1,"queue malformed-location error fixture");
 idle(p,60); CHECK(testEvent(p,errors),"invalid CD location delivers error event");
 call(p,0xa0,0x94,statusAt,statusAt+1,0,0);
 uint8_t savedError=p->ram[dataAt+257]; CHECK(savedError!=0,"CD INT5 error response is retained");
 CHECK(call(p,0xa0,0xa6,0,0,0,0)>=0,"status succeeds after failed asynchronous request");
 call(p,0xa0,0x94,statusAt,statusAt+1,0,0);
 CHECK(p->ram[dataAt+257]==savedError,"successful status does not erase last INT5 error");
 uint32_t oldMask=p->iMask; p->iMask=0;
 p->dma.dicr=0x84840000; p->iStat|=8;
 // Enable DMA only while calling its verifier without letting the CPU take IRQs.
 uint32_t oldSR=p->cpu.sr; p->cpu.sr&=~0x401; p->iMask=8;
 CHECK(call(p,0xa0,0x91,0,0,0,0)==0,"BIOS DMA verifier ignores another channel's pending interrupt");
 CHECK(p->dma.dicr & (1u<<26),"unrelated DMA pending flag remains set");
 p->iStat&=~8; p->iMask=oldMask; p->cpu.sr=oldSR;
 CHECK(call(p,0xa0,0x9e,0,0,0,0)==1 && call(p,0xa0,0x9e,0,1,0,0)==0,"CD IRQ auto-abort returns previous setting");
 CHECK(call(p,0xa0,0x9e,99,1,0,0)==0,"invalid auto-abort index cannot write BIOS memory");

 // A second generated ISO moves the root and file extents. Opening the lid
 // must invalidate old handles and cached directory locations.
 int oldFd=call(p,0xb0,0x32,string(p,"cdrom:TEST.BIN;1"),1,0,0); CHECK(oldFd>=0,"open first-disc handle for swap fixture");
 char bin2[256],cue2[256]; snprintf(bin2,sizeof bin2,"%s/second.bin",folder); snprintf(cue2,sizeof cue2,"%s/second.cue",folder);
 FILE* source=fopen(bin,"rb"); f=fopen(bin2,"wb"); CHECK(source && f,"create second generated ISO");
 for (unsigned sector=0;sector<450;sector++) {
  CHECK(fread(bytes,1,2048,source)==2048,"read first generated ISO sector");
  if (sector==16) isoRecord(bytes+156,19,2048,2,".");
  if (sector==19) { memset(bytes,0,2048); isoRecord(bytes,19,2048,2,"."); isoRecord(bytes+34,19,2048,2,".."); isoRecord(bytes+68,50,2048,0,"TEST.BIN;1"); }
  CHECK(fwrite(bytes,1,2048,f)==2048,"write second generated ISO sector");
 }
 fclose(source); fclose(f); f=fopen(cue2,"w"); CHECK(f,"create second cue");
 fputs("FILE \"second.bin\" BINARY\n TRACK 01 MODE1/2048\n INDEX 01 00:00:00\n",f); fclose(f);
 struct Disc* second=discOpen(cue2); CHECK(second,"open second generated ISO");
 cdromSetDisc(p,NULL,true); p->disc=NULL; idle(p,5);
 CHECK(call(p,0xa0,0xa6,0,0,0,0)>=0,"observe door-open status");
 cdromSetDisc(p,second,false); p->disc=second; idle(p,80);
 CHECK(call(p,0xb0,0x34,oldFd,0x80100000,2048,0)==-1,"old file handle rejects replacement disc");
 CHECK(call(p,0xb0,0x40,string(p,"cdrom:\\"),0,0,0)==1,"chdir reloads replacement disc directory");
 CHECK(call(p,0xa0,0xa4,string(p,"cdrom:TEST.BIN;1"),0,0,0)==50,"CdGetLbn resolves replacement extent");
 int newFd=call(p,0xb0,0x32,string(p,"cdrom:TEST.BIN;1"),1,0,0); CHECK(newFd>=0,"open replacement disc file");
 CHECK(call(p,0xb0,0x34,newFd,0x80100000,2048,0)==2048 && word(p,0x100000)==50,"replacement disc file reads correct payload");
 call(p,0xb0,0x36,oldFd,0,0,0); call(p,0xb0,0x36,newFd,0,0,0);
 cdromSetDisc(p,NULL,true); p->disc=NULL; discClose(second); unlink(bin2); unlink(cue2);
	cdromSetDisc(p, NULL, true); p->disc = NULL; discClose(disc);
	unlink(bin); unlink(cue); rmdir(folder);
}


static uint32_t word(struct Psx* p, unsigned at) { uint32_t v; memcpy(&v,p->ram+at,4); return v; }
static void fixCheck(uint8_t* b) { b[127]=0; for (int i=0;i<127;i++) b[127]^=b[i]; }

static void browserPress(struct Psx* p,uint16_t button) {
 p->sio.pad[0].buttons=button; for (int i=0;i<4;i++) psxRunFrame(p);
 p->sio.pad[0].buttons=0; for (int i=0;i<60;i++) psxRunFrame(p);
}
static void browserScreenshot(struct Psx* p,const char* name) {
 const char* directory=getenv("OPENBIOS_SCREENSHOTS"); if (!directory) return;
 char path[1024]; snprintf(path,sizeof path,"%s/%s.ppm",directory,name);
 static uint32_t pixels[576*768]; int w,h; gpuDisplay(p,pixels,&w,&h);
 FILE* shot=fopen(path,"wb"); CHECK(shot,"create requested browser screenshot");
 fprintf(shot,"P6\n%d %d\n255\n",w,h);
 for (int i=0;i<w*h;i++) { uint8_t rgb[]={pixels[i]>>16,pixels[i]>>8,pixels[i]}; fwrite(rgb,1,3,shot); }
 fclose(shot);
}
static void browserTest(struct Psx* p) {
 int fd=call(p,0xb0,0x32,string(p,"bu00:BROWSER"),0x10203,0,0);
 CHECK(fd>=0,"create browser fixture save");
 memset(p->ram+dataAt+128,0x9a,128);
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),128,0)==128,"write browser fixture data");
 call(p,0xb0,0x36,fd,0,0,0);
 psxReset(p); for (int i=0;i<650;i++) psxRunFrame(p);
 browserPress(p,0x4000); browserPress(p,0x4000); browserPress(p,0x4000);
 for (int i=0;i<100;i++) psxRunFrame(p);
 if (p->sio.card[1].data[128]!=0x51) {
  static uint32_t pixels[576*768]; int w,h; gpuDisplay(p,pixels,&w,&h); FILE* shot=fopen("/tmp/arq_psx-browser-failure.ppm","wb");
  if (shot) { fprintf(shot,"P6\n%d %d\n255\n",w,h); for (int i=0;i<w*h;i++) { uint8_t c[]={pixels[i]>>16,pixels[i]>>8,pixels[i]}; fwrite(c,1,3,shot); } fclose(shot); }
 }
 CHECK(p->sio.card[1].data[128]==0x51 && !strcmp((char*)p->sio.card[1].data+138,"BROWSER"),"browser copies selected save to other card");
 CHECK(p->sio.card[1].data[8192]==0x9a,"browser copy preserves save payload");
 browserPress(p,0x4000); browserPress(p,0x1000); browserPress(p,0x2000);
 CHECK(p->sio.card[0].data[128]==0x51,"browser cancel preserves save");
 browserPress(p,0x4000); browserPress(p,0x1000); browserPress(p,0x4000);
 CHECK(p->sio.card[0].data[128]==0xa1 && p->sio.card[1].data[128]==0x51,"browser delete affects only selected card after confirmation");
 browserPress(p,1); browserPress(p,0x4000);
 CHECK(p->sio.card[0].data[128]==0x51,"browser recovers selected deleted save");
 browserPress(p,8); browserPress(p,0x2000);
 CHECK(p->sio.card[0].data[128]==0x51,"browser cancelled format preserves saves");
 browserPress(p,8); browserPress(p,0x4000);
 CHECK(p->sio.card[0].data[128]==0xa0 && p->sio.card[0].data[0]=='M',"browser confirmed format writes valid card filesystem");
}


static void browserIcons(struct Psx* p) {
 int fd=call(p,0xb0,0x32,string(p,"bu00:ICON"),0x10203,0,0);
 CHECK(fd>=0,"create browser icon fixture");
 uint8_t* image=p->ram+dataAt+128; memset(image,0,512);
 image[0]='S'; image[1]='C'; image[2]=0x12; image[3]=1;
 memcpy(image+4,"Original test \x82\xa0",16);
 image[98]=0x1f; image[100]=0xe0; image[101]=3;
 memset(image+128,0x11,128); memset(image+256,0x22,128);
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),512,0)==512,"write original two-frame icon and title");
 call(p,0xb0,0x36,fd,0,0,0); psxReset(p);
 for (int i=0;i<650;i++) psxRunFrame(p);
 browserPress(p,0x4000);
 static uint32_t pixels[576*768]; bool red=false,green=false;
 for (int i=0;i<90;i++) {
  psxRunFrame(p); int w,h; gpuDisplay(p,pixels,&w,&h);
  CHECK(w>=256 && w<=768 && h>=200,"browser icon output uses a valid display mode");
  uint16_t colour=gpuVram(p)[(p->gpu.displayY+60)*1024+270]&0x7fff;
  red|=colour==0x001f; green|=colour==0x03e0;
 }
 CHECK(red && green,"browser renders and animates both original save icon frames");
 const uint16_t* vram=gpuVram(p); int letters=0;
 for (int y=150;y<165;y++) for (int x=124;x<140;x++) letters+=(vram[(p->gpu.displayY+y)*1024+x]&0x7fff)==0x7fff;
 CHECK(letters>0,"browser renders Shift-JIS save title using the bundled free font");
 browserScreenshot(p,"card-icons");
 // Exercise the third frame independently of two-frame timing.
 p->sio.card[0].data[8194]=0x13; p->sio.card[0].data[8192+102]=0; p->sio.card[0].data[8192+103]=0x7c;
 memset(p->sio.card[0].data+8192+384,0x33,128); p->pal=true; psxReset(p);
 for (int i=0;i<650;i++) psxRunFrame(p);
 browserPress(p,0x4000);
 bool blue=false; red=green=false;
 for (int i=0;i<90;i++) { psxRunFrame(p); uint16_t colour=gpuVram(p)[(p->gpu.displayY+60)*1024+270]&0x7fff; red|=colour==0x001f; green|=colour==0x03e0; blue|=colour==0x7c00; }
 CHECK(red && green && blue,"browser renders all three frames of a three-frame save icon");
 CHECK(p->sio.card[0].data[8192]=='S' && p->sio.card[0].data[8194]==0x13,"preview leaves the save payload unchanged");
 p->sio.card[0].data[8194]=0x11; p->pal=false; psxReset(p);
 for (int i=0;i<650;i++) psxRunFrame(p);
 browserPress(p,0x4000);
 bool staticRed=true;
 for (int i=0;i<60;i++) { psxRunFrame(p); staticRed&=(gpuVram(p)[(p->gpu.displayY+60)*1024+270]&0x7fff)==0x001f; }
 CHECK(staticRed,"single-frame save icons remain static");
}

static uint8_t controllerStatus(struct Psx* p) {
 (void)p; uint8_t status,track; int sector; cdromPlayback(&status,&track,&sector); return status;
}
static void browserAudio(struct Psx* p) {
 char folder[]="/tmp/arq_psx-audio-XXXXXX"; CHECK(mkdtemp(folder),"create generated audio folder");
 char bin[256],cue[256]; snprintf(bin,sizeof bin,"%s/audio.bin",folder); snprintf(cue,sizeof cue,"%s/audio.cue",folder);
 FILE* f=fopen(bin,"wb"); CHECK(f,"create procedural audio image");
 int16_t pcm[1176]; for (unsigned i=0;i<1176;i++) pcm[i]=(int16_t)((i%64)<32 ? 1000 : -1000);
 for (int i=0;i<1200;i++) CHECK(fwrite(pcm,1,sizeof pcm,f)==sizeof pcm,"write procedural audio sector");
 fclose(f); f=fopen(cue,"w"); CHECK(f,"create audio cue");
 fputs("FILE \"audio.bin\" BINARY\n TRACK 01 AUDIO\n INDEX 01 00:00:00\n TRACK 02 AUDIO\n INDEX 01 00:08:00\n",f); fclose(f);
 struct Disc* disc=discOpen(cue); CHECK(disc,"open generated audio disc"); p->disc=disc; cdromSetDisc(p,disc,false); psxReset(p);
 for (int i=0;i<1500;i++) psxRunFrame(p);

 browserPress(p,0x40); browserPress(p,0x40); browserPress(p,0x4000); browserPress(p,0x4000);
 uint8_t playStatus=controllerStatus(p);
 CHECK(playStatus&0x80,"browser Play starts CD-DA");
 browserScreenshot(p,"audio-player");
 browserPress(p,8); CHECK(!(controllerStatus(p)&0x80),"browser Pause stops CD-DA playback");
 browserPress(p,0x20); browserPress(p,0x20); browserPress(p,0x20); browserPress(p,0x4000);
 uint8_t status,track; int sector,before; cdromPlayback(&status,&track,&before);
 CHECK((status&0x80) && track==2,"browser clamps selection to the last actual audio track");
 for (int i=0;i<120;i++) psxRunFrame(p);
 cdromPlayback(&status,&track,&sector); CHECK(track==2 && sector>before,"browser status polling leaves audio playback advancing");
 browserPress(p,8); cdromPlayback(&status,&track,&before);
 for (int i=0;i<90;i++) psxRunFrame(p);
 cdromPlayback(&status,&track,&sector); CHECK(!(status&0x80) && abs(sector-before)<=9,"browser pause does not advance beyond the drive pause wobble during polling");
 browserPress(p,0x80); browserPress(p,0x4000);
 cdromPlayback(&status,&track,&sector); CHECK((status&0x80) && track==1,"one step left from the clamped final track selects the preceding track");
 browserPress(p,0x80); browserPress(p,0x80); browserPress(p,0x80); browserPress(p,0x4000);
 cdromPlayback(&status,&track,&sector); CHECK((status&0x80) && track==1,"browser clamps selection to the first actual audio track");
 browserPress(p,0x1000); CHECK(!(controllerStatus(p)&0x82),"browser Stop stops the audio drive motor");
 cdromSetDisc(p,NULL,true); p->disc=NULL;
 for (int i=0;i<120;i++) psxRunFrame(p);
 browserPress(p,0x4000); CHECK(!(controllerStatus(p)&0x80),"browser does not play stale tracks after audio disc removal");
 discClose(disc); unlink(bin); unlink(cue); rmdir(folder);
}

static void devices(struct Psx* p) {
 const uint32_t noOp[]={0x03e00008,0x00001021};
 const uint32_t action[]={0x8c880008,0x2409007f,0xa1090000,0x8c82000c,0x03e00008,0};
 const uint32_t abortAction[]={0x24040001,0x240900b2,0x08000028,0};
 memcpy(p->ram+0x11000,noOp,sizeof noOp); memcpy(p->ram+0x11020,action,sizeof action); memcpy(p->ram+0x11060,abortAction,sizeof abortAction);
 uint32_t dev[20]={0x80012100,1,1,0x80012100,0x80011000,0x80011000,0x80011020,0x80011000};
 memcpy(p->ram+0x12000,dev,sizeof dev); strcpy((char*)p->ram+0x12100,"test");
 CHECK(call(p,0xb0,0x47,0x80012000,0,0,0)==1,"AddDrv installs generated character device");
 int fd=call(p,0xb0,0x32,string(p,"test:"),3,0,0); CHECK(fd>=0,"open custom action-based device");
 CHECK(call(p,0xb0,0x34,fd,0x80000000|(dataAt+128),4,0)==4 && p->ram[dataAt+128]==127,"non-filesystem read uses DCB action callback");
 CHECK(call(p,0xb0,0x33,fd,123,2,0)==4,"retail SEEK_END leaves position unchanged");
 CHECK(call(p,0xb0,0x3a,fd,0,0,0)==127,"getc returns generated device byte");
 CHECK(call(p,0xb0,0x3b,'Q',fd,0,0)==1,"putc returns number of bytes written");
 // A second device uses _ioabort_raw inside its action callback.
 dev[0]=dev[3]=0x80012120; dev[6]=0x80011060;
 memcpy(p->ram+0x12000,dev,sizeof dev); strcpy((char*)p->ram+0x12120,"abort");
 CHECK(call(p,0xb0,0x47,0x80012000,0,0,0)==1,"install aborting device");
 fd=call(p,0xb0,0x32,string(p,"abort:"),1,0,0); CHECK(fd>=0,"open aborting device");
 CHECK(call(p,0xb0,0x34,fd,0x80000000|(dataAt+128),4,0)==-1,"I/O abort longjmps to active file-operation recovery");
 CHECK(call(p,0xb0,0x54,0,0,0,0)==16,"I/O abort reports documented general error");
}
static void recovery(struct Psx* p) {
 int fd=call(p,0xb0,0x32,string(p,"bu00:RECOVER"),0x20203,0,0);
 CHECK(fd>=0,"create two-block recovery fixture");
 memset(p->ram+dataAt+128,0x6b,256);
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),256,0)==256,"write recovery payload");
 call(p,0xb0,0x36,fd,0,0,0);
 CHECK(call(p,0xb0,0x45,string(p,"bu00:RECOVER"),0,0,0)==1,"delete recovery fixture");
 CHECK(call(p,0xb0,0x32,string(p,"bu00:RECOVER"),1,0,0)==-1,"deleted file is hidden");
 call(p,0xc0,0x1a,1,0,0,0);
 CHECK(call(p,0xb0,0x42,string(p,"bu00:*"),0x80000000|(dataAt+128),0,0)!=0,"deleted-file find mode exposes erased save");
 call(p,0xc0,0x1a,0,0,0,0);
 CHECK(call(p,0xb0,0x46,string(p,"bu00:RECOVER"),0,0,0)==1,"undelete intact multi-block chain");
 fd=call(p,0xb0,0x32,string(p,"bu00:RECOVER"),1,0,0);
 CHECK(fd>=0,"recovered save opens");
 memset(p->ram+dataAt+128,0,256);
 CHECK(call(p,0xb0,0x34,fd,0x80000000|(dataAt+128),256,0)==256,"read recovered payload");
 CHECK(p->ram[dataAt+128]==0x6b && p->ram[dataAt+383]==0x6b,"undelete preserves payload bytes");
 call(p,0xb0,0x36,fd,0,0,0);
 CHECK(call(p,0xb0,0x46,string(p,"bu00:RECOVER"),0,0,0)==0,"undelete refuses existing live file");
 CHECK(call(p,0xb0,0x54,0,0,0,0)==17,"undelete reports file-exists errno");
 call(p,0xb0,0x45,string(p,"bu00:RECOVER"),0,0,0);
 fd=call(p,0xb0,0x32,string(p,"bu00:REUSED"),0x10203,0,0);
 CHECK(fd>=0,"reuse a deleted block");
 CHECK(call(p,0xb0,0x46,string(p,"bu00:RECOVER"),0,0,0)==0,"partly reused deleted chain cannot be recovered");
}
static void remapping(struct Psx* p) {
 uint8_t* card=p->sio.card[0].data;
 uint8_t* dir=card+128; memset(dir,0,128); dir[0]=0x51; dir[5]=0x20; dir[8]=dir[9]=255;
 strcpy((char*)dir+10,"REMAPPED"); fixCheck(dir);
 memcpy(card+36*128,dir,128); memset(dir,0xcc,128);
 uint8_t* map=card+16*128; memset(map,0,128); map[0]=1; fixCheck(map);
 map=card+17*128; memset(map,0,128); map[0]=64; fixCheck(map);
 memcpy(card+38*128,card,128); map=card+18*128; memset(map,0,128); fixCheck(map); memset(card,0xcc,128);
 memset(card+37*128,0x9a,128); memset(card+64*128,0x42,128);
 int fd=call(p,0xb0,0x32,string(p,"bu00:REMAPPED"),3,0,0);
 CHECK(fd>=0,"directory reads use broken-sector replacement");
 CHECK(call(p,0xb0,0x34,fd,0x80000000|(dataAt+128),128,0)==128,"read remapped data sector");
 CHECK(p->ram[dataAt+128]==0x9a,"read uses replacement payload");
 call(p,0xb0,0x33,fd,0,0,0);
 memset(p->ram+dataAt+128,0x7c,128);
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),128,0)==128,"write remapped data sector");
 CHECK(card[37*128]==0x7c && card[64*128]==0x42,"write reaches replacement without touching bad sector");
 call(p,0xb0,0x36,fd,0,0,0);
 start(p); p->sio.card[0].fresh=false;
 uint32_t done=event(p,0xf4000001,4);
 CHECK(call(p,0xa0,0xac,0,0,0,0)==1,"start genuine asynchronous mapped-directory load");
 CHECK(!testEvent(p,done),"directory load does not complete before reads");
 idle(p,80); CHECK(testEvent(p,done),"asynchronous mapped-directory load completes");
 CHECK(call(p,0xb0,0x32,string(p,"bu00:REMAPPED"),1,0,0)>=0,"async cache contains remapped directory");
}


static void repair(struct Psx* p) {
 int fd=call(p,0xb0,0x32,string(p,"bu00:REPAIR"),0x10203,0,0); CHECK(fd>=0,"create sector-repair fixture");
 memset(p->ram+dataAt+128,0x86,128); badWriteSector=64;
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),128,0)==128,"failed physical sector is remapped during synchronous save");
 badWriteSector=-1;
 uint8_t* card=p->sio.card[0].data;
 CHECK(card[16*128]==64 && card[36*128]==0x86 && card[64*128]!=0x86,"repair commits matching mapping and replacement payload");
 call(p,0xb0,0x36,fd,0,0,0);
 start(p); fd=call(p,0xb0,0x32,string(p,"bu00:REPAIR"),0x8003,0,0); CHECK(fd>=0,"open repaired file asynchronously");
 call(p,0xb0,0x33,fd,128,0,0); uint32_t done=event(p,0xf4000001,4);
 badWriteSector=65;
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),128,0)==0,"queue asynchronous write to second failing sector");
 idle(p,8); badWriteSector=-1;
 CHECK(testEvent(p,done) && card[17*128]==65 && card[37*128]==0x86,"asynchronous sector repair completes with intact payload");
}



static void reloadMetadata(struct Psx* p) {
 CHECK(cutMetadataSector==-1,"metadata fault reached the selected write");
 p->sio.card[0].present=true; p->sio.card[0].fresh=true; start(p);
 uint32_t done=event(p,0xf4000001,4);
 CHECK(call(p,0xa0,0xac,0,0,0,0)==1,"queue directory reload after simulated interruption");
 idle(p,100); CHECK(testEvent(p,done),"directory recovery completes successfully"); call(p,0xb0,9,done,0,0,0);
}
static void metadataRecovery(struct Psx* p) {
 cutMetadataSector=2;
 CHECK(call(p,0xb0,0x32,string(p,"bu00:INCOMPLETE"),0x30203,0,0)==-1,"interrupted allocation reports failure");
 reloadMetadata(p);
 CHECK(p->sio.card[0].data[128]==0xa0 && p->sio.card[0].data[256]==0xa0 && p->sio.card[0].data[384]==0xa0,"uncommitted allocation is reclaimed without leaking continuation blocks");
 int fd=call(p,0xb0,0x32,string(p,"bu00:ALLBLOCKS"),0xf0203,0,0); CHECK(fd>=0,"all fifteen blocks remain available after allocation recovery"); call(p,0xb0,0x36,fd,0,0,0);
 CHECK(call(p,0xb0,0x41,string(p,"bu00:"),0,0,0)==1,"reset disposable card for delete/undelete interruption tests");
 fd=call(p,0xb0,0x32,string(p,"bu00:KEEPME"),0x30203,0,0); CHECK(fd>=0,"create multi-block live save");
 memset(p->ram+dataAt+128,0x6b,128); CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),128,0)==128,"write preserved save payload"); call(p,0xb0,0x36,fd,0,0,0);
 cutMetadataSector=3; CHECK(call(p,0xb0,0x45,string(p,"bu00:KEEPME"),0,0,0)==0,"delete interrupted before head commit fails"); reloadMetadata(p);
 CHECK(p->sio.card[0].data[128]==0x51 && p->sio.card[0].data[256]==0x52 && p->sio.card[0].data[384]==0x53,"interrupted delete rolls back to a complete live chain");
 fd=call(p,0xb0,0x32,string(p,"bu00:KEEPME"),1,0,0); CHECK(fd>=0,"live save still opens after interrupted delete");
 CHECK(call(p,0xb0,0x34,fd,0x80000000|(dataAt+128),128,0)==128 && p->ram[dataAt+128]==0x6b,"delete recovery preserves file contents"); call(p,0xb0,0x36,fd,0,0,0);
 CHECK(call(p,0xb0,0x45,string(p,"bu00:KEEPME"),0,0,0)==1,"completed delete commits normally");
 cutMetadataSector=3; CHECK(call(p,0xb0,0x46,string(p,"bu00:KEEPME"),0,0,0)==0,"undelete interrupted before head commit fails"); reloadMetadata(p);
 CHECK(p->sio.card[0].data[128]==0xa1 && p->sio.card[0].data[256]==0xa2 && p->sio.card[0].data[384]==0xa3,"interrupted undelete rolls back to recoverable deleted chain");
 CHECK(call(p,0xb0,0x32,string(p,"bu00:KEEPME"),1,0,0)==-1,"uncommitted undelete remains hidden");
 CHECK(call(p,0xb0,0x46,string(p,"bu00:KEEPME"),0,0,0)==1,"undelete can be retried after recovery");
 CHECK(p->sio.card[0].data[8192]==0x6b,"all metadata recovery operations preserve payload bytes");
}
static void ambiguousMetadata(struct Psx* p) {
 uint8_t* card=p->sio.card[0].data;
 for (int i=0;i<3;i++) {
  uint8_t* b=card+(i+1)*128; memset(b,0,128); b[0]=i==2 ? 0x53 : 0x51;
  if (i<2) { b[5]=0x40; b[8]=2; strcpy((char*)b+10,i ? "SECOND" : "FIRST"); } else b[8]=b[9]=255;
  fixCheck(b);
 }
 uint8_t before[15*128]; memcpy(before,card+128,sizeof before);
 CHECK(call(p,0xb0,0x32,string(p,"bu00:FIRST"),1,0,0)==-1,"shared live-tail ownership is rejected instead of guessed");
 CHECK(!memcmp(before,card+128,sizeof before),"ambiguous metadata repair does not rewrite existing directory entries");
}

static void callbackReentry(struct Psx* p) {
 start(p); int fd=call(p,0xb0,0x32,string(p,"bu00:CALLBACK"),0x10203,0,0); CHECK(fd>=0,"create callback fixture"); call(p,0xb0,0x36,fd,0,0,0);
 fd=call(p,0xb0,0x32,string(p,"bu00:CALLBACK"),0x8003,0,0); CHECK(fd>=0,"open callback fixture asynchronously");
 const uint32_t handler[]={0x27bdffe0,0xafbf001c,0x24040000|(uint32_t)fd,0x24050004,0x24062000,0x00003821,0x24090008,0x0c00002c,0,0x3c08801d,0xad020700,0x00402021,0x2409000c,0x0c00002c,0,0x8fbf001c,0x27bd0020,0x03e00008,0};
 memcpy(p->ram+0x11400,handler,sizeof handler); jitFlush(p);
 uint32_t e=call(p,0xb0,8,0xf4000001,4,0x1000,0x80011400); CHECK(e!=UINT32_MAX,"open reentrant completion callback"); call(p,0xb0,0xc,e,0,0,0);
 memset(p->ram+dataAt+128,0x68,128);
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),128,0)==0,"queue callback fixture write"); idle(p,6);
 uint32_t next=word(p,dataAt+1792); CHECK(next>=0xf1000000 && next!=UINT32_MAX,"completion callback can register and enable its next file event");
 CHECK(!testEvent(p,next),"newly registered event does not receive an already completed transfer");
 CHECK(p->sio.card[0].data[8192]==0x68,"callback reentry preserves completed save payload");
}

static void cardChange(struct Psx* p) {
 int fd=call(p,0xb0,0x32,string(p,"bu00:OLD-CARD"),0x10203,0,0); CHECK(fd>=0,"open file on original card");
 sioFormatCard(&p->sio.card[0]); memset(p->sio.card[0].data+8192,0x42,128);
 memset(p->ram+dataAt+128,0x77,128);
 CHECK(call(p,0xb0,0x35,fd,0x80000000|(dataAt+128),128,0)==-1,"stale file handle cannot write a replacement card");
 CHECK(p->sio.card[0].data[8192]==0x42 && p->sio.card[0].data[128]==0xa0,"replacement card data and allocation remain intact");
 call(p,0xb0,0x36,fd,0,0,0);
 start(p); p->sio.card[0].fresh=true;
 uint32_t changed=event(p,0xf0000011,0x2000);
 CHECK(call(p,0xb0,0x4e,0,64,0x80000000|(dataAt+128),0)==1,"queue raw write to changed card");
 idle(p,4);
 CHECK(testEvent(p,changed) && p->sio.card[0].data[8192]==0x42,"raw write detects changed card BEFORE sending payload");
 call(p,0xb0,0x50,0,0,0,0);
 CHECK(call(p,0xb0,0x4e,0,64,0x80000000|(dataAt+128),0)==1,"explicitly acknowledge changed card for next request");
 idle(p,4); CHECK(p->sio.card[0].data[8192]==0x77,"acknowledged raw write succeeds");
}

static void loadingRemoval(struct Psx* p) {
 start(p); p->sio.card[0].fresh=false;
 uint32_t done=event(p,0xf4000001,4), error=event(p,0xf4000001,0x100);
 CHECK(call(p,0xa0,0xac,0,0,0,0)==1,"queue directory before removal");
 idle(p,10); p->sio.card[0].present=false; idle(p,80);
 CHECK(!testEvent(p,done) && testEvent(p,error),"mid-directory removal reports timeout without fake completion");
}

static void kernel(struct Psx* p) {
 uint32_t e=event(p,0xf0000002,0x1000);
 call(p,0xc0,0xd,1,1,0,0);
 p->iMask|=2; p->iStat|=2; p->cpu.sr|=0x401; idle(p,1);
 CHECK(testEvent(p,e) && !(p->iStat&2),"default GPU IRQ uses documented event class and auto-ack");
 call(p,0xb0,9,e,0,0,0);
 e=event(p,0xf0000006,0x1000); call(p,0xc0,0xa,2,0,0,0); call(p,0xc0,0xd,6,1,0,0);
 p->iMask|=1u<<6; p->iStat|=1u<<6; idle(p,1);
 CHECK(testEvent(p,e),"default timer-2 IRQ preserves retail timer-1 event alias");
 call(p,0xb0,9,e,0,0,0);
 const uint32_t threadCode[]={0x3c08801d,0xad1c0600,0x3c04ff00,0x24090010,0x0c00002c,0,0x08004406,0};
 memcpy(p->ram+0x11000,threadCode,sizeof threadCode);
 uint32_t th=call(p,0xb0,0xe,0x80011000,0x801e0000,0x12345678,0);
 CHECK(th==0xff000001,"OpenTh returns first free thread handle");
 CHECK(call(p,0xb0,0x10,th,0,0,0)==1,"ChangeTh resumes original thread with return value one");
 CHECK(word(p,dataAt+1536)==0x12345678,"new thread receives supplied global pointer");
 CHECK(call(p,0xb0,0xf,th,0,0,0)==1,"CloseTh releases paused thread");
 CHECK((uint32_t)call(p,0xb0,0xe,0x80011000,0x801e0000,0,0)==th,"OpenTh reuses closed slot");
 uint32_t jump=call(p,0xb0,0x18,0,0,0,0);
 CHECK(jump && word(p,jump&0x1fffff)!=0,"ResetEntryInt returns default exception-exit structure");
 CHECK(call(p,0xb0,0x51,0x8140,0,0,0)==(int)0xbfc66000,"Krom2RawAdd exposes bundled Japanese font");
 CHECK(call(p,0xb0,0x51,0x889f,0,0,0)==(int)0xbfc69d68,"kanji font second range has documented base");
 CHECK(call(p,0xb0,0x51,0x1234,0,0,0)==-1,"invalid kanji code reports unsupported character");
 p->pal=true; psxReset(p); CHECK(p->bios[0x7ff50]=='E',"open BIOS region follows PAL content at reset");
 p->pal=false; psxReset(p); CHECK(p->bios[0x7ff50]=='A',"open BIOS region returns to NTSC at reset");
}


static void loadChanged(struct Psx* p) {
 start(p); uint32_t done=event(p,0xf4000001,4), changed=event(p,0xf4000001,0x2000);
 CHECK(call(p,0xa0,0xac,0,0,0,0)==1,"queue directory load on fresh card"); idle(p,10);
 sioFormatCard(&p->sio.card[0]); idle(p,80);
 CHECK(!testEvent(p,done) && testEvent(p,changed),"card swap during directory load aborts without mixing metadata");
 memset(p->sio.card[0].data,0,131072); p->sio.card[0].fresh=true;
 CHECK(call(p,0xa0,0xac,0,0,0,0)==1,"queue unformatted card directory load"); idle(p,80);
 CHECK(testEvent(p,changed) && !testEvent(p,done),"unformatted card reports documented 2000h software event");
}

static void api(struct Psx* p) {
 uint32_t a=0x80000000|dataAt, b=a+128;
 CHECK(call(p,0xa0,0xc,string(p,"0b101!"),b,16,0)==5,"strtoul honors documented binary prefix override");
 CHECK(word(p,dataAt+128)==a+5,"strtoul stores end pointer");
 CHECK(call(p,0xa0,0xd,string(p,"-o17!"),b,10,0)==-15,"strtol signed octal-letter prefix");
 CHECK(call(p,0xa0,0xc,string(p,"+12"),b,10,0)==0,"retail conversion rejects plus sign");
 CHECK(call(p,0xa0,0x10,string(p,"010"),0,0,0)==8,"atoi uses leading-zero octal");
 CHECK(call(p,0xa0,0x12,string(p,"123x"),b,0,0)==(int)a+3,"atob returns end pointer");
 CHECK(word(p,dataAt+128)==123,"atob stores converted value");
 p->ram[dataAt]=1;p->ram[dataAt+1]=40;p->ram[dataAt+128]=2;p->ram[dataAt+129]=10;
 CHECK(call(p,0xa0,0x2d,a,b,1,0)==30,"memcmp preserves documented next-byte bug");
 CHECK(call(p,0xa0,0x29,a,b,1,0)==30,"bcmp returns same signed difference as memcmp");
 CHECK(call(p,0xa0,0x2d,0,b,1,0)==0,"memcmp rejects null input");
 CHECK(call(p,0xa0,0x2b,b,7,0,0)==0,"zero-length memset returns zero");
 CHECK(call(p,0xa0,0x27,a,b,2,0)==(int)a,"bcopy returns source pointer");
 uint32_t savedZero=word(p,0);
 CHECK(call(p,0xa0,0x27,a,0,2,0)==(int)a && p->ram[0]==p->ram[dataAt],"bcopy permits documented null-destination writes");
 memcpy(p->ram,&savedZero,4); jitFlush(p);
 CHECK(call(p,0xa0,0x2e,0,0x1a,64,0)==0,"memchr rejects a null source");
 string(p,"abc"); strcpy((char*)p->ram+dataAt+128,"z");
 CHECK(call(p,0xa0,0x20,a,b,0,0)==(int)a,"strpbrk preserves no-match quirk");
 string(p,",,TEXT,,,END"); strcpy((char*)p->ram+dataAt+128,",");
 uint32_t token=call(p,0xa0,0x23,a,b,0,0);
 CHECK(token && p->ram[token&0x1fffff]==0,"strtok returns initial empty token");
 CHECK(!strcmp((char*)p->ram+dataAt,",,TEXT,,,END"),"strtok leaves caller input unchanged");
 token=call(p,0xa0,0x23,0,b,0,0);
 CHECK(token && !strcmp((char*)p->ram+(token&0x1fffff),"TEXT"),"strtok advances through private buffer");
 CHECK(call(p,0xb0,0x55,99,0,0,0)==-1,"get_error returns -1 for invalid descriptor");
 CHECK(call(p,0xb0,0x37,99,0,0,0)==-1 && call(p,0xb0,0x54,0,0,0,0)==9,"ioctl reports invalid descriptor errno");
 CHECK(call(p,0xb0,0x39,0,0,0,0)==0,"null console does not claim hardware TTY capability");
 CHECK(call(p,0xb0,0x32,string(p,"tty2:"),1,0,0)==-1 && call(p,0xb0,0x54,0,0,0,0)==6,"TTY rejects invalid port");
 CHECK(call(p,0xb0,2,0,100,0,0)==1,"configure timer");
 CHECK((busRead16(p,0x1f801104) & 0x100)!=0,"timer flags bit0 clear selects external clock");
 CHECK(call(p,0xb0,2,0,100,1,0)==1,"configure timer internal clock");
 CHECK((busRead16(p,0x1f801104) & 0x100)==0,"timer flags bit0 set selects internal clock");

 uint32_t stack=p->cpu.r[29]&0x1fffff, src=0x80000000|(dataAt+512);
 memcpy(p->ram+stack+16,&src,4);
 memset(p->ram+dataAt+512,0x5a,64);
 CHECK(call(p,0xa0,0x46,4,5,2,1)==(int)src+4,"GPU_dw returns advanced source pointer");
 CHECK(word(p,stack+4)==5 && word(p,stack+8)==2 && word(p,stack+12)==1 && word(p,stack+16)==src+4,"GPU_dw updates documented caller stack slots");
 CHECK(call(p,0xa0,0x4c,0,0,0,0)==0x1f801814,"GPU abort returns status register address");
 p->cpu.r[2]=0x12345678;
 CHECK(call(p,0xa0,0x48,0x03000001,0,0,0)==0x12345678,"GP1 write preserves v0");
 CHECK(call(p,0xa0,0x4a,src,0,0,0)==0,"GPU command array returns zero");
 call(p,0xa0,0x39,0x80140000,0x4000,0,0);
 uint32_t heap=call(p,0xa0,0x33,5,0,0,0);
 CHECK(heap>=0x80140000 && heap<0x80144000 && !(heap&3),"malloc uses caller heap with four-byte alignment");
 call(p,0xa0,0x34,heap,0,0,0);
 uint32_t allocated=call(p,0xa0,0x37,8,4,0,0);
 CHECK(allocated && word(p,(allocated&0x1fffff)+28)==0,"calloc zero-fills allocated buffer");
 call(p,0xa0,0x34,allocated,0,0,0);
 CHECK(call(p,0xb0,0,16,0,0,0)>= (int)0xa000e000,"kernel allocator uses documented E000-FFFF arena");
 // A fifth argument supplies the comparator for search/sort.
 const uint32_t cmp[]={0x8c880000,0x8ca90000,0,0x01091023,0x03e00008,0};
 memcpy(p->ram+0x11000,cmp,sizeof cmp); uint32_t cmpAt=0x80011000;
 memcpy(p->ram+stack+16,&cmpAt,4);
 uint32_t values[]={8,2,5}; memcpy(p->ram+dataAt+512,values,sizeof values);
 call(p,0xa0,0x31,src,3,4,cmpAt);
 CHECK(word(p,dataAt+512)==2 && word(p,dataAt+516)==5 && word(p,dataAt+520)==8,"qsort sorts through MIPS comparator");
 uint32_t key=99,count=3; memcpy(p->ram+dataAt+128,&key,4); memcpy(p->ram+dataAt+256,&count,4);
 CHECK(call(p,0xa0,0x35,b,src,0x80000000|(dataAt+256),4)==0,"retail lsearch does not append a missing key");
 CHECK(word(p,dataAt+256)==3,"lsearch leaves element count unchanged");
 uint32_t circ=0x80000000|(dataAt+1024); memset(p->ram+dataAt+1024,0,268);
 CHECK(call(p,0xc0,0x18,'A',circ,0,0)==1,"circular put accepts byte");
 CHECK(call(p,0xc0,0x17,circ,0,0,0)=='A',"circular get returns byte");
 CHECK(call(p,0xc0,0x17,circ,0,0,0)==-1,"empty circular buffer returns no character");
 CHECK(call(p,0xc0,0x15,circ,0x13,0,0)==0 && (word(p,dataAt+1024)&2),"TTY input recognizes XOFF");
 CHECK(call(p,0xc0,0x15,circ,0x11,0,0)==0 && !(word(p,dataAt+1024)&2),"TTY input recognizes XON");

 uint32_t fmt=string(p,"%0*d:%s:%#x:%n");
 strcpy((char*)p->ram+dataAt+128,"ok");
 uint32_t extra[]={0x2a,0x80000000|(dataAt+256)}; memcpy(p->ram+stack+16,extra,sizeof extra);
 p->ttyOut=true; p->ttyLength=0; jitFlush(p);
 CHECK(call(p,0xa0,0x3f,fmt,4,7,b)==13,"formatted output supports dynamic width, strings and alternate hexadecimal");
 CHECK(p->ttyLength==13 && !memcmp(p->tty,"0007:ok:0x2a:",13),"formatted output survives nested BIOS calls without clobbering live registers");
 CHECK(word(p,dataAt+256)==13,"printf percent-n stores emitted character count");
 p->ttyOut=false; jitFlush(p);
 for (unsigned f=0x57;f<=0x5a;f++) CHECK(call(p,0xa0,f,0,0,0,0)==0,"documented unused A0 slots return zero");
 CHECK(call(p,0xa0,0xb0,0,0,0,0)==0 && call(p,0xc0,0xe,0,0,0,0)==0,"later unused slots return zero");
}

// Only the masked, non-executed instruction fingerprints are retained from
// MIT OpenBIOS patch_card2_1/2 (2021 PCSX-Redux authors; bios/NOTICE). All
// addresses, executable control flow and the canary store below are generated
// for this test, independent of any game or commercial BIOS.
static void cardPatchBoundary(struct Psx* p) {
 static const uint32_t fingerprints[2][11]={
  {0x8c420000,0x3c0a0000,0x3c090000,0x8c430000,0x24000000,0x25290000,0x8c000000,0x8c000000,0x254a0000,0xac000000,0x24420004},
  {0x8c420000,0x00000000,0x8c430000,0x3c0a0000,0x24000000,0x3c090000,0x24000000,0x8c000000,0x00000000,0xac000000,0x254a0004},
 };
 const uint32_t sentinel=0x71badc03,canary=0x12ff0;
 for (unsigned variant=0;variant<2;variant++) {
  uint32_t code[16]={0}; memcpy(code,fingerprints[variant],sizeof fingerprints[variant]);
  // The vulnerable branch destination was this loop-delay store. The fixed
  // branch must reach the independent return jump immediately after it.
  code[12]=0xaee80000; // sw t0,0(s7)
  code[13]=0x08000000 | ((entry>>2)&0x03ffffff);
  callReturn=0x80012000+variant*256;
  memcpy(p->ram+(callReturn&0x1fffff),code,sizeof code); jitFlush(p);
  memcpy(p->ram+canary,&sentinel,4); p->cpu.r[23]=0x80000000|canary;
  CHECK(call(p,0xb0,0x57,0,0,0,0)==0x874,"recognized card patch retains GetB0Table result and returns through generated caller");
  CHECK(word(p,canary)==sentinel,"card patch skips the copy-loop delay-slot store");
  CHECK(call(p,0xb0,0x57,0,0,0,0)==0x874 && word(p,canary)==sentinel,"already-counterpatched caller is safe on subsequent invocations");
 }
 callReturn=entry;
}

static void patchDiagnostics(struct Psx* p) {
 uint8_t before[64]; memcpy(before,p->ram+0x10000,sizeof before);
 p->ttyOut=true; p->ttyLength=0; jitFlush(p);
 int table=call(p,0xb0,0x57,0,0,0,0);
 CHECK(table>0,"unrecognized GetB0Table caller still receives the table");
 CHECK(strstr(p->tty,"unrecognized B0 table access"),"unrecognized table access identifies the table for diagnostics");
 memset(p->tty,0,sizeof p->tty);
 CHECK(call(p,0xb0,0x57,0,0,0,0)==table && !p->tty[0],"repeated unknown table pattern is logged only once per boot");
 CHECK(!memcmp(before,p->ram+0x10000,sizeof before),"diagnostics do not rewrite unrecognized caller instructions");
 call(p,0xb0,0x56,0,0,0,0);
 CHECK(strstr(p->tty,"unrecognized C0 table access"),"B0 and C0 accesses are diagnosed separately");
 p->ttyOut=false; jitFlush(p);
}

// Exceptions the BIOS doesn't handle: F0000010h's event, then A0(40), which a program can point at a
// routine of its own, going on from the registers that leaves in the thread.
static void exceptions(struct Psx* p) {
	static const struct { const char* name; uint32_t code; uint32_t instruction; } faults[] = {
		{ "break", 9, 0x0000000d },                 // break
		{ "coprocessor 3", 11, 0x4c000000 },        // cop3 0
		{ "reserved instruction", 10, 0xfc000000 },
		{ "unaligned load", 4, 0x8c020001 },        // lw v0,1(zero)
		{ "unaligned store", 5, 0xac020001 },       // sw v0,1(zero)
		{ "overflow", 12, 0x00842020 },             // add a0,a0,a0
	};
	const uint32_t routine = 0x80011000, fault = 0x80011100, a040 = 0x200 + 0x40 * 4, seen = dataAt + 0x800;
	static const uint32_t code[] = {
		0x3c08801d,  /* lui t0,0x801d */
		0x8d090800,  /* lw t1,0x800(t0) */
		0x8c0a0108,  /* lw t2,0x108(zero): the processes */
		0x25290001,  /* addiu t1,1 */
		0xad090800,  /* sw t1,0x800(t0): calls */
		0x8d4a0000,  /* lw t2,0(t2): its thread */
		0,
		0x8d490088,  /* lw t1,0x88(t2): EPC */
		0x8d4b0098,  /* lw t3,0x98(t2): Cause */
		0xad090804,  /* sw t1,0x804(t0) */
		0xad0b0808,  /* sw t3,0x808(t0) */
		0x25290004,  /* addiu t1,4 */
		0xad490088,  /* sw t1,0x88(t2): on after the instruction */
		0x03e00008,  /* jr ra */
		0,
	};
	uint32_t e = event(p, 0xf0000010, 0x1000), stops = word(p, a040);
	memcpy(p->ram + (routine & 0x1fffff), code, sizeof code);
	for (unsigned i = 0; i < sizeof faults / sizeof *faults; i++) {
		uint32_t const body[] = { faults[i].instruction, 0x24021234, 0x03e00008, 0 };  // li v0,0x1234; jr ra
		memcpy(p->ram + (fault & 0x1fffff), body, sizeof body);
		memcpy(p->ram + a040, &routine, 4);
		memset(p->ram + seen, 0, 12);
		jitFlush(p);
		call(p, 0xa0, 0x44, 0, 0, 0, 0);  // FlushCache: the instruction cache holds the last one's code
		CHECK(call(p, fault, 0, 0x7fffffff, 0, 0, 0) == 0x1234, "program goes on after its own exception routine returns");
		CHECK(word(p, seen) == 1, "A0(40)'s routine is called once for each exception");
		CHECK(word(p, seen + 4) == fault, "exception routine finds the instruction's address in the thread");
		CHECK((word(p, seen + 8) & 0x3c) >> 2 == faults[i].code, faults[i].name);
		CHECK(testEvent(p, e) == 1 && !testEvent(p, e), "unhandled exception delivers its event once");
	}
	CHECK(call(p, 0xb0, 0xb, e, 0, 0, 0) == 0 && word(p, seen) == 1, "system calls don't reach A0(40)");
	idle(p, 4);

	// The BIOS's own says which exception it was, and stops
	memcpy(p->ram + a040, &stops, 4);
	uint32_t zero = 0;
	memcpy(p->ram + mailbox + 4, &zero, 4);
	p->ttyOut = true; p->ttyLength = 0;
	memset(p->tty, 0, sizeof p->tty);
	jitFlush(p);
	p->cpu.pc = fault; p->cpu.next = fault + 4;
	p->cpu.r[4] = 0x7fffffff; p->cpu.r[31] = entry;
	for (int i = 0; i < 30; i++) psxRunFrame(p);
	CHECK(word(p, mailbox + 4) == 0 && p->cpu.pc < 0xdf80, "an exception with no routine of the program's stops in the kernel");
	CHECK(strstr(p->tty, "system error 30 30"), "the BIOS's own routine says which exception stopped the program");
	p->ttyOut = false;
}

// A program file loaded by the host (a homebrew .exe): the stack its header names, or a disc program's.
static void exeStack(struct Psx* p) {
	CHECK(p->cpu.r[29] == 0x801ff000 && p->cpu.r[30] == 0x801ff000, "program file starts on the stack it names");
	struct Psx* none = createStack(0);
	CHECK(none->cpu.r[29] == 0x801fff00 && none->cpu.r[30] == 0x801fff00, "program file that names no stack gets the default one");
	destroy(none);
}

int main(int argc, char** argv) {
	static const struct { const char* name; void (*run)(struct Psx*); } cases[] = {
		{ "card-patch-boundary", cardPatchBoundary }, { "patch-diagnostics", patchDiagnostics }, { "exceptions", exceptions }, { "exe-stack", exeStack }, { "format", formatting }, { "failure", failure }, { "transfer", transfers },
		{ "checksum", checksum }, { "rename", renameAcrossCards }, { "load", loading },
		{ "browser-icons", browserIcons }, { "browser", browserTest }, { "audio", browserAudio }, { "devices", devices }, { "recovery", recovery }, { "remapping", remapping }, { "load-removal", loadingRemoval }, { "change", cardChange }, { "metadata", metadataRecovery }, { "metadata-ambiguous", ambiguousMetadata }, { "callback", callbackReentry }, { "repair", repair }, { "api", api }, { "kernel", kernel }, { "load-change", loadChanged },
		{ "allocation", allocation }, { "chain", damagedChain }, { "cdread", cdReads },
	};
	bool matched = false;
	for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
		if (argc > 1 && strcmp(argv[1], cases[i].name)) continue;
		matched = true;
		struct Psx* p = create();
		cases[i].run(p);
		destroy(p);
		printf("PASS: %s\n", cases[i].name);
	}
	if (!matched) { fprintf(stderr, "Unknown case\n"); return 2; }
	printf("PASS: open BIOS memory cards (%u assertions)\n", checks);
	return 0;
}
