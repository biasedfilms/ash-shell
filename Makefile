.POSIX:

CC ?= cc
CFLAGS = -O2
CPPFLAGS =
LDFLAGS =
LDLIBS =
WARN = -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes
BUILD = build/default
BIN = ash-shell
PREFIX = /usr/local
BINDIR = $(PREFIX)/bin
MANDIR = $(PREFIX)/share/man/man1
DESTDIR =
PYTHON = python3
CLANG_FORMAT = clang-format
CLANG_TIDY = clang-tidy
FUZZ_CC = clang
FUZZ_RUNS = 30000
DEBUG_FLAGS = -O0 -g3
RELEASE_FLAGS = -O2 -DNDEBUG
SANITIZE_FLAGS = -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined
FEATURES = -D_XOPEN_SOURCE=700 -D_DARWIN_C_SOURCE

SRC = src/main.c src/util.c src/syntax.c src/expand.c src/execute.c \
      src/jobs.c src/builtins.c src/history.c src/editor.c src/complete.c src/prompt.c
OBJ = $(SRC:src/%.c=$(BUILD)/%.o)
DEPS = $(OBJ:.o=.d)
SYNTAX_SRC = src/syntax.c src/util.c

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(OBJ): src/ash.h Makefile

$(BUILD)/%.o: src/%.c
	mkdir -p $(BUILD)
	$(CC) $(FEATURES) $(CPPFLAGS) $(CFLAGS) $(WARN) -std=c17 -MMD -MP -c $< -o $@

-include $(DEPS)

debug:
	$(MAKE) BUILD=build/debug BIN=build/debug/ash-shell CFLAGS='$(DEBUG_FLAGS)' all

release:
	$(MAKE) BUILD=build/release BIN=build/release/ash-shell CFLAGS='$(RELEASE_FLAGS)' all

test: all unit
	$(PYTHON) -B tests/test_shell.py ./$(BIN)
	$(PYTHON) -B tests/test_pty.py ./$(BIN)

UNIT_OBJ = $(filter-out $(BUILD)/main.o,$(OBJ)) $(BUILD)/test_main.o
$(BUILD)/test_main.o: src/main.c src/ash.h Makefile
	mkdir -p $(BUILD)
	$(CC) $(FEATURES) $(CPPFLAGS) $(CFLAGS) $(WARN) -std=c17 -Dmain=ash_cli_main -c src/main.c -o $@

unit: $(UNIT_OBJ) src/ash.h tests/unit.c
	$(CC) $(FEATURES) $(CPPFLAGS) $(CFLAGS) $(WARN) -std=c17 -Isrc $(LDFLAGS) -o $(BUILD)/unit tests/unit.c $(UNIT_OBJ) $(LDLIBS)
	./$(BUILD)/unit

sanitize:
	$(MAKE) BUILD=build/sanitize BIN=build/sanitize/ash-shell CFLAGS='$(SANITIZE_FLAGS)' LDFLAGS='-fsanitize=address,undefined' test

lint:
	$(CLANG_FORMAT) --dry-run --Werror src/*.c src/*.h tests/*.c benchmarks/*.c

fuzz:
	mkdir -p $(BUILD)
	$(FUZZ_CC) $(FEATURES) $(CPPFLAGS) $(WARN) -std=c17 -g -O1 -DASH_STANDALONE_FUZZ -fsanitize=address,undefined -Isrc -o $(BUILD)/fuzz-syntax tests/fuzz_syntax.c $(SYNTAX_SRC)
	./$(BUILD)/fuzz-syntax $(FUZZ_RUNS)

fuzz-libfuzzer:
	mkdir -p $(BUILD)/fuzz-corpus
	$(FUZZ_CC) $(FEATURES) $(CPPFLAGS) $(WARN) -std=c17 -g -O1 -fsanitize=fuzzer,address,undefined -Isrc -o $(BUILD)/fuzz-syntax tests/fuzz_syntax.c $(SYNTAX_SRC)
	./$(BUILD)/fuzz-syntax -runs=$(FUZZ_RUNS) -max_len=8192 -timeout=5 -artifact_prefix=$(BUILD)/ $(BUILD)/fuzz-corpus

analyze:
	$(CLANG_TIDY) $(SRC) -- $(FEATURES) -std=c17 $(CPPFLAGS)

bench-build: release
	$(CC) $(FEATURES) $(CPPFLAGS) $(RELEASE_FLAGS) $(WARN) -std=c17 -Isrc $(LDFLAGS) -o build/release/bench-parse benchmarks/parse.c $(SYNTAX_SRC) $(LDLIBS)

bench: bench-build
	$(PYTHON) -B benchmarks/bench.py ./build/release/ash-shell ./build/release/bench-parse --cc "$(CC)" --flags "$(RELEASE_FLAGS)"

install: all
	mkdir -p "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(MANDIR)"
	install -m 755 "$(BIN)" "$(DESTDIR)$(BINDIR)/ash-shell"
	install -m 644 docs/ash-shell.1 "$(DESTDIR)$(MANDIR)/ash-shell.1"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/ash-shell" "$(DESTDIR)$(MANDIR)/ash-shell.1"

clean:
	rm -rf "$(BUILD)"
	rm -f "$(BIN)"

.PHONY: all debug release test unit sanitize lint analyze fuzz fuzz-libfuzzer bench-build bench install uninstall clean
