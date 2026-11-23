# eLecTra GUI - C + raylib + MuPDF
#   make            build ./electra-gui
#   make run        build and launch
#   make install    symlink electra-gui into ~/.local/bin
#   make test       headless checks for link parsing and progress tracking

CC      ?= cc
TARGET  := electra-gui
SRC     := $(wildcard src/*.c)
OBJ     := $(SRC:src/%.c=build/%.o)
UNAME_S := $(shell uname -s)

CFLAGS  += -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -MMD -MP

ifeq ($(UNAME_S),Darwin)
    BREW    := $(shell brew --prefix 2>/dev/null || echo /opt/homebrew)
    CFLAGS  += -I$(BREW)/include
    LDFLAGS += -L$(BREW)/lib
    LDLIBS  += -lraylib -lmupdf -framework Cocoa -framework IOKit -framework OpenGL -framework CoreVideo
else
    CFLAGS  += $(shell pkg-config --cflags raylib 2>/dev/null)
    LDLIBS  += $(shell pkg-config --libs raylib 2>/dev/null || echo -lraylib) -lmupdf -lmupdf-third -lm -lpthread -ldl
endif

$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

run: $(TARGET)
	./$(TARGET)

test: | build
	$(CC) $(CFLAGS) -o build/test_core tests/test_core.c src/links.c src/runner.c
	./build/test_core $(CURDIR)/tests/fake_electra.sh

install: $(TARGET)
	mkdir -p $(HOME)/.local/bin
	ln -sfn $(CURDIR)/$(TARGET) $(HOME)/.local/bin/$(TARGET)

clean:
	rm -rf build $(TARGET)

.PHONY: run test install clean

-include $(OBJ:.o=.d)
