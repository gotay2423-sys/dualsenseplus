# DualSensePlus+ Phase 0 build
#
# The Windows port of ps5-payload-dev ships win/bin/clang.exe together with a
# prospero-clang.cmd wrapper. That wrapper resolves `clang` from PATH, which
# lands on LLVM's own clang and injects a --sysroot built from
# "C:\Program Files\LLVM\bin/../../". The space splits the argument and the
# link fails with `cannot open Files\LLVM\bin/../../`. This Makefile therefore
# calls win/bin/clang.exe directly with the flag set the wrapper would have
# used, and never goes through PATH.
#
# Override the SDK location with:  make PS5_PAYLOAD_SDK=D:/path/to/sdk
# Use forward slashes, never backslashes.

PS5_PAYLOAD_SDK ?= C:/Users/gotay/ps5-payload-sdk

TARGET := out/dualsenseplus.elf

SRCS := src/main.c \
        src/dsplus_log.c \
        src/dsplus_notify.c \
        src/usb_ugen.c \
        src/ds5_hid.c \
        src/profile.c \
        src/transform.c \
        src/vpad.c \
        src/webui.c

HDRS := include/dsplus_config.h \
        include/dsplus_platform.h \
        include/dsplus_notify.h \
        include/usb_ugen.h \
        include/ds5_hid.h \
        include/profile.h \
        include/transform.h \
        include/vpad.h \
        include/webui.h \
        include/webui_html.h \
        include/webui_icon.h

CC := $(PS5_PAYLOAD_SDK)/win/bin/clang.exe

# The Windows SDK ships only bash wrappers for the LLVM tools, so the real
# strip lives in the bundled LLVM. Override if yours is elsewhere.
LLVM_BIN ?= C:/ps5llvm/bin

# Target triple, sysroot and the libc/kernel stub libraries belong to the
# "driver" group: clang warns that it never uses some of them itself and would
# otherwise drop them before the link line is assembled.
SYSROOT_FLAGS := --start-no-unused-arguments \
	-target x86_64-sie-ps5 \
	-isysroot "$(PS5_PAYLOAD_SDK)" \
	-isystem "$(PS5_PAYLOAD_SDK)/target/include" \
	-L "$(PS5_PAYLOAD_SDK)/target/lib" \
	-fno-stack-protector -fno-plt -femulated-tls \
	-lc -lkernel_web \
	--end-no-unused-arguments

# Sony's runtime stubs must come after the objects.
USER_LIBS := --start-no-unused-arguments \
	-lSceLibcInternal -lSceNet -lSceUserService \
	--end-no-unused-arguments

CFLAGS := -O2 -g -Wall -Wextra -Wno-unused-parameter -I include

# clang resolves its linker by name on PATH (the prospero driver looks for
# prospero-lld, which win/prospero-lld.exe satisfies), so the SDK's win
# directory must lead PATH for the compile step.
export PATH := $(PS5_PAYLOAD_SDK)/win;$(PATH)

# Output directory is created once; the order-only rule keeps it from making
# the ELF look stale on every build.
all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS) | out
	$(CC) $(SYSROOT_FLAGS) $(CFLAGS) -o $@ $(SRCS) $(USER_LIBS)

out:
	@-mkdir out

# cmd.exe needs backslashes for `del`; the compiler is happy with either.
WIN_TARGET := $(subst /,\,$(TARGET))

clean:
	@-del /q $(WIN_TARGET) 2>NUL
	@-del /q $(subst /,\,$(STRIPPED)) 2>NUL
	@-del /q $(subst /,\,$(WIN_EXE)) 2>NUL

# Optional smaller payload for sending. Kept beside the debug ELF instead of
# replacing it, because llvm-strip refuses to write over its own input.
STRIPPED := $(TARGET:.elf=.stripped.elf)

strip: $(TARGET)
	"$(LLVM_BIN)/llvm-strip.exe" --strip-all $(TARGET) -o $(STRIPPED)

# Native Windows PC Edition (LLVM Clang + Windows SDK, standard Win32 libs only).
WIN_CC     ?= "C:/Program Files/LLVM/bin/clang.exe"
WIN_EXE    := out/DualSensePlus.exe
WIN_SRCS   := src/main.c \
              src/dsplus_log.c \
              src/dsplus_notify.c \
              src/usb_winhid.c \
              src/ds5_hid.c \
              src/profile.c \
              src/transform.c \
              src/vpad_win.c \
              src/webui.c
WIN_CFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter -D_CRT_SECURE_NO_WARNINGS -D_CRT_NONSTDC_NO_DEPRECATE -I include
WIN_LIBS   := -lws2_32 -lhid -lsetupapi -lshell32 -lwinmm -luser32

win: $(WIN_EXE)

$(WIN_EXE): $(WIN_SRCS) $(HDRS) | out
	$(WIN_CC) $(WIN_CFLAGS) -o $@ $(WIN_SRCS) $(WIN_LIBS)

.PHONY: all clean strip win
