TOOLCHAIN ?= /Users/christianlyng/.gemini/antigravity/scratch/amiga-gcc/m68k-amigaos-gcc-16.2/bin
CC        := $(TOOLCHAIN)/m68k-amigaos-gcc
STRIP     := $(TOOLCHAIN)/m68k-amigaos-strip
LHA       := $(TOOLCHAIN)/lha

TARGET    := HDFMount
ICON      := $(TARGET).info
ARCHIVE   := $(TARGET).lha
BUILDDIR  := build

DEV_OBJS  := $(BUILDDIR)/hdfdev_entry.o $(BUILDDIR)/hdfdev.o
DEV_HUNK  := $(BUILDDIR)/hdfdev.hunk
DEV_BLOB  := $(BUILDDIR)/hdfdev_blob.h

APP_SRCS  := src/main.c src/hunk_loader.c src/hdf_inspect.c src/mounter.c src/gui.c src/cli.c
APP_OBJS  := $(patsubst src/%.c,$(BUILDDIR)/%.o,$(APP_SRCS))

DEV_CFLAGS := -m68000 -O2 -Wall -Wextra -fno-builtin -Isrc
APP_CFLAGS := -m68000 -O2 -noixemul -Wall -Wextra -Isrc -I$(BUILDDIR)
APP_LDFLAGS:= -m68000 -noixemul -s

.PHONY: all clean icon lha test

all: $(TARGET) $(ICON) $(ARCHIVE)

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

# Stage 1: Standalone resident hdfmount.device Hunk image (hdfdev_entry.o MUST be first)
$(BUILDDIR)/hdfdev_entry.o: src/hdfdev_entry.S | $(BUILDDIR)
	$(CC) -m68000 -c -o $@ $<

$(BUILDDIR)/hdfdev.o: src/hdfdev.c src/hdfdev.h | $(BUILDDIR)
	$(CC) $(DEV_CFLAGS) -c -o $@ $<

$(DEV_HUNK): $(DEV_OBJS)
	$(CC) -m68000 -nostartfiles -nodefaultlibs -s -o $@ $(DEV_OBJS) -lgcc

$(DEV_BLOB): $(DEV_HUNK) tools/bin2c.py
	python3 tools/bin2c.py $(DEV_HUNK) $(DEV_BLOB) g_hdfdev_blob

# Stage 2: Main HDFMount AmigaOS executable
$(BUILDDIR)/hunk_loader.o: src/hunk_loader.c src/hunk_loader.h src/hdfdev.h $(DEV_BLOB) | $(BUILDDIR)
	$(CC) $(APP_CFLAGS) -c -o $@ $<

$(BUILDDIR)/%.o: src/%.c | $(BUILDDIR)
	$(CC) $(APP_CFLAGS) -c -o $@ $<

$(TARGET): $(APP_OBJS)
	$(CC) $(APP_LDFLAGS) -o $@ $(APP_OBJS) -lamiga

$(ICON): tools/make_icon.py
	python3 tools/make_icon.py $(ICON)

icon: $(ICON)

$(ARCHIVE): $(TARGET) $(ICON)
	$(LHA) co5g1 --ignore-mac-files $(ARCHIVE) $(TARGET) $(ICON)

lha: $(ARCHIVE)

$(BUILDDIR)/test_driver_io: tools/test_driver_io.c $(BUILDDIR)/hunk_loader.o $(BUILDDIR)/hdf_inspect.o | $(BUILDDIR)
	$(CC) $(APP_CFLAGS) -o $@ tools/test_driver_io.c $(BUILDDIR)/hunk_loader.o $(BUILDDIR)/hdf_inspect.o -lamiga

test: all $(BUILDDIR)/test_driver_io
	python3 tools/test_hdfmount.py

clean:
	rm -rf $(BUILDDIR) $(TARGET) $(ICON) $(ARCHIVE)
