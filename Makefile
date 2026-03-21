CC      = gcc
CFLAGS  = -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O2 -Icommon -Iserver
LDFLAGS = -lpthread

COMMON_SRC = common/protocol.c
SERVER_SRC = server/server.c server/handler.c $(COMMON_SRC)
CLIENT_SRC = client/client.c $(COMMON_SRC)

all: fservd fget

fservd: $(SERVER_SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

fget: $(CLIENT_SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

test: fservd fget
	python3 test/test_integration.py

clean:
	rm -f fservd fget

.PHONY: all test clean
