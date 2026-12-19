CC = gcc
CFLAGS = -std=c17 -Wall -Wextra -Werror -pedantic

sparse_copy: sparse_copy.c
	$(CC) $(CFLAGS) sparse_copy.c -o sparse_copy

clean:
	rm -f sparse_copy

.PHONY: clean
