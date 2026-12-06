#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

static unsigned long long fnv_update(unsigned long long h, const unsigned char *b, size_t n) {
  for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
  return h;
}

int main(int argc, char **argv) {
  if (argc < 2) { printf("usage: readsum PATH [CHUNK]\n"); return 2; }
  size_t chunk = (argc > 2) ? (size_t)strtoul(argv[2], 0, 10) : 65536;
  int fd = open(argv[1], O_RDONLY);
  if (fd < 0) { printf("open failed\n"); return 1; }
  struct stat st;
  if (fstat(fd, &st) != 0) { printf("fstat failed\n"); return 1; }
  unsigned char *buf = malloc(chunk);
  unsigned long long h = 1469598103934665603ull, total = 0;
  ssize_t n;
  while ((n = read(fd, buf, chunk)) > 0) { h = fnv_update(h, buf, (size_t)n); total += (unsigned long long)n; }
  printf("size=%lld read=%llu fnv=%016llx lastread=%zd first=%02x%02x%02x%02x\n",
         (long long)st.st_size, total, h, n, buf[0], buf[1], buf[2], buf[3]);
  close(fd);
  return 0;
}
