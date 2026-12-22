# arqPSX's open BIOS, built with a MIPS (R3000) cross compiler: ./build.sh runs this in a container.
.DEFAULT_GOAL := arq_psx-bios.bin
CC = mipsel-linux-gnu-gcc
OBJCOPY = mipsel-linux-gnu-objcopy
CFLAGS = -march=r3000 -mtune=r3000 -msoft-float -mno-abicalls -fno-pic -G0 -mno-gpopt -mlong-calls -Os -std=gnu11 -ffreestanding -fno-pie \
	-fno-builtin -fno-stack-protector -fno-strict-aliasing -fno-delete-null-pointer-checks -Wall -Wextra -Wno-unused-parameter
SOURCES = start.S kernel.c libc.c xprintf.c compatibility.c file.c cdasync.c cdrom.c sio.c card.c exec.c gpu.c shell.c boot.c intro.c patches.c kanji.c font.S exception.c
OBJECTS = $(patsubst %,out/%.o,$(SOURCES))

# Compiler flags and RAM/ROM section placement are part of every object.
$(OBJECTS): Makefile

arq_psx-bios.bin: out/bios.elf
	$(OBJCOPY) -O binary --gap-fill 0 $< $@
	truncate -s 524288 $@
	@echo "kernel ends at $$(mipsel-linux-gnu-nm out/bios.elf | grep ' __bss_end$$' | cut -c1-8) (limit 0000df80)"

out/bios.elf: $(OBJECTS) bios.ld
	$(CC) $(CFLAGS) -static -no-pie -nostdlib -Wl,--build-id=none -T bios.ld -o $@ $(OBJECTS) -lgcc

out/start.S.o: NOTICE

out/font.S.o: font.S font/font1.raw font/font2.raw
	@mkdir -p out
	$(CC) $(CFLAGS) -c $< -o $@

out/%.o: % kernel.h
	@mkdir -p out
	$(CC) $(CFLAGS) -c $< -o $@

# Booting runs once, from the ROM (calling the kernel in RAM from there)
out/boot.c.o: boot.c kernel.h
	@mkdir -p out
	$(CC) $(CFLAGS) -mlong-calls -c $< -o $@.tmp
	$(OBJCOPY) --rename-section .text=.romtext.boot --rename-section .rodata=.romdata.boot --rename-section .rodata.str1.4=.romdata.str $@.tmp $@

out/intro.c.o: intro.c intro/data.h kernel.h
	@mkdir -p out
	$(CC) $(CFLAGS) -mlong-calls -c $< -o $@.tmp
	$(OBJCOPY) --rename-section .text=.romtext.intro --rename-section .rodata=.romdata.intro $@.tmp $@

clean:
	rm -f out/*.o out/bios.elf arq_psx-bios.bin

# API compatibility and device implementations need no writable code.
out/xprintf.c.o out/shell.c.o out/compatibility.c.o out/cdasync.c.o out/cdrom.c.o out/file.c.o out/card.c.o: out/%.o: % kernel.h
	@mkdir -p out
	$(CC) $(CFLAGS) -c $< -o $@.tmp
	$(OBJCOPY) --rename-section .text=.romtext.services --rename-section .rodata=.romdata.services --rename-section .rodata.str1.4=.romdata.services.str $@.tmp $@

out/shell.c.o: shell-font.h

# At the ROM's end (bios.ld)
out/exception.c.o: exception.c kernel.h
	@mkdir -p out
	$(CC) $(CFLAGS) -c $< -o $@.tmp
	$(OBJCOPY) --rename-section .text=.romlate $@.tmp $@
