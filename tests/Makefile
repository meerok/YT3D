CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -O1 -g -fsanitize=address,undefined

run: test_util
	./test_util

test_util: test_util.c ../source/util.c ../source/util.h
	$(CC) $(CFLAGS) test_util.c ../source/util.c -o $@

clean:
	rm -f test_util
