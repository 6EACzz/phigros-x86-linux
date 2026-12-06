#include <stdio.h>
#include <unistd.h>
#include <string.h>
int main(int argc, char** argv) {
  printf("hello from aarch64 guest, argc=%d\n", argc);
  for (int i = 0; i < argc; ++i) printf("  argv[%d]=%s\n", i, argv[i]);
  printf("pid=%d tid=%d\n", getpid(), gettid());
  fflush(stdout);
  return 7;
}
