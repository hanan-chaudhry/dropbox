gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -o net_test tests/net_test.c src/net.c && ./net_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=thread -o net_test_tsan tests/net_test.c src/net.c && ./net_test_tsan

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=address -o net_test_asan tests/net_test.c src/net.c && ./net_test_asan

valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all ./net_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -o task_test tests/task_test.c src/task.c src/queue.c && timeout 120 ./task_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=thread -o task_test_tsan tests/task_test.c src/task.c src/queue.c && timeout 300 ./task_test_tsan

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=address -o task_test_asan tests/task_test.c src/task.c src/queue.c && timeout 300 ./task_test_asan

valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all ./task_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -o pqueue_test tests/pqueue_test.c src/pqueue.c && timeout 120 ./pqueue_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=thread -o pqueue_test_tsan tests/pqueue_test.c src/pqueue.c && timeout 300 ./pqueue_test_tsan

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=address -o pqueue_test_asan tests/pqueue_test.c src/pqueue.c && timeout 300 ./pqueue_test_asan

valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all ./pqueue_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -o users_test tests/users_test.c src/users.c && timeout 120 ./users_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=thread -o users_test_tsan tests/users_test.c src/users.c && timeout 300 ./users_test_tsan

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=address -o users_test_asan tests/users_test.c src/users.c && timeout 300 ./users_test_asan

valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all ./users_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -o queue_test tests/queue_test.c src/queue.c && timeout 120 ./queue_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=thread -o queue_test_tsan tests/queue_test.c src/queue.c && timeout 300 ./queue_test_tsan

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=address -o queue_test_asan tests/queue_test.c src/queue.c && timeout 300 ./queue_test_asan

valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all ./queue_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -o storage_test tests/storage_test.c src/storage.c && timeout 120 ./storage_test

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=thread -o storage_test_tsan tests/storage_test.c src/storage.c && timeout 300 ./storage_test_tsan

gcc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude -fsanitize=address -o storage_test_asan tests/storage_test.c src/storage.c && timeout 300 ./storage_test_asan

valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all ./storage_test