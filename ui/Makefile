CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c99
LDFLAGS ?=

all: cleanframe-ui

cleanframe-ui: cleanframe-ui.c
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

self-test: cleanframe-ui
	./cleanframe-ui --self-test

# Explicit opt-in; the normal image and simulation binary remain the default.
# Optional Linux control sources can provide the weak live-view callbacks.
CONTROL_SOURCES ?=
cleanframe-ui-v4l2: cleanframe-ui.c capture-v4l2.c capture-v4l2.h display-drm.c display-drm.h $(CONTROL_SOURCES)
	$(CC) $(CFLAGS) -DCLEANFRAME_V4L2 -DCLEANFRAME_DRM cleanframe-ui.c capture-v4l2.c display-drm.c $(CONTROL_SOURCES) $(LDFLAGS) -o $@

capture-tests: capture-tests.c capture-v4l2.c capture-v4l2.h
	$(CC) $(CFLAGS) capture-tests.c capture-v4l2.c $(LDFLAGS) -o $@

capture-self-test: capture-tests
	./capture-tests

lifecycle-tests: lifecycle-tests.c cleanframe-ui.c capture-v4l2.h
	$(CC) $(CFLAGS) lifecycle-tests.c $(LDFLAGS) -o $@

lifecycle-self-test: lifecycle-tests
	./lifecycle-tests

.PHONY: all self-test capture-self-test lifecycle-self-test
