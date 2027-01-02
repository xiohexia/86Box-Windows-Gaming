# 86BoxGuest.exe — Lightweight Win95 / Win98 / WinME / Win2000 / WinXP Guest Agent
# Provides two-way clipboard sync, drag-and-drop / SendTo file outbox, host->guest
# inbox, and active foreground game reporting for 86Box Discord Rich Presence.

CC      ?= i686-w64-mingw32-gcc
OBJDUMP ?= objdump

CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror \
          -I../../src/include \
          -march=i586 -mno-mmx -mno-sse -mno-sse2 -mfpmath=387 \
          -fno-stack-protector -fno-ident -fno-asynchronous-unwind-tables \
          -fno-tree-loop-distribute-patterns -fno-builtin \
          -ffunction-sections -fdata-sections -mpreferred-stack-boundary=2 \
          -DWIN32_LEAN_AND_MEAN -D_WIN32_WINNT=0x0400 -DWINVER=0x0400

LDFLAGS := -nostdlib -Wl,--subsystem,windows:4.0 -Wl,-e,_guest_entry \
           -Wl,--gc-sections -Wl,--strip-all -s

LIBS := -lkernel32 -luser32 -lgdi32 -lshell32 -lcomdlg32 -ladvapi32 -lole32 -luuid -lgcc

OUT := build/86BoxGuest.exe

.PHONY: all clean audit

all: $(OUT)

$(OUT): 86box_guest.c ../../src/include/86box/guest_bridge_proto.h
	@mkdir -p build
	$(CC) $(CFLAGS) 86box_guest.c -o $@ $(LDFLAGS) $(LIBS)

audit: $(OUT)
	$(OBJDUMP) -p $(OUT) | grep -E "Subsystem|DLL Name:"

clean:
	rm -rf build
