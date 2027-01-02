# eLecTra GUI - C + raylib + MuPDF + FFmpeg
#   make                 build ./electra-gui
#   make run             build and launch
#   make install         symlink electra-gui into ~/.local/bin
#   make app             build/eLecTra.app (macOS), ad-hoc signed
#   make release         build/dist: the self-contained app as a .dmg, for a GitHub release
#   make install-app     ...and copy it into ~/Applications
#
# Tests
#   make test            headless unit tests (links, runner, script language, video decoder)
#   make test-asan       the same under AddressSanitizer + UndefinedBehaviorSanitizer
#   make test-tsan       the same under ThreadSanitizer
#   make test-all        all of the above
#   make test-stream     streaming through network faults (hangs, slow patches, expired links), ~1 min
#   make test-stream-tsan  the same under ThreadSanitizer
#   make test-update     the installer finding, downloading and replacing versions
#   make test-gui        scripted end-to-end run of the real app (needs a display)
#   make test-gui-asan   the end-to-end run with an ASan+UBSan build of the app
#   make test-gui-tsan   the end-to-end run with a TSan build of the app

CC      ?= cc
TARGET  := electra-gui
UNAME_S := $(shell uname -s)
SRC     := $(wildcard src/*.c)
ifeq ($(UNAME_S),Darwin)
    SRC += $(wildcard src/*.m)   # Objective-C: WebKit (web_mac.m)
endif
OBJ     := $(patsubst src/%,build/%.o,$(basename $(SRC)))

WARN    := -Wall -Wextra -Wno-unused-parameter
CFLAGS  += -std=gnu11 -O2 $(WARN) -MMD -MP
FFLIBS  := -lavformat -lavfilter -lavcodec -lavutil -lswscale -lswresample

ifeq ($(UNAME_S),Darwin)
    BREW     := $(shell brew --prefix 2>/dev/null || echo /opt/homebrew)
    INCLUDES := -I$(BREW)/include
    LDFLAGS  += -L$(BREW)/lib
    LDLIBS   += -lraylib -lmupdf $(FFLIBS) -framework Cocoa -framework IOKit -framework OpenGL -framework CoreVideo -framework WebKit
else
    INCLUDES := $(shell pkg-config --cflags raylib libavformat 2>/dev/null)
    LDLIBS   += $(shell pkg-config --libs raylib 2>/dev/null || echo -lraylib) -lmupdf -lmupdf-third $(FFLIBS) -lm -lpthread -ldl
endif
CFLAGS += $(INCLUDES)

SAN_asan := -fsanitize=address,undefined -fno-sanitize-recover=undefined
SAN_tsan := -fsanitize=thread
SAN_ENV  := ASAN_OPTIONS=halt_on_error=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1

$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/%.o: src/%.m | build
	$(CC) $(filter-out -std=gnu11,$(CFLAGS)) -fobjc-arc -c -o $@ $<

build build/asan build/tsan:
	mkdir -p $@

run: $(TARGET)
	./$(TARGET)

install: $(TARGET)
	mkdir -p $(HOME)/.local/bin
	ln -sfn $(CURDIR)/$(TARGET) $(HOME)/.local/bin/$(TARGET)

# ---------------------------------------------------------------- macOS app bundle
# The bundle links Homebrew's raylib, MuPDF and FFmpeg where they are installed (it runs on a Mac
# that has them), and finds electra through the user's login shell, as the bare binary does.
# Every file is written over in place, so a rebuild needs no cleaning.

APP       := build/eLecTra.app
BUNDLE_ID ?= org.electra.gui
# the latest release's number (packaging/release.sh gives the new one)
VERSION   ?= $(shell git describe --tags --abbrev=0 2>/dev/null | sed 's/^v//' | grep . || echo 0.0.0)
ICONSET   := build/eLecTra.iconset

# What a GitHub release offers (packaging/release.sh): a self-contained app in a disk image
release:
	packaging/release.sh

app: $(TARGET) packaging/Info.plist
	mkdir -p $(APP)/Contents/MacOS $(APP)/Contents/Resources $(ICONSET)
	cp $(TARGET) $(APP)/Contents/MacOS/.new && mv -f $(APP)/Contents/MacOS/.new $(APP)/Contents/MacOS/$(TARGET)   # a running copy keeps its own
	sed -e 's/@BUNDLE_ID@/$(BUNDLE_ID)/' -e 's/@VERSION@/$(VERSION)/' \
	    -e "s/@MIN_MACOS@/$$(otool -l $(TARGET) | awk '/minos/ { print $$2; exit }')/" packaging/Info.plist > $(APP)/Contents/Info.plist
	plutil -lint -s $(APP)/Contents/Info.plist
	./$(TARGET) --export-icon build/icon_1024.png
	for s in 16 32 128 256 512; do \
	    sips -z $$s $$s build/icon_1024.png --out $(ICONSET)/icon_$${s}x$${s}.png >/dev/null; \
	    sips -z $$((s * 2)) $$((s * 2)) build/icon_1024.png --out $(ICONSET)/icon_$${s}x$${s}@2x.png >/dev/null; \
	done
	iconutil -c icns -o $(APP)/Contents/Resources/eLecTra.icns $(ICONSET)
	codesign --force --sign - $(APP)
	@echo "built $(APP)"

# ditto copies the bundle over an older one
install-app: app
	mkdir -p $(HOME)/Applications
	ditto $(APP) $(HOME)/Applications/eLecTra.app
	@echo "installed $(HOME)/Applications/eLecTra.app"

# ---------------------------------------------------------------- sanitizer builds of the app

define san_app
build/$(1)/%.o: src/%.c | build/$(1)
	$$(CC) -std=gnu11 -g -O1 -fno-omit-frame-pointer $$(WARN) $$(INCLUDES) $$(SAN_$(1)) -MMD -MP -c -o $$@ $$<
build/$(1)/%.o: src/%.m | build/$(1)
	$$(CC) -g -O1 -fno-omit-frame-pointer -fobjc-arc $$(WARN) $$(INCLUDES) $$(SAN_$(1)) -MMD -MP -c -o $$@ $$<
$(TARGET)-$(1): $$(patsubst src/%,build/$(1)/%.o,$$(basename $$(SRC)))
	$$(CC) $$(LDFLAGS) $$(SAN_$(1)) -o $$@ $$^ $$(LDLIBS)
-include $$(patsubst src/%,build/$(1)/%.d,$$(basename $$(SRC)))
endef
$(eval $(call san_app,asan))
$(eval $(call san_app,tsan))

# ---------------------------------------------------------------- unit tests

TEST_CFLAGS := -std=gnu11 -g -O1 -fno-omit-frame-pointer $(WARN) $(INCLUDES)
CORE_SRC    := tests/test_core.c src/config.c src/links.c src/runner.c src/script.c src/resample.c
VDEC_SRC    := tests/test_vdec.c src/vdec.c
TEST_VIDEO  := build/test_video.mp4
# video stored ~1 s ahead of its audio in the file, like real lecture recordings
TEST_AHEAD  := build/test_video_ahead.mp4
# a quiet tone in half of every second, over a hiss
TEST_VOICE  := build/test_voice.mp4
STREAM_SRC  := tests/test_stream.c src/vdec.c
THUMB_SRC   := tests/test_thumb.c src/vthumb.c src/vdec.c
# a 40 s lecture at about 60 kB/s, its index first (as Webex serves recordings), for test-stream
TEST_LECTURE := build/test_lecture.mp4

define unit_tests
build/test_core$(1): $(CORE_SRC) $(wildcard src/*.h) | build
	$$(CC) $$(TEST_CFLAGS) $(2) -o $$@ $(CORE_SRC) $$(LDFLAGS)
build/test_vdec$(1): $(VDEC_SRC) src/vdec.h | build
	$$(CC) $$(TEST_CFLAGS) $(2) -o $$@ $(VDEC_SRC) $$(LDFLAGS) $$(FFLIBS)
build/test_stream$(1): $(STREAM_SRC) src/vdec.h | build
	$$(CC) $$(TEST_CFLAGS) $(2) -o $$@ $(STREAM_SRC) $$(LDFLAGS) $$(FFLIBS)
build/test_thumb$(1): $(THUMB_SRC) src/vdec.h src/vthumb.h src/vsource.h | build
	$$(CC) $$(TEST_CFLAGS) $(2) -o $$@ $(THUMB_SRC) $$(LDFLAGS) $$(FFLIBS)
endef
$(eval $(call unit_tests,,))
$(eval $(call unit_tests,_asan,$(SAN_asan)))
$(eval $(call unit_tests,_tsan,$(SAN_tsan)))

$(TEST_VIDEO): | build
	ffmpeg -v error -y -f lavfi -i testsrc2=size=320x240:rate=25 -f lavfi -i sine=frequency=440:sample_rate=44100 \
	    -t 4 -c:v libx264 -g 25 -pix_fmt yuv420p -c:a aac -shortest $@

$(TEST_LECTURE): | build
	ffmpeg -v error -y -f lavfi -i testsrc2=size=640x360:rate=25 -f lavfi -i sine=frequency=440:sample_rate=48000 \
	    -t 40 -c:v libx264 -b:v 400k -maxrate 500k -bufsize 1000k -g 50 -pix_fmt yuv420p -c:a aac -b:a 64k \
	    -movflags +faststart -shortest $@

$(TEST_VOICE): | build
	ffmpeg -v error -y -f lavfi -i testsrc2=size=160x120:rate=10 -f lavfi \
	    -i "aevalsrc='0.08*sin(2*PI*440*t)*(1+0.5*sin(2*PI*5*t))*lt(mod(t,1),0.5)+0.01*(random(0)-0.5)':s=48000" \
	    -t 10 -c:v libx264 -g 10 -pix_fmt yuv420p -c:a aac -b:a 192k -shortest $@

$(TEST_AHEAD): | build
	ffmpeg -v error -y -f lavfi -i testsrc2=size=320x240:rate=25 -f lavfi -i sine=frequency=440:sample_rate=32000 \
	    -t 4 -c:v libx264 -g 100 -pix_fmt yuv420p -c:a aac -shortest -chunk_duration 1000000 $@

test: build/test_core build/test_vdec $(TEST_VIDEO) $(TEST_AHEAD) $(TEST_VOICE)
	./build/test_core $(CURDIR)/tests/fake_electra.sh
	./build/test_vdec $(TEST_VIDEO) $(TEST_AHEAD) $(TEST_VOICE)

test-asan: build/test_core_asan build/test_vdec_asan $(TEST_VIDEO) $(TEST_AHEAD) $(TEST_VOICE)
	$(SAN_ENV) ./build/test_core_asan $(CURDIR)/tests/fake_electra.sh
	$(SAN_ENV) ./build/test_vdec_asan $(TEST_VIDEO) $(TEST_AHEAD) $(TEST_VOICE)

test-tsan: build/test_core_tsan build/test_vdec_tsan $(TEST_VIDEO) $(TEST_AHEAD) $(TEST_VOICE)
	$(SAN_ENV) ./build/test_core_tsan $(CURDIR)/tests/fake_electra.sh
	$(SAN_ENV) ./build/test_vdec_tsan $(TEST_VIDEO) $(TEST_AHEAD) $(TEST_VOICE)

test-stream: build/test_stream build/test_thumb $(TEST_LECTURE)
	tests/stream_tests.sh ./build/test_stream $(TEST_LECTURE) ./build/test_thumb

test-stream-tsan: build/test_stream_tsan build/test_thumb_tsan $(TEST_LECTURE)
	$(SAN_ENV) tests/stream_tests.sh ./build/test_stream_tsan $(TEST_LECTURE) ./build/test_thumb_tsan

test-all: test test-asan test-tsan

# ---------------------------------------------------------------- end-to-end GUI tests

FIXTURES := build/fixtures/.stamp

$(FIXTURES): tests/make_fixtures.sh | build
	tests/make_fixtures.sh $(CURDIR)/build/fixtures
	touch $@

# The app runs inside build/fixtures with its own config dir, so your settings are untouched
define gui_test
	cd build/fixtures && rm -rf out out2 out3 config materials tmp && mkdir tmp && $(SAN_ENV) TMPDIR=$(CURDIR)/build/fixtures/tmp XDG_CONFIG_HOME=$(CURDIR)/build/fixtures/config \
	    ELECTRA_FAKE_POLIMI=$(CURDIR)/build/fixtures/polimi ELECTRA_MATERIALS_DIR=$(CURDIR)/build/fixtures/materials \
	    $(CURDIR)/$(1) --script $(CURDIR)/tests/gui_smoke.ectl
	grep -qx "Temi d'esame/2025-06-12.pdf" "build/fixtures/materials/Artificial Neural Networks and Deep Learning/.slides_ignore"
	@echo "screenshots: build/fixtures/shot_*.png"
endef

# The first use of a release: its one-time download (tests/fake_bundled.sh stands in for it)
test-setup: $(TARGET) $(FIXTURES)
	d=$$(mktemp -d) && cd build/fixtures && TMPDIR=$$d XDG_CONFIG_HOME=$$d ELECTRA_BUNDLED=$(CURDIR)/tests/fake_bundled.sh \
	    $(CURDIR)/$(TARGET) --script $(CURDIR)/tests/setup.ectl

# The installer's updates, with small stand-in apps
test-update:
	tests/update_tests.sh

# The update card, and settings of 1.0.0 that send notes to the temporary folder
test-update-gui: $(TARGET) $(FIXTURES)
	d=$$(mktemp -d) && mkdir $$d/eLecTra && \
	    printf 'course=Old Course\noutput=%s/eLecTra-%s/Notes\n' $$d $$(id -u) > $$d/eLecTra/gui.conf && \
	    cd build/fixtures && TMPDIR=$$d XDG_CONFIG_HOME=$$d ELECTRA_INSTALLER=$(CURDIR)/tests/fake_installer.sh \
	    ELECTRA_MATERIALS_DIR=$(CURDIR)/build/fixtures/materials $(CURDIR)/$(TARGET) --script $(CURDIR)/tests/update.ectl && \
	    for i in 1 2 3 4 5 6 7 8 9 10; do [ -f $$d/replaced ] && break; sleep 0.3; done && [ -f $$d/replaced ] && echo "update: replaced on quitting"

# A stream that breaks and needs a sign-in to go on
test-signin: $(TARGET) $(FIXTURES) $(TEST_LECTURE)
	tests/signin_test.sh ./$(TARGET) $(TEST_LECTURE) build/fixtures

# Quitting and starting again: what was open is back
test-session: $(TARGET) $(FIXTURES)
	tests/session_test.sh ./$(TARGET) build/fixtures

# Two tabs side by side
test-split: $(TARGET) $(FIXTURES)
	d=$$(mktemp -d) && cd build/fixtures && TMPDIR=$$d XDG_CONFIG_HOME=$$d $(CURDIR)/$(TARGET) --script $(CURDIR)/tests/split.ectl

# Links to files that are not on this Mac
test-remote: $(TARGET) $(FIXTURES)
	d=$$(mktemp -d) && cd build/fixtures && TMPDIR=$$d XDG_CONFIG_HOME=$$d ELECTRA_FAKE_POLIMI=$(CURDIR)/build/fixtures/polimi \
	    ELECTRA_MATERIALS_DIR=$$d/materials $(CURDIR)/$(TARGET) --script $(CURDIR)/tests/remote.ectl

# The university's session ending
test-reauth: $(TARGET) $(FIXTURES)
	tests/reauth_test.sh ./$(TARGET) build/fixtures

# PDFs replaced while they are open
test-reload: $(TARGET) $(FIXTURES)
	tests/reload_test.sh ./$(TARGET) build/fixtures

# A course's own tabs, and stopping downloads
test-groups: $(TARGET) $(FIXTURES)
	d=$$(mktemp -d) && cd build/fixtures && TMPDIR=$$d XDG_CONFIG_HOME=$$d ELECTRA_FAKE_POLIMI=$(CURDIR)/build/fixtures/polimi \
	    ELECTRA_MATERIALS_DIR=$$d/materials $(CURDIR)/$(TARGET) --script $(CURDIR)/tests/groups.ectl

# Clicks above scrolled lists
test-lists: $(TARGET) $(FIXTURES)
	d=$$(mktemp -d) && cd build/fixtures && TMPDIR=$$d XDG_CONFIG_HOME=$$d ELECTRA_FAKE_POLIMI=$(CURDIR)/build/fixtures/polimi \
	    ELECTRA_MATERIALS_DIR=$$d/materials $(CURDIR)/$(TARGET) --script $(CURDIR)/tests/lists.ectl

test-gui: $(TARGET) $(FIXTURES) test-setup test-update-gui test-signin test-session test-split test-lists test-groups test-reload test-reauth test-remote
	$(call gui_test,$(TARGET))

test-gui-asan: $(TARGET)-asan $(FIXTURES)
	$(call gui_test,$(TARGET)-asan)

test-gui-tsan: $(TARGET)-tsan $(FIXTURES)
	$(call gui_test,$(TARGET)-tsan)

clean:
	rm -rf build $(TARGET) $(TARGET)-asan $(TARGET)-tsan

.PHONY: run install app release install-app test test-asan test-tsan test-stream test-stream-tsan test-all test-setup test-update test-update-gui test-signin test-session test-split test-lists test-groups test-reload test-reauth test-remote test-gui test-gui-asan test-gui-tsan clean

-include $(OBJ:.o=.d)
