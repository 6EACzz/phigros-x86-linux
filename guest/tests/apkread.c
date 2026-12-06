// Read files through the guest VFS and print size + checksum, so the host side
// can be compared against `unzip -p`.  Wrong sizes here mean Unity sees
// "corrupted" assets and can spin allocating buffers forever.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned long long fnv(const unsigned char* p, size_t n) {
  unsigned long long h = 1469598103934665603ull;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
  return h;
}

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    const char* path = argv[i];
    struct stat st;
    if (stat(path, &st) != 0) { printf("STAT_FAIL %s\n", path); continue; }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("OPEN_FAIL %s\n", path); continue; }
    size_t cap = st.st_size > 0 ? (size_t)st.st_size : 0;
    unsigned char* buf = malloc(cap + 1);
    size_t got = 0;
    while (got < cap) {
      ssize_t n = read(fd, buf + got, cap - got);
      if (n <= 0) break;
      got += (size_t)n;
    }
    printf("OK size=%lld read=%zu fnv=%016llx head=%02x%02x%02x%02x %s\n",
           (long long)st.st_size, got, fnv(buf, got),
           got > 3 ? buf[0] : 0, got > 3 ? buf[1] : 0, got > 3 ? buf[2] : 0,
           got > 3 ? buf[3] : 0, path);
    free(buf);
    close(fd);
  }
  return 0;
}
