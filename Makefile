CC ?= cc

CFLAGS ?= -O2
WARNFLAGS := -std=c99 -Wall -Wextra -Wpedantic
LDFLAGS ?=

BIN := quill
SRC := quill.c

.PHONY: all run debug clean

all: $(BIN)

$(BIN): $(SRC)
	$(CC) $(WARNFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $<

run: $(BIN)
	./$(BIN)

# Development build with address and undefined-behaviour sanitizers.
debug:
	$(MAKE) clean
	$(MAKE) CFLAGS="-O0 -g -fsanitize=address,undefined -fno-omit-frame-pointer" all

clean:
	rm -f $(BIN)
