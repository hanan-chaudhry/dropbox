CC       = gcc
CFLAGS   = -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread
CPPFLAGS = -Iinclude
LDLIBS   =

TSAN_FLAGS = -fsanitize=thread

BIN       = bin
OBJ       = obj
OBJ_TSAN  = obj_tsan

SERVER_SRCS = src/server.c src/session.c src/worker.c src/storage.c src/pqueue.c src/task.c src/queue.c src/users.c src/net.c

CLIENT_SRCS = client/client.c src/net.c

UNIT_SRCS   = tests/session_test.c $(filter-out src/server.c,$(SERVER_SRCS))

SERVER_OBJS = $(SERVER_SRCS:%.c=$(OBJ)/%.o)
CLIENT_OBJS = $(CLIENT_SRCS:%.c=$(OBJ)/%.o)
UNIT_OBJS   = $(UNIT_SRCS:%.c=$(OBJ)/%.o)
TSAN_OBJS   = $(SERVER_SRCS:%.c=$(OBJ_TSAN)/%.o)

DEPS = $(SERVER_OBJS:.o=.d) $(CLIENT_OBJS:.o=.d) $(UNIT_OBJS:.o=.d) $(TSAN_OBJS:.o=.d)

.PHONY: all server client test tsan valgrind demo unit clean

all: server client

server: $(BIN)/server
client: $(BIN)/client

$(BIN)/server: $(SERVER_OBJS)
	@mkdir -p $(BIN)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

$(BIN)/client: $(CLIENT_OBJS)
	@mkdir -p $(BIN)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

$(BIN)/server_tsan: $(TSAN_OBJS)
	@mkdir -p $(BIN)
	$(CC) $(CFLAGS) $(TSAN_FLAGS) $^ -o $@ $(LDLIBS)

$(BIN)/session_test: $(UNIT_OBJS)
	@mkdir -p $(BIN)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

$(OBJ)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(OBJ_TSAN)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TSAN_FLAGS) -MMD -MP -c $< -o $@

test: all
	bash tests/run_all.sh plain

tsan: $(BIN)/server_tsan
	bash tests/run_all.sh tsan

valgrind: all
	@command -v valgrind >/dev/null || { echo "valgrind not installed"; exit 1; }
	bash tests/run_all.sh valgrind

demo: all $(BIN)/server_tsan
	@command -v valgrind >/dev/null || { echo "valgrind not installed"; exit 1; }
	bash tests/run_all.sh demo

unit: $(BIN)/session_test
	./$(BIN)/session_test

clean:
	rm -rf $(OBJ) $(OBJ_TSAN) $(BIN) storage session_test_dir

-include $(DEPS)