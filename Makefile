CC ?= gcc
PREFIX ?= /usr
CFLAGS ?= -O2 -Wall -Wextra -Werror
LDLIBS := -lsystemd

TARGET := omarchy-session-launch

.PHONY: all clean install

all: $(TARGET)

$(TARGET): omarchy-session-launch.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: $(TARGET)
	install -Dm755 $(TARGET) "$(DESTDIR)$(PREFIX)/bin/$(TARGET)"

clean:
	rm -f $(TARGET)
