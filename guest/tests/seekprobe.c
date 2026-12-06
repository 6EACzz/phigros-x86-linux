// Exercise the exact access pattern Unity uses for serialized files: stat,
// lseek(END) for the size, pread at header offsets, and short-read behaviour.
// Any of these returning a wrong length makes Unity report "corrupted".
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void probe(const char* path) {
  struct stat st;
  if (stat(path, &st) != 0) { printf("STAT_FAIL errno=%d %s\n", errno, path); return; }
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) { printf("OPEN_FAIL errno=%d %s\n", errno, path); return; }
  const off_t end = lseek(fd, 0, SEEK_END);
  const off_t back = lseek(fd, 0, SEEK_SET);
  unsigned char hdr[64];
  const ssize_t r0 = pread(fd, hdr, 64, 0);
  unsigned char mid[64];
  const off_t midd = st.st_size > 128 ? st.st_size / 2 : 0;
  const ssize_t r1 = pread(fd, mid, 64, midd);
  unsigned char tail[64];
  const off_t taild = st.st_size > 64 ? st.st_size - 64 : 0;
  const ssize_t r2 = pread(fd, tail, 64, taild);
  // Sequential read after an explicit seek past the middle.
  lseek(fd, midd, SEEK_SET);
  unsigned char seq[64];
  const ssize_t r3 = read(fd, seq, 64);
  printf("size=%lld lseek_end=%lld lseek_set=%lld pread0=%zd pread_mid(%lld)=%zd pread_tail(%lld)=%zd seq=%zd seqok=%d %s\n",
         (long long)st.st_size, (long long)end, (long long)back, r0, (long long)midd, r1,
         (long long)taild, r2, r3, r1 == r3 && memcmp(mid, seq, (size_t)(r1 > 0 ? r1 : 0)) == 0,
         path);
  close(fd);
}

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) probe(argv[i]);
  return 0;
}
