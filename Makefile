CC      = gcc
CFLAGS  = -Wall -Wextra -std=c11 -O2 -g
LDFLAGS = -pthread

SERVER_SRC = server.c document.c auth.c
CLIENT_SRC = client.c document.c auth.c
SERVER_OUT = collab-server
CLIENT_OUT = collab-client

all: $(SERVER_OUT) $(CLIENT_OUT)

$(SERVER_OUT): $(SERVER_SRC) protocol.h document.h auth.h
	$(CC) $(CFLAGS) $(SERVER_SRC) -o $@ $(LDFLAGS)

$(CLIENT_OUT): $(CLIENT_SRC) protocol.h document.h auth.h
	$(CC) $(CFLAGS) $(CLIENT_SRC) -o $@ $(LDFLAGS) -lncurses

clean:
	rm -f $(SERVER_OUT) $(CLIENT_OUT) *.o

run-server: $(SERVER_OUT)
	./$(SERVER_OUT)

.PHONY: all clean run-server
