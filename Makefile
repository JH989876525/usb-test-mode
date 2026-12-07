# Copyright (c) 2026 innodisk Corp.
#
# This software is released under the MIT License.
# https://opensource.org/licenses/MIT

# --- Variables ---
TARGET       := usb-test-mode
PKG_CONFIG   ?= pkg-config

# Can be overridden by the caller (e.g. the Yocto recipe has no .git directory)
GIT_REVISION ?= $(shell git describe --always --dirty 2>/dev/null || echo unknown)

PREFIX       ?= /usr
BINDIR       ?= $(PREFIX)/bin
MANDIR       ?= $(PREFIX)/share/man

SRCS         := $(TARGET).c
OBJS         := $(SRCS:.c=.o)
DEPS         := $(OBJS:.o=.d)

# Flags: append (never override) so values from the environment
# (e.g. Yocto's CFLAGS/CPPFLAGS/LDFLAGS) are preserved.
CFLAGS       ?= -O2
CFLAGS       += -Wall -Wextra
CPPFLAGS     += $(shell $(PKG_CONFIG) --cflags libusb-1.0) -DGIT_REVISION=\"$(GIT_REVISION)\"
LDFLAGS      += $(shell $(PKG_CONFIG) --libs libusb-1.0)

# --- Rules ---

# The first target is the default when running 'make'
all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS)

# Pattern rule for object files (-MMD -MP tracks header dependencies)
%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

install: $(TARGET)
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -d $(DESTDIR)$(MANDIR)/man1
	install -m 0644 $(TARGET).1 $(DESTDIR)$(MANDIR)/man1/$(TARGET).1

clean:
	rm -f $(OBJS) $(DEPS) $(TARGET)

-include $(DEPS)

# --- Special Targets ---
.PHONY: all install clean
