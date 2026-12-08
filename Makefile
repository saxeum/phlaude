CC ?= cc
CFLAGS ?= -O3 -flto -DNDEBUG
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += $(shell pkg-config --cflags libcurl 2>/dev/null)
LDLIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)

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

e2e: chat
	python3 tests/e2e.py

clean:
	rm -f chat chat-debug tests/test *.o src/*.o *.d src/*.d tests/*.d

-include $(OBJ:.o=.d)

.PHONY: native debug test e2e clean
