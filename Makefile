CC ?= gcc
PREFIX ?= /usr
CFLAGS ?= -O2 -Wall -Wextra -Werror
LDLIBS := -lsystemd

TARGET := omarchy-session-launch

SYSTEMD_DROPINS := \
	wayland-wm@hyprland.desktop.service.d/50-omarchy-session-launch.conf \
	wayland-wm-env@hyprland.desktop.service.d/50-omarchy-session-launch.conf \
	wayland-session-waitenv.service.d/50-omarchy-session-launch.conf \
	app-@autostart.service.d/slice-tweak.conf \
	app-flatpak-.scope.d/order-tweak.conf \
	plasma-xdg-desktop-portal-kde.service.d/order-tweak.conf

.PHONY: all clean install

all: $(TARGET)

$(TARGET): omarchy-session-launch.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: $(TARGET)
	install -Dm755 $(TARGET) "$(DESTDIR)$(PREFIX)/bin/$(TARGET)"
	for f in $(SYSTEMD_DROPINS); do \
		install -Dm644 "systemd/user/$$f" "$(DESTDIR)$(PREFIX)/lib/systemd/user/$$f"; \
	done

clean:
	rm -f $(TARGET)
