# ── glyph-extractor Makefile ──────────────────────────────────────
# Build: mingw32-make
# Clean: mingw32-make clean

CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -std=c99
LDFLAGS = -lm
TARGET  = glyph-extractor.exe
SRC     = main.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC) stb_truetype.h
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

clean:
	-del /Q $(TARGET) 2>NUL:
