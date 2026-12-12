.DEFAULT_GOAL := help

# Self-documenting help: every target with a `## comment` shows up here.
help: ## show this help
	@awk 'BEGIN{FS=":.*##"; print "Usage: make <target>\n\nTargets:"} \
	  /^[a-zA-Z0-9_-]+:.*##/{printf "  %-10s %s\n", $$1, $$2}' $(MAKEFILE_LIST)

CC ?= cc
CFLAGS ?= -O3 -flto -DNDEBUG
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += $(shell pkg-config --cflags libcurl 2>/dev/null)
LDLIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)
# terminfo (ncurses' database) for terminal capabilities, not full curses:
# chat owns the transcript, so it must not call initscr().
TERMLIBS := $(shell pkg-config --libs ncursesw 2>/dev/null || echo -ltinfo)
LDLIBS += $(TERMLIBS)

SRC := chat.c $(wildcard src/*.c)
OBJ := $(SRC:.c=.o)
DEPS := -MMD -MP

# Incremental: one object per module, so an edit rebuilds only its own file.
chat: $(OBJ) ## build the incremental chat binary (default build)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) $(DEPS) $(CPPFLAGS) -c -o $@ $<

# One-shot builds for the two variants where per-object caching does not matter.
# -march=native: faster, but the binary only runs on this CPU family.
native: $(SRC) ## one-shot -march=native build (this CPU only)
	$(CC) $(CFLAGS) -march=native $(CPPFLAGS) -o chat $(SRC) $(LDLIBS)

debug: $(SRC) ## one-shot ASAN/UBSAN build (chat-debug)
	$(CC) -g -O1 -fsanitize=address,undefined -Wall -Wextra \
	  -Wno-unused-parameter $(CPPFLAGS) -o chat-debug $(SRC) $(LDLIBS)

test: tests/test.c $(filter-out chat.o,$(OBJ)) ## build and run the unit suite
	$(CC) -O1 -g -w $(CPPFLAGS) -o tests/test tests/test.c \
	  $(filter-out chat.o,$(OBJ)) $(LDLIBS)
	./tests/test

# Same suite under ASAN/UBSAN: turns a silent leak (e.g. a tool-arg buffer not
# freed on the refusal path) into a test failure.
test-asan: tests/test.c ## run the unit suite under ASAN/UBSAN
	$(CC) -O1 -g -w -fsanitize=address,undefined $(CPPFLAGS) \
	  -o tests/test-asan tests/test.c \
	  $(filter-out chat.c chat.o,$(SRC)) $(LDLIBS)
	ASAN_OPTIONS=detect_leaks=1 ./tests/test-asan

# End-to-end: drive the real binary on a pty and prove Up/Down recall the
# prompt history in the pane view. Needs forkpty (hence -lutil) and the chat
# binary built; kept out of tests/test.c, which is unit-only by contract.
test-pty: chat tests/pty_history.c ## end-to-end pty history test
	$(CC) -O1 -g -Wall -Wextra -o tests/pty_history tests/pty_history.c -lutil
	./tests/pty_history

clean: ## remove build artifacts
	rm -f chat chat-debug tests/test tests/test-asan tests/pty_history *.o src/*.o *.d src/*.d tests/*.d

-include $(OBJ:.o=.d)

.PHONY: help native debug test test-asan test-pty clean
