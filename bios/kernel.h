/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * arqPSX's open BIOS. The kernel's tables and structures keep the retail BIOS's layout, as games read
 * and patch them; the layout follows PCSX-Redux's OpenBIOS (MIT, Copyright (c) 2019-2026 PCSX-Redux
 * authors). */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REG32(a) (*(volatile uint32_t*) (a))
#define REG16(a) (*(volatile uint16_t*) (a))
#define REG8(a) (*(volatile uint8_t*) (a))

#define I_STAT REG32(0xbf801070)
#define I_MASK REG32(0xbf801074)
#define DPCR REG32(0xbf8010f0)
#define DICR REG32(0xbf8010f4)
#define GPU_DATA REG32(0xbf801810)
#define GPU_STATUS REG32(0xbf801814)
#define CD_REG(n) REG8(0xbf801800 + (n))
#define SIO_DATA REG8(0xbf801040)
#define SIO_STAT REG16(0xbf801044)
#define SIO_MODE REG16(0xbf801048)
#define SIO_CTRL REG16(0xbf80104a)
#define SIO_BAUD REG16(0xbf80104e)

enum {
	IRQ_VBLANK = 1 << 0,
	IRQ_GPU = 1 << 1,
	IRQ_CDROM = 1 << 2,
	IRQ_DMA = 1 << 3,
	IRQ_TIMER0 = 1 << 4,
	IRQ_TIMER1 = 1 << 5,
	IRQ_TIMER2 = 1 << 6,
	IRQ_SIO = 1 << 7,
	IRQ_SIO1 = 1 << 8,
	IRQ_SPU = 1 << 9,
	IRQ_PIO = 1 << 10,
};

struct Counter {
	uint32_t value, mode, target, padding;
};
#define COUNTERS ((volatile struct Counter*) 0xbf801100)

struct HandlerInfo {
	struct HandlerInfo* next;
	void (*handler)(int);
	int (*verifier)(void);
	uint32_t padding;
};

struct HandlersStorage {
	struct HandlerInfo* first;
	uint32_t padding;
};

struct JmpBuf {
	uint32_t ra, sp, s8, s0, s1, s2, s3, s4, s5, s6, s7, gp;
};

struct Registers {
	uint32_t r[32];
	uint32_t returnPC, hi, lo, sr, cause;
};

struct Thread {
	uint32_t flags, flags2;
	struct Registers regs;
	uint32_t unknown[9];
};

struct Process {
	struct Thread* thread;
};

enum {
	EVENT_FREE = 0x0000,
	EVENT_DISABLED = 0x1000,
	EVENT_ENABLED = 0x2000,
	EVENT_PENDING = 0x4000,
	EVENT_MODE_CALLBACK = 0x1000,
	EVENT_MODE_NO_CALLBACK = 0x2000,
};

struct EventInfo {
	uint32_t class, flags, spec, mode;
	void (*handler)(void);
	uint32_t unknown1, unknown2;
};

struct DirEntry {
	char name[20];
	uint32_t attributes, size;
	struct DirEntry* next;
	uint32_t lba;
	char fourcc[4];
};

struct File;

struct Device {
	const char* name;
	uint32_t flags, blockSize;
	const char* desc;
	void (*init)(void);
	int (*open)(struct File*, const char* name, int mode);
	int (*action)(struct File*, int action);
	int (*close)(struct File*);
	int (*ioctl)(struct File*, int cmd, int arg);
	int (*read)(struct File*, void* buffer, int size);
	int (*write)(struct File*, void* buffer, int size);
	int (*erase)(struct File*, const char* name);
	int (*undelete)(struct File*, const char* name);
	struct DirEntry* (*firstFile)(struct File*, const char* pattern, struct DirEntry*);
	struct DirEntry* (*nextFile)(struct File*, struct DirEntry*);
	int (*format)(struct File*);
	int (*chdir)(struct File*, const char* name);
	int (*rename)(struct File*, const char* from, struct File*, const char* to);
	void (*deinit)(void);
	int (*check)(void);
};

enum {
	DEVICE_CHAR = 0x01,
	DEVICE_CONSOLE = 0x02,
	DEVICE_BLOCK = 0x04,
	DEVICE_RAW = 0x08,
	DEVICE_FS = 0x10,
};

