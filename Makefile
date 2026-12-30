CFLAGS ?= -O2 -g -Wall -Wextra
CC     += -std=gnu17
PLUGINS = $(patsubst %,plugins/%.so,shader frag glsl video exec kwin)

all: livebg livebg-config $(PLUGINS)

livebg: PKGS = x11 xext xfixes xrandr egl gl
livebg: livebg.c livebg.h
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKGS)) -o $@ $< \
		$(shell pkg-config --libs $(PKGS)) -pthread -ldl

livebg-config: PKGS = libadwaita-1
livebg-config: livebg-config.c
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKGS)) -o $@ $< $(shell pkg-config --libs $(PKGS))

plugins/shader.so: PKGS = gl
plugins/video.so:  PKGS = egl gl libavformat libavcodec libavutil libswscale libdrm
plugins/exec.so:   PKGS = egl gl x11 wayland-server xkbcommon libdrm
plugins/kwin.so:   PKGS = gio-2.0

plugins/%.so: plugins/%.c livebg.h
	$(CC) $(CFLAGS) -D_GNU_SOURCE -fPIC -shared -Ibuild $(shell pkg-config --cflags $(PKGS)) \
		-o $@ $(filter %.c,$^) $(shell pkg-config --libs $(PKGS)) -pthread

# livebg picks the plugin named after the file's extension
plugins/frag.so plugins/glsl.so: plugins/shader.so
	ln -sf shader.so $@

PROTOS = $(patsubst %,build/%-protocol,xdg-shell viewporter linux-dmabuf-v1 \
                                       xdg-decoration-unstable-v1)
plugins/exec.so: $(PROTOS:=.c) $(PROTOS:=.h)

WP = $(shell pkg-config --variable=pkgdatadir wayland-protocols)
vpath %.xml $(addprefix $(WP)/,stable/xdg-shell stable/viewporter stable/linux-dmabuf \
                               unstable/xdg-decoration)

build/%-protocol.c: %.xml
	@mkdir -p build
	wayland-scanner private-code $< $@

build/%-protocol.h: %.xml
	@mkdir -p build
	wayland-scanner server-header $< $@

UUID = livebg@rickytrevor
EXTDIR = $(HOME)/.local/share/gnome-shell/extensions/$(UUID)

# Optional: keeps the wallpaper visible in the overview (Super key).
# Log out and in afterwards, then: gnome-extensions enable $(UUID)
install-extension:
	install -Dm644 -t $(EXTDIR) extension/metadata.json extension/extension.js

clean:
	rm -rf livebg livebg-config plugins/*.so build

.PHONY: all install-extension clean
