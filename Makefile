CC ?= cc
CFLAGS ?= -O3 -flto -DNDEBUG
CFLAGS += -Wall -Wextra -Wno-unused-parameter -MMD -MP
LDLIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)
CPPFLAGS += $(shell pkg-config --cflags libcurl 2>/dev/null)

chat: chat.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ chat.c $(LDLIBS)

# -march=native: faster, but the binary only runs on this CPU family
native: chat.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -march=native -o chat chat.c $(LDLIBS)

debug: chat.c
	$(CC) $(CPPFLAGS) -g -O1 -fsanitize=address,undefined \
	  -Wall -Wextra -Wno-unused-parameter -o chat-debug chat.c $(LDLIBS)

clean:
	rm -f chat chat-debug *.d

-include *.d

.PHONY: native debug clean
