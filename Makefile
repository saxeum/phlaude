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
chat: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) $(DEPS) $(CPPFLAGS) -c -o $@ $<

# One-shot builds for the two variants where per-object caching does not matter.
# -march=native: faster, but the binary only runs on this CPU family.
native: $(SRC)
	$(CC) $(CFLAGS) -march=native $(CPPFLAGS) -o chat $(SRC) $(LDLIBS)

debug: $(SRC)
	$(CC) -g -O1 -fsanitize=address,undefined -Wall -Wextra \
	  -Wno-unused-parameter $(CPPFLAGS) -o chat-debug $(SRC) $(LDLIBS)

test: tests/test.c $(filter-out chat.o,$(OBJ))
	$(CC) -O1 -g -w $(CPPFLAGS) -o tests/test tests/test.c \
	  $(filter-out chat.o,$(OBJ)) $(LDLIBS)
	./tests/test

# Same suite under ASAN/UBSAN: turns a silent leak (e.g. a tool-arg buffer not
# freed on the refusal path) into a test failure.
test-asan: tests/test.c
	$(CC) -O1 -g -w -fsanitize=address,undefined $(CPPFLAGS) \
	  -o tests/test-asan tests/test.c \
	  $(filter-out chat.c chat.o,$(SRC)) $(LDLIBS)
	ASAN_OPTIONS=detect_leaks=1 ./tests/test-asan

clean:
	rm -f chat chat-debug tests/test tests/test-asan *.o src/*.o *.d src/*.d tests/*.d

-include $(OBJ:.o=.d)

.PHONY: native debug test test-asan clean