struct File {
	uint32_t flags, deviceId;
	char* buffer;
	uint32_t count, offset, deviceFlags, error;
	struct Device* device;
	uint32_t length, lba, fd;
};

enum {
	FILE_READ = 0x0001,
	FILE_WRITE = 0x0002,
	FILE_NBLOCK = 0x0004,
	FILE_CREATE = 0x0200,
	FILE_ASYNC = 0x8000,
};

enum {
	ENOERR = 0,
	ENOENT = 2,
	EIO = 16,
	EBADF = 9,
	EBUSY = 16,
	EEXIST = 17,
	ENODEV = 19,
	EINVAL = 22,
	ENFILE = 23,
	EMFILE = 24,
	ENOSPC = 28,
	EFORMAT = 31,
};

struct ExeHeader {
	uint32_t pc, gp, textAddr, textSize, dataAddr, dataSize, bssAddr, bssSize, stackStart, stackSize;
	uint32_t savedSP, savedFP, savedGP, savedRA, savedS0, unused;
};

/* The kernel's table of tables at 0x100. */
struct Globals {
	struct HandlersStorage* handlers;
	uint32_t handlersSize;
	struct Process* processes;
	uint32_t processesSize;
	struct Thread* threads;
	uint32_t threadsSize;
	uint32_t unused18, unused1c;
	struct EventInfo* events;
	uint32_t eventsSize;
	uint32_t unused28[6];
	struct File* files;
	uint32_t filesSize;
	uint32_t unused48[2];
	struct Device* devices;
	struct Device* devicesEnd;
	uint32_t unused58[10];
};

extern struct Globals globals;
extern struct {
	uint32_t ramSize, unk1, unk2;
} globals60;
extern void* tableA0[0xc0];
extern void* tableB0[0x60];
extern void* tableC0[0x20];
extern const void* const romTableA0[0xc0];

struct Configuration {
	int threads, events;
	uint32_t stack;
};
extern struct Configuration configuration;

#define FILES 16
#define DEVICES 10

// Interrupts off (and back as they were) without a syscall, so it works inside exception handlers too.
static inline uint32_t interruptsOff(void) {
	uint32_t sr;
	__asm__ volatile("mfc0 %0, $12\n\tnop" : "=r"(sr));
	__asm__ volatile("mtc0 %0, $12\n\tnop\n\tnop" : : "r"(sr & ~0x401u) : "memory");
	return sr;
}

static inline void interruptsBack(uint32_t sr) {
	__asm__ volatile("mtc0 %0, $12\n\tnop\n\tnop" : : "r"(sr) : "memory");
}

/* start.S */
void exceptionHandler(void);
void returnFromException(void) __attribute__((noreturn));
int setjmp(struct JmpBuf*) __attribute__((returns_twice));
void longjmp(struct JmpBuf*, int) __attribute__((noreturn));
void flushCache(void);
int enterCritical(void);
void leaveCritical(void);
int exec(struct ExeHeader*, int argc, char** argv);
int bootExec(struct ExeHeader*, int argc, char** argv);

/* libc.c */
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
void* memmove(void*, const void*, size_t);
int memcmp(const void*, const void*, size_t);
void* memchr(const void*, int, size_t);
size_t strlen(const char*);
char* strcpy(char*, const char*);
char* strncpy(char*, const char*, size_t);
char* strcat(char*, const char*);
char* strncat(char*, const char*, size_t);
int strcmp(const char*, const char*);
int strncmp(const char*, const char*, size_t);
char* strchr(const char*, int);
char* strrchr(const char*, int);
char* strstr(const char*, const char*);
char* strpbrk(const char*, const char*);
size_t strspn(const char*, const char*);
size_t strcspn(const char*, const char*);
char* strtok(char*, const char*);
int toupper(int);
int tolower(int);
long strtol(const char*, char**, int);
unsigned long strtoul(const char*, char**, int);
int atoi(const char*);
long atol(const char*);
int atob(const char*, int*);
int todigit(int);
int abs(int);
void bcopy(const void*, void*, size_t);
void bzero(void*, size_t);
int bcmp(const void*, const void*, size_t);
int rand(void);
void srand(unsigned);
void qsort(void*, size_t, size_t, int (*)(const void*, const void*));
void* lsearch(const void*, void*, size_t*, size_t, int (*)(const void*, const void*));
void* bsearch(const void*, const void*, size_t, size_t, int (*)(const void*, const void*));
int printf(const char*, ...);
int dummy(void);

