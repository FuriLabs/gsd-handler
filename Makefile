CC = gcc

CFLAGS = $(shell pkg-config --cflags gio-2.0 alsa libandroid-properties) -Iinclude
LDFLAGS = $(shell pkg-config --libs gio-2.0 alsa libandroid-properties)

SOURCES = src/gsd-handler.c src/alsa.c src/logind.c
TARGET = gsd-handler

PREFIX ?= /usr

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(SOURCES)
	$(CC) $(CFLAGS) $^ $(LDFLAGS) -o $@

install: all
	install -d $(DESTDIR)$(PREFIX)/libexec/
	install -m 0755 $(TARGET) $(DESTDIR)$(PREFIX)/libexec/
	install -d $(DESTDIR)$(PREFIX)/lib/systemd/user/
	install -m 0644 data/gsd-handler.service $(DESTDIR)$(PREFIX)/lib/systemd/user/gsd-handler.service

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/libexec/$(TARGET)
	rm -f $(DESTDIR)$(PREFIX)/lib/systemd/user/gsd-handler.service

clean:
	rm -f $(TARGET)
