// SPDX-License-Identifier: GPL-2.0
/* Emulator only: same FILE...: count the files that are not 64 MiB of 'x'. busybox cmp needs a minute for this, memcmp a second. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#define N (64UL << 20)
int main(int c, char **v)
{
	int i, bad = 0;

	for (i = 1; i < c; i++) {
		struct stat s;
		int fd = open(v[i], O_RDONLY);
		char *p = fd < 0 || fstat(fd, &s) || s.st_size != N ? MAP_FAILED : mmap(0, N, PROT_READ, MAP_PRIVATE, fd, 0);

		if (p == MAP_FAILED || *p != 'x' || memcmp(p, p + 1, N - 1))
			bad++;
		else
			munmap(p, N);
	}
	printf("files damaged: %d of %d\n", bad, c - 1);
	return !!bad;
}
