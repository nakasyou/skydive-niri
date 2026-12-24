CC ?= cc
PKGS = gio-unix-2.0 json-c libpipewire-0.3 libei-1.0 libdrm libudev libsystemd wayland-client xkbcommon x11 xext xtst xrandr x264 libswscale libavutil
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -pthread -Wall -Wextra -Wno-unused-parameter -Werror=implicit-function-declaration -MMD -MP
CPPFLAGS += -D_GNU_SOURCE -Ibuild $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lm -pthread
ifneq ($(shell pkg-config --atleast-version=1.6 libei-1.0 && echo yes),)
CPPFLAGS += -DHAVE_EI_TEXT
endif
PROTOS := $(patsubst protocols/%.xml,build/%,$(wildcard protocols/*.xml))
OBJECTS := $(patsubst %.c,build/%.o,$(wildcard *.c)) $(addsuffix -protocol.o,$(PROTOS))

.SECONDARY:
skydive-native: $(OBJECTS)
	$(CC) $^ $(LDFLAGS) $(LDLIBS) -o $@
build:
	mkdir -p build
build/%.h: protocols/%.xml | build
	wayland-scanner client-header $< $@
build/%-protocol.c: protocols/%.xml | build
	wayland-scanner private-code $< $@
build/%-protocol.o: build/%-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
build/wayland.o: $(addsuffix .h,$(PROTOS))
build/%.o: %.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
-include $(OBJECTS:.o=.d)

.PHONY: test-capture
test-capture: build/capture-test
	./build/capture-test
build/capture-test: ../../testing/capture.c build/capture.o | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -Wl,--wrap=write,--wrap=g_free $(LDFLAGS) $(LDLIBS) -o $@
