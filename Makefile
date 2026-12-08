CC ?= gcc
CFLAGS ?= -O3 -flto -march=native -DNDEBUG -Wall -Wextra -Wno-unused-parameter
LDLIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)

chat: chat.c
	$(CC) $(CFLAGS) -o $@ chat.c $(LDLIBS)

clean:
	rm -f chat

.PHONY: clean
