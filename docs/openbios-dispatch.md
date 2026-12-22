# Open BIOS dispatch inventory

Generated from the actual runtime A0/B0/C0 tables after their file/console aliases are applied. Baseline: `0cfe839` (v1.1). An implementation address is not proof of complete compatibility. Read [the audit](openbios-compatibility.md) for tests, intentional differences and hardware limits.

| Call | v1.1 target | Updated target | Classification |
| --- | --- | --- | --- |
| A0(00) | `fileOpen` | `fileOpen` | implemented |
| A0(01) | `fileSeek` | `fileSeek` | implemented |
| A0(02) | `fileRead` | `fileRead` | implemented |
| A0(03) | `fileWrite` | `fileWrite` | implemented |
| A0(04) | `fileClose` | `fileClose` | implemented |
| A0(05) | `fileIoctl` | `fileIoctl` | implemented |
| A0(06) | `fileExit` | `fileExit` | implemented |
| A0(07) | `fileIsTty` | `fileIsTty` | implemented |
| A0(08) | `fileGetc` | `fileGetc` | implemented |
| A0(09) | `filePutc` | `filePutc` | implemented |
| A0(0A) | `todigit` | `todigit` | implemented |
| A0(0B) | `U` | `biosFloatingPoint` | fatal/unsupported FPU behavior |
| A0(0C) | `strtoul` | `biosStrtoul` | implemented |
| A0(0D) | `strtol` | `biosStrtol` | implemented |
| A0(0E) | `abs` | `abs` | implemented |
| A0(0F) | `abs` | `abs` | implemented |
| A0(10) | `atoi` | `biosAtoi` | implemented |
| A0(11) | `atol` | `biosAtoi` | implemented |
| A0(12) | `atob` | `biosAtob` | implemented |
| A0(13) | `setjmp` | `setjmp` | implemented |
| A0(14) | `longjmp` | `longjmp` | implemented |
| A0(15) | `strcat` | `strcat` | implemented |
| A0(16) | `strncat` | `strncat` | implemented |
| A0(17) | `strcmp` | `biosStrcmp` | implemented |
| A0(18) | `strncmp` | `biosStrncmp` | implemented |
| A0(19) | `strcpy` | `strcpy` | implemented |
| A0(1A) | `strncpy` | `strncpy` | implemented |
| A0(1B) | `strlen` | `strlen` | implemented |
| A0(1C) | `strchr` | `strchr` | implemented |
| A0(1D) | `strrchr` | `strrchr` | implemented |
| A0(1E) | `strchr` | `strchr` | implemented |
| A0(1F) | `strrchr` | `strrchr` | implemented |
| A0(20) | `strpbrk` | `biosPbrk` | implemented |
| A0(21) | `strspn` | `strspn` | implemented |
| A0(22) | `strcspn` | `strcspn` | implemented |
| A0(23) | `strtok` | `biosStrtok` | implemented |
| A0(24) | `strstr` | `strstr` | implemented |
| A0(25) | `toupper` | `toupper` | implemented |
| A0(26) | `tolower` | `tolower` | implemented |
| A0(27) | `bcopy` | `biosCopy` | implemented |
| A0(28) | `bzero` | `biosZero` | implemented |
| A0(29) | `bcmp` | `biosCompare` | implemented |
| A0(2A) | `memcpy` | `memcpy` | implemented |
| A0(2B) | `memset` | `biosSet` | implemented |
| A0(2C) | `memmove` | `biosMove` | implemented |
| A0(2D) | `bcmp` | `biosCompare` | implemented |
| A0(2E) | `memchr` | `memchr` | implemented |
| A0(2F) | `rand` | `rand` | implemented |
| A0(30) | `srand` | `srand` | implemented |
| A0(31) | `qsort` | `biosQsort` | implemented |
| A0(32) | `U` | `biosFloatingPoint` | fatal/unsupported FPU behavior |
| A0(33) | `malloc` | `malloc` | implemented |
| A0(34) | `free` | `biosFree` | implemented |
| A0(35) | `lsearch` | `biosLsearch` | implemented |
| A0(36) | `bsearch` | `bsearch` | implemented |
| A0(37) | `calloc` | `calloc` | implemented |
| A0(38) | `realloc` | `biosRealloc` | implemented |
| A0(39) | `initHeapEntry` | `initHeapEntry` | implemented |
| A0(3A) | `U` | `fileExit` | implemented |
| A0(3B) | `ttyGetchar` | `ttyGetchar` | implemented |
| A0(3C) | `ttyPutchar` | `ttyPutchar` | implemented |
| A0(3D) | `ttyGets` | `ttyGets` | implemented |
| A0(3E) | `ttyPuts` | `ttyPuts` | implemented |
| A0(3F) | `printf` | `printf` | implemented |
| A0(40) | `U` | `biosUnresolved` | fatal; a program's own routine here gets the exceptions the kernel doesn't handle |
| A0(41) | `loadExeHeader` | `loadExeHeader` | implemented |
| A0(42) | `loadExe` | `loadExe` | implemented |
| A0(43) | `exec` | `exec` | implemented |
| A0(44) | `flushCache` | `flushCache` | implemented |
| A0(45) | `installVectors` | `installVectors` | implemented |
| A0(46) | `gpuDw` | `biosGpuDw` | implemented |
| A0(47) | `gpuMemToVram` | `biosGpuDma` | implemented |
| A0(48) | `gpuSendGp1` | `biosGp1` | implemented |
| A0(49) | `gpuCommand` | `gpuCommand` | implemented |
| A0(4A) | `gpuCommands` | `gpuCommands` | implemented |
| A0(4B) | `gpuSendPackets` | `gpuSendPackets` | implemented |
| A0(4C) | `gpuAbort` | `gpuAbort` | implemented |
| A0(4D) | `gpuStatus` | `gpuStatus` | implemented |
| A0(4E) | `gpuSync` | `gpuSync` | implemented |
| A0(4F) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| A0(50) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| A0(51) | `loadAndExec` | `loadAndExec` | implemented |
| A0(52) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| A0(53) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| A0(54) | `cdInit` | `cdInit` | implemented |
| A0(55) | `busInit` | `busInit` | implemented |
| A0(56) | `cdRemove` | `cdRemove` | implemented |
| A0(57) | `dummy` | `dummy` | zero return |
| A0(58) | `dummy` | `dummy` | zero return |
| A0(59) | `dummy` | `dummy` | zero return |
| A0(5A) | `dummy` | `dummy` | zero return |
| A0(5B) | `U` | `dummy` | zero return |
| A0(5C) | `U` | `ttyOpen` | implemented |
| A0(5D) | `U` | `ttyAction` | implemented |
| A0(5E) | `U` | `ttyIoctl` | implemented |
| A0(5F) | `cdDevOpen` | `cdDevOpen` | implemented |
| A0(60) | `cdDevRead` | `cdDevRead` | implemented |
| A0(61) | `dummy` | `dummy` | zero return |
| A0(62) | `cdDevFirst` | `cdDevFirst` | implemented |
| A0(63) | `cdDevNext` | `cdDevNext` | implemented |
| A0(64) | `cdDevChdir` | `cdDevChdir` | implemented |
| A0(65) | `U` | `busOpen` | implemented |
| A0(66) | `U` | `busRead` | implemented |
| A0(67) | `U` | `busWrite` | implemented |
| A0(68) | `U` | `busClose` | implemented |
| A0(69) | `U` | `busFirst` | implemented |
| A0(6A) | `U` | `busNext` | implemented |
| A0(6B) | `U` | `busErase` | implemented |
| A0(6C) | `U` | `busUndelete` | implemented |
| A0(6D) | `U` | `busFormat` | implemented |
| A0(6E) | `U` | `busRename` | implemented |
| A0(6F) | `U` | `cardClearError` | implemented |
| A0(70) | `busInit` | `busInit` | implemented |
| A0(71) | `cdInit` | `cdInit` | implemented |
| A0(72) | `cdRemove` | `cdRemove` | implemented |
| A0(73) | `U` | `dummy` | zero return |
| A0(74) | `dummy` | `dummy` | zero return |
| A0(75) | `dummy` | `dummy` | zero return |
| A0(76) | `dummy` | `dummy` | zero return |
| A0(77) | `dummy` | `dummy` | zero return |
| A0(78) | `cdSeekL` | `cdSeekL` | implemented |
| A0(79) | `dummy` | `dummy` | zero return |
| A0(7A) | `dummy` | `dummy` | zero return |
| A0(7B) | `dummy` | `dummy` | zero return |
| A0(7C) | `cdGetStatus` | `cdGetStatus` | implemented |
| A0(7D) | `dummy` | `dummy` | zero return |
| A0(7E) | `cdRead` | `cdRead` | implemented |
| A0(7F) | `dummy` | `dummy` | zero return |
| A0(80) | `dummy` | `dummy` | zero return |
| A0(81) | `cdSetMode` | `cdSetMode` | implemented |
| A0(82) | `dummy` | `dummy` | zero return |
| A0(83) | `dummy` | `dummy` | zero return |
| A0(84) | `dummy` | `dummy` | zero return |
| A0(85) | `dummy` | `dummy` | zero return |
| A0(86) | `dummy` | `dummy` | zero return |
| A0(87) | `dummy` | `dummy` | zero return |
| A0(88) | `dummy` | `dummy` | zero return |
| A0(89) | `dummy` | `dummy` | zero return |
| A0(8A) | `dummy` | `dummy` | zero return |
| A0(8B) | `dummy` | `dummy` | zero return |
| A0(8C) | `dummy` | `dummy` | zero return |
| A0(8D) | `dummy` | `dummy` | zero return |
| A0(8E) | `dummy` | `dummy` | zero return |
| A0(8F) | `dummy` | `dummy` | zero return |
| A0(90) | `dummy` | `cdromIOVerifier` | implemented |
| A0(91) | `dummy` | `cdromDMAVerifier` | implemented |
| A0(92) | `dummy` | `cdromIOHandler` | implemented |
| A0(93) | `dummy` | `cdromDMAHandler` | implemented |
| A0(94) | `cdLastError` | `getLastCDRomError` | implemented |
| A0(95) | `cdInit` | `cdromInnerInit` | implemented |
| A0(96) | `addCdDevice` | `addCdDevice` | implemented |
| A0(97) | `addCardDevice` | `addCardDevice` | implemented |
| A0(98) | `U` | `addDummyTty` | dummy console; physical debug DUART not emulated |
| A0(99) | `addDummyTty` | `addDummyTty` | implemented |
| A0(9A) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| A0(9B) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| A0(9C) | `setConf` | `setConf` | implemented |
| A0(9D) | `getConf` | `getConf` | implemented |
| A0(9E) | `dummy` | `setCDRomIRQAutoAck` | implemented |
| A0(9F) | `setMemSize` | `setMemSize` | implemented |
| A0(A0) | `U` | `biosReboot` | implemented |
| A0(A1) | `U` | `systemError` | implemented |
| A0(A2) | `cdEnqueue` | `cdEnqueue` | implemented |
| A0(A3) | `cdDequeue` | `cdDequeue` | implemented |
| A0(A4) | `U` | `cdGetLbn` | implemented |
| A0(A5) | `cdReadSectorsBlocking` | `cdReadSectorsBlocking` | implemented |
| A0(A6) | `cdGetStatus` | `cdGetStatusBlocking` | implemented |
| A0(A7) | `cardDone` | `cardDone` | implemented |
| A0(A8) | `cardError` | `cardFailed` | implemented |
| A0(A9) | `cardError` | `cardTimeout` | implemented |
| A0(AA) | `cardError` | `cardNewError` | implemented |
| A0(AB) | `cardInfo` | `cardInfo` | implemented |
| A0(AC) | `cardLoad` | `cardLoad` | implemented |
| A0(AD) | `cardAutoFormat` | `cardAutoFormat` | implemented |
| A0(AE) | `U` | `cardError` | implemented |
| A0(AF) | `U` | `cardWriteTest` | implemented |
| A0(B0) | `U` | `dummy` | zero return |
| A0(B1) | `U` | `dummy` | zero return |
| A0(B2) | `U` | `ioAbortRaw` | implemented |
| A0(B3) | `U` | `dummy` | zero return |
| A0(B4) | `getSystemInfo` | `getSystemInfo` | implemented |
| A0(B5) | `U` | `NULL` | reserved: jump to zero |
| A0(B6) | `U` | `NULL` | reserved: jump to zero |
| A0(B7) | `U` | `NULL` | reserved: jump to zero |
| A0(B8) | `U` | `NULL` | reserved: jump to zero |
| A0(B9) | `U` | `NULL` | reserved: jump to zero |
| A0(BA) | `U` | `NULL` | reserved: jump to zero |
| A0(BB) | `U` | `NULL` | reserved: jump to zero |
| A0(BC) | `U` | `NULL` | reserved: jump to zero |
| A0(BD) | `U` | `NULL` | reserved: jump to zero |
| A0(BE) | `U` | `NULL` | reserved: jump to zero |
| A0(BF) | `U` | `NULL` | reserved: jump to zero |
| B0(00) | `kmalloc` | `kmalloc` | implemented |
| B0(01) | `kfree` | `kfree` | implemented |
| B0(02) | `setRCnt` | `setRCnt` | implemented |
| B0(03) | `getRCnt` | `getRCnt` | implemented |
| B0(04) | `startRCnt` | `startRCnt` | implemented |
| B0(05) | `stopRCnt` | `stopRCnt` | implemented |
| B0(06) | `resetRCnt` | `resetRCnt` | implemented |
| B0(07) | `deliverEvent` | `deliverEvent` | implemented |
| B0(08) | `openEvent` | `openEvent` | implemented |
| B0(09) | `closeEvent` | `closeEvent` | implemented |
| B0(0A) | `waitEvent` | `waitEvent` | implemented |
| B0(0B) | `testEvent` | `testEvent` | implemented |
| B0(0C) | `enableEvent` | `enableEvent` | implemented |
| B0(0D) | `disableEvent` | `disableEvent` | implemented |
| B0(0E) | `openThread` | `openThread` | implemented |
| B0(0F) | `closeThread` | `closeThread` | implemented |
| B0(10) | `changeThread` | `changeThread` | implemented |
| B0(11) | `U` | `NULL` | reserved: jump to zero |
| B0(12) | `initPadEntry` | `initPadEntry` | implemented |
| B0(13) | `startPad` | `startPad` | implemented |
| B0(14) | `stopPad` | `stopPad` | implemented |
| B0(15) | `initPadHigh` | `biosInitPadHigh` | implemented |
| B0(16) | `readPadHigh` | `readPadHigh` | implemented |
| B0(17) | `returnFromException` | `returnFromException` | implemented |
| B0(18) | `setDefaultExit` | `setDefaultExit` | implemented |
| B0(19) | `setCustomExit` | `setCustomExit` | implemented |
| B0(1A) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(1B) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(1C) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(1D) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(1E) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(1F) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(20) | `undeliverEvent` | `undeliverEvent` | implemented |
| B0(21) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(22) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(23) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(24) | `U` | `NULL` | reserved: jump to zero |
| B0(25) | `U` | `NULL` | reserved: jump to zero |
| B0(26) | `U` | `NULL` | reserved: jump to zero |
| B0(27) | `U` | `NULL` | reserved: jump to zero |
| B0(28) | `U` | `NULL` | reserved: jump to zero |
| B0(29) | `U` | `NULL` | reserved: jump to zero |
| B0(2A) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(2B) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(2C) | `U` | `NULL` | reserved: jump to zero |
| B0(2D) | `U` | `NULL` | reserved: jump to zero |
| B0(2E) | `U` | `NULL` | reserved: jump to zero |
| B0(2F) | `U` | `NULL` | reserved: jump to zero |
| B0(30) | `U` | `NULL` | reserved: jump to zero |
| B0(31) | `U` | `NULL` | reserved: jump to zero |
| B0(32) | `fileOpen` | `fileOpen` | implemented |
| B0(33) | `fileSeek` | `fileSeek` | implemented |
| B0(34) | `fileRead` | `fileRead` | implemented |
| B0(35) | `fileWrite` | `fileWrite` | implemented |
| B0(36) | `fileClose` | `fileClose` | implemented |
| B0(37) | `fileIoctl` | `fileIoctl` | implemented |
| B0(38) | `fileExit` | `fileExit` | implemented |
| B0(39) | `fileIsTty` | `fileIsTty` | implemented |
| B0(3A) | `fileGetc` | `fileGetc` | implemented |
| B0(3B) | `filePutc` | `filePutc` | implemented |
| B0(3C) | `ttyGetchar` | `ttyGetchar` | implemented |
| B0(3D) | `ttyPutchar` | `ttyPutchar` | implemented |
| B0(3E) | `ttyGets` | `ttyGets` | implemented |
| B0(3F) | `ttyPuts` | `ttyPuts` | implemented |
| B0(40) | `fileChdir` | `fileChdir` | implemented |
| B0(41) | `fileFormat` | `fileFormat` | implemented |
| B0(42) | `fileFirst` | `fileFirst` | implemented |
| B0(43) | `fileNext` | `fileNext` | implemented |
| B0(44) | `fileRename` | `fileRename` | implemented |
| B0(45) | `fileErase` | `fileErase` | implemented |
| B0(46) | `fileUndelete` | `fileUndelete` | implemented |
| B0(47) | `addDevice` | `addDevice` | implemented |
| B0(48) | `removeDevice` | `removeDevice` | implemented |
| B0(49) | `printDevices` | `printDevices` | implemented |
| B0(4A) | `initCard` | `initCard` | implemented |
| B0(4B) | `startCard` | `startCard` | implemented |
| B0(4C) | `stopCard` | `stopCard` | implemented |
| B0(4D) | `cardInfoInternal` | `cardInfoInternal` | implemented |
| B0(4E) | `cardWriteSector` | `cardWriteSector` | implemented |
| B0(4F) | `cardReadSector` | `cardReadSector` | implemented |
| B0(50) | `cardAllowNew` | `cardAllowNew` | implemented |
| B0(51) | `kanjiAddress` | `kanjiAddress` | implemented |
| B0(52) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(53) | `kanjiOffset` | `kanjiOffset` | implemented |
| B0(54) | `fileLastError` | `fileLastError` | implemented |
| B0(55) | `fileLastErrorOf` | `fileLastErrorOf` | implemented |
| B0(56) | `getC0Table` | `getC0Table` | implemented |
| B0(57) | `getB0Table` | `getB0Table` | implemented |
| B0(58) | `cardLastPort` | `cardLastPort` | implemented |
| B0(59) | `fileTest` | `fileTest` | implemented |
| B0(5A) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| B0(5B) | `changeClearPad` | `changeClearPad` | implemented |
| B0(5C) | `cardStatus` | `cardStatus` | implemented |
| B0(5D) | `cardWait` | `cardWait` | implemented |
| B0(5E) | `U` | `NULL` | reserved: jump to zero |
| B0(5F) | `U` | `NULL` | reserved: jump to zero |
| C0(00) | `enqueueTimers` | `enqueueTimers` | implemented |
| C0(01) | `enqueueSyscallHandler` | `enqueueSyscallHandler` | implemented |
| C0(02) | `sysEnqIntRP` | `sysEnqIntRP` | implemented |
| C0(03) | `sysDeqIntRP` | `sysDeqIntRP` | implemented |
| C0(04) | `freeEvent` | `freeEvent` | implemented |
| C0(05) | `freeThread` | `freeThread` | implemented |
| C0(06) | `exceptionHandler` | `exceptionHandler` | implemented |
| C0(07) | `installExceptionVector` | `installExceptionVector` | implemented |
| C0(08) | `kernelInitHeap` | `kernelInitHeap` | implemented |
| C0(09) | `U` | `biosInitVariables` | boot-only |
| C0(0A) | `setTimerAutoAck` | `setTimerAutoAck` | implemented |
| C0(0B) | `U` | `biosUnresolved` | fatal/unsupported FPU behavior |
| C0(0C) | `enqueueIrqHandler` | `enqueueIrqHandler` | implemented |
| C0(0D) | `setIrqAutoAck` | `setIrqAutoAck` | implemented |
| C0(0E) | `U` | `dummy` | zero return |
| C0(0F) | `U` | `dummy` | zero return |
| C0(10) | `U` | `dummy` | zero return |
| C0(11) | `U` | `dummy` | zero return |
| C0(12) | `setupFiles` | `setupFiles` | implemented |
| C0(13) | `reopenStdio` | `reopenStdio` | implemented |
| C0(14) | `U` | `dummy` | zero return |
| C0(15) | `U` | `cdevInput` | implemented |
| C0(16) | `cdevscan` | `cdevscan` | implemented |
| C0(17) | `U` | `circGet` | implemented |
| C0(18) | `U` | `circPut` | implemented |
| C0(19) | `ioAbort` | `ioAbort` | implemented |
| C0(1A) | `cardSetFindMode` | `cardSetFindMode` | implemented |
| C0(1B) | `installStdio` | `installStdio` | implemented |
| C0(1C) | `adjustA0Table` | `adjustA0Table` | implemented |
| C0(1D) | `cardGetFindMode` | `cardGetFindMode` | implemented |
| C0(1E) | `U` | `NULL` | reserved: jump to zero |
| C0(1F) | `U` | `NULL` | reserved: jump to zero |