/* kernel.c */
extern struct JmpBuf* exceptionExit;
extern void* exceptionStackTop;
void deliverEvent(uint32_t class, uint32_t spec);
void undeliverEvent(uint32_t class, uint32_t spec);
uint32_t openEvent(uint32_t class, uint32_t spec, uint32_t mode, void (*handler)(void));
int closeEvent(uint32_t);
int enableEvent(uint32_t);
int testEvent(uint32_t);
int waitEvent(uint32_t);
int sysEnqIntRP(int priority, struct HandlerInfo*);
struct HandlerInfo* sysDeqIntRP(int priority, struct HandlerInfo*);
void* kmalloc(size_t);
void kfree(void*);
void* malloc(size_t);
void free(void*);
void kernelStart(void);
void kernelSetup(int threads, int events, uint32_t stack);
void installVectors(void);
int systemError(int, int) __attribute__((noreturn));
int setTimerAutoAck(uint32_t timer, int value);

/* exception.c */
void unhandledException(uint32_t class, uint32_t spec);

/* file.c */
int fileOpen(const char* path, int mode);
int fileSeek(int fd, int offset, int whence);
int fileRead(int fd, void* buffer, int size);
int fileWrite(int fd, void* buffer, int size);
int fileClose(int fd);
int fileIoctl(int fd, int cmd, int arg);
int fileGetc(int fd);
int filePutc(int c, int fd);
int fileIsTty(int fd);
void fileExit(int code);
int fileLastError(void);
int fileLastErrorOf(int fd);
int fileTest(const char* name);
int fileErase(const char* path);
int fileUndelete(const char* path);
int fileFormat(const char* path);
int fileChdir(const char* path);
int fileRename(const char* from, const char* to);
struct DirEntry* fileFirst(const char* pattern, struct DirEntry* out);
struct DirEntry* fileNext(struct DirEntry* out);
bool patternMatch(const char* pattern, const char* name);
int addDevice(const struct Device*);
int removeDevice(const char* name);
void printDevices(void);
void addDummyTty(void);
void reopenStdio(void);
void installStdio(int full);
int ttyGetchar(void);
void ttyPutchar(int c);
char* ttyGets(char* s);
void ttyPuts(const char* s);
int cdevscan(void);
void ioAbort(const char* a, const char* b);
void setupFiles(void);
extern int lastError;

/* cdrom.c */
int cdInit(void);
int cdRemove(void);
void cdOpenEvents(void);
int cdEnqueue(void);
int cdDequeue(void);
int cdGetStatus(uint8_t* to);
int cdSeekL(const uint8_t* msf);
int cdSetMode(uint32_t mode);
int cdRead(int count, void* to, int mode);
int cdReadSectorsBlocking(int count, uint32_t lba, void* to);
int cdReadSectors(uint32_t lba, int count, void* buffer);
int cdDevOpen(struct File* f, const char* path, int mode);
int cdDevRead(struct File* f, void* buffer, int size);
int cdDevChdir(struct File* f, const char* path);
struct DirEntry* cdDevFirst(struct File* f, const char* pattern, struct DirEntry* out);
struct DirEntry* cdDevNext(struct File* f, struct DirEntry* out);
void addCdDevice(void);

/* sio.c */
void busyloop(int n);
void initHeapEntry(void*, size_t);
void initHeap(void*, size_t);
int initPadEntry(uint8_t*, int, uint8_t*, int);
int initPad(uint8_t* a, int aSize, uint8_t* b, int bSize);
int startPad(void);
int stopPad(void);
int initPadHigh(uint32_t type, uint32_t* buffer);
uint32_t readPadHigh(void);
int changeClearPad(int value);
int initCard(int pads);
int startCard(void);
int stopCard(void);
int cardReadSector(int device, int sector, uint8_t* buffer);
int cardWriteSector(int device, int sector, uint8_t* buffer);
int cardInfoInternal(int device);
void cardAllowNew(void);
int cardLastPort(void);
int cardStatus(int port);
void cardTick(void);
bool cardDriverOn(void);
int cardWait(int port);

/* card.c */
void addCardDevice(void);
int busInit(void);
void cardDone(void);
void cardFailed(void);
void cardTimeout(void);
void cardNewError(void);
void cardError(void);
int cardInfo(int device);
int cardLoad(int device);
int cardAutoFormat(int value);
int cardSetFindMode(int mode);
int cardGetFindMode(void);
uint32_t kanjiAddress(uint32_t sjis);
uint32_t kanjiOffset(uint32_t sjis);

/* exec.c */
int loadExeHeader(const char* path, struct ExeHeader*);
int loadExe(const char* path, struct ExeHeader*);
void loadAndExec(const char* path, uint32_t stack, uint32_t stackSize);

/* gpu.c */
uint32_t gpuAbort(void);
int gpuSync(void);
uintptr_t gpuDw(unsigned x, unsigned y, unsigned w, unsigned h, const uint32_t* src);
uint32_t gpuMemToVram(unsigned x, unsigned y, unsigned w, unsigned h, const void* src);
void gpuSendGp1(uint32_t command);
int gpuCommand(uint32_t command);
int gpuCommands(const uint32_t* commands, int count);
void gpuSendPackets(const uint32_t* list);
uint32_t gpuStatus(void);

/* patches.c */
void patchHook(uint32_t* ra, int table);

/* Public retail compatibility wrappers; internal libc stays bug-free. */
int biosCompare(const uint8_t*,const uint8_t*,int);
void* biosMove(uint8_t*,const uint8_t*,int);
void* biosSet(void*,int,int);
const void* biosCopy(const void*,void*,int);
void* biosZero(void*,int);
char* biosPbrk(const char*,const char*);
int biosStrcmp(const char*,const char*);
int biosStrncmp(const char*,const char*,int);
char* biosStrtok(const char*,const char*);
uint32_t biosStrtoul(const char*,char**,int);
int32_t biosStrtol(const char*,char**,int);
int biosAtoi(const char*);
char* biosAtob(const char*,int*);
void* biosLsearch(const void*,const void*,const size_t*,size_t,int(*)(const void*,const void*));
void biosQsort(void*,size_t,size_t,int(*)(const void*,const void*));
void biosFloatingPoint(void);
void biosUnresolved(void);
struct CircularBuffer;
int circPut(int,struct CircularBuffer*);
int circGet(struct CircularBuffer*);
int cdevInput(struct CircularBuffer*,int);
int busOpen(struct File*,const char*,int);
int busRead(struct File*,void*,int);
int busWrite(struct File*,void*,int);
int busClose(struct File*);
struct DirEntry* busFirst(struct File*,const char*,struct DirEntry*);
struct DirEntry* busNext(struct File*,struct DirEntry*);
int busErase(struct File*,const char*);
int busUndelete(struct File*,const char*);
int busFormat(struct File*);
int busRename(struct File*,const char*,struct File*,const char*);
int cardClearError(struct File*);
int cardWriteTest(int);
void cdAsyncReset(void);
void cdForgetEvents(void);
int cdGetStatusBlocking(void);
int cdGetLbn(const char*);
int cdromIOVerifier(void);
int cdromDMAVerifier(void);
void cdromIOHandler(int);
void cdromDMAHandler(int);
void getLastCDRomError(uint8_t*,uint8_t*);
int cdromInnerInit(void);
int setCDRomIRQAutoAck(int,int);
int ttyOpen(struct File*,const char*,int);
int ttyAction(struct File*,int);
int ttyIoctl(struct File*,int,int);
void ioAbortRaw(int) __attribute__((noreturn));

void biosReboot(void);
void biosInitVariables(void);

void biosGpuDw(void);
void biosGpuDma(void);
void biosGp1(void);
void biosInitPadHigh(void);
void biosFree(void*);
void* biosRealloc(void*,size_t);

void browser(void);
int cdBrowserAudio(int command,int track);
struct BrowserAudio { uint8_t first,last,status,track,minute,second; bool position; };
int cdBrowserQuery(struct BrowserAudio* info);

void cardObserveFlag(int device,uint8_t flag);

int cdBootMedia(void);

void cdObserveStatus(uint8_t);
void cdRecordError(uint8_t,uint8_t);
bool cdAsyncBusy(void);

void deliverFileDone(uint32_t fd);
