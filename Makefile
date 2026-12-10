CC       = gcc
CFLAGS   = -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread
CPPFLAGS = -Iinclude
LDLIBS   =

TSAN_FLAGS = -fsanitize=thread
ASAN_FLAGS = -fsanitize=address

BIN       = bin
OBJ       = obj
OBJ_TSAN  = obj_tsan
OBJ_ASAN  = obj_asan

SERVER_SRCS = src/server.c src/session.c src/worker.c src/storage.c src/pqueue.c src/task.c src/queue.c src/users.c src/net.c src/base64.c

CLIENT_SRCS = client/client.c src/net.c src/base64.c

UNIT_SRCS   = tests/session_test.c $(filter-out src/server.c,$(SERVER_SRCS))

BASE64_TEST_SRCS = tests/base64_test.c src/base64.c
BASE64_TEST_OBJS = $(BASE64_TEST_SRCS:%.c=$(OBJ)/%.o)

SERVER_OBJS = $(SERVER_SRCS:%.c=$(OBJ)/%.o)
CLIENT_OBJS = $(CLIENT_SRCS:%.c=$(OBJ)/%.o)
UNIT_OBJS   = $(UNIT_SRCS:%.c=$(OBJ)/%.o)
TSAN_OBJS   = $(SERVER_SRCS:%.c=$(OBJ_TSAN)/%.o)
ASAN_OBJS   = $(SERVER_SRCS:%.c=$(OBJ_ASAN)/%.o)

DEPS = $(SERVER_OBJS:.o=.d) $(CLIENT_OBJS:.o=.d) $(UNIT_OBJS:.o=.d) \
       $(BASE64_TEST_OBJS:.o=.d) \
       $(TSAN_OBJS:.o=.d) $(ASAN_OBJS:.o=.d)

.PHONY: all server client test tsan asan valgrind demo unit clean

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

$(BIN)/server_asan: $(ASAN_OBJS)
	@mkdir -p $(BIN)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) $^ -o $@ $(LDLIBS)

$(BIN)/session_test: $(UNIT_OBJS)
	@mkdir -p $(BIN)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

$(BIN)/base64_test: $(BASE64_TEST_OBJS)
	@mkdir -p $(BIN)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

$(OBJ)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(OBJ_TSAN)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TSAN_FLAGS) -MMD -MP -c $< -o $@

$(OBJ_ASAN)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ASAN_FLAGS) -MMD -MP -c $< -o $@

test: all
	bash tests/run_all.sh plain

tsan: $(BIN)/server_tsan
	bash tests/run_all.sh tsan

asan: all $(BIN)/server_asan
	bash tests/run_all.sh asan

valgrind: all
	@command -v valgrind >/dev/null || { echo "valgrind not installed"; exit 1; }
	bash tests/run_all.sh valgrind

demo: all $(BIN)/server_tsan
	@command -v valgrind >/dev/null || { echo "valgrind not installed"; exit 1; }
	bash tests/run_all.sh demo

unit: $(BIN)/session_test $(BIN)/base64_test
	./$(BIN)/session_test
	./$(BIN)/base64_test

clean:
	rm -rf $(OBJ) $(OBJ_TSAN) $(OBJ_ASAN) $(BIN) storage session_test_dir \
		storage_test_dir worker_test_dir \
		net_test net_test_tsan net_test_asan \
		task_test task_test_tsan task_test_asan \
		pqueue_test pqueue_test_tsan pqueue_test_asan \
		users_test users_test_tsan users_test_asan \
		queue_test queue_test_tsan queue_test_asan \
		storage_test storage_test_tsan storage_test_asan \
		worker_test worker_test_tsan worker_test_asan \
		session_test session_test_tsan session_test_asan

-include $(DEPS)