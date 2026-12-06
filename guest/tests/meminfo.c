#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysinfo.h>
int main(void) {
  char buf[4096];
  FILE *f = fopen("/proc/meminfo", "r");
  if (!f) { printf("meminfo: OPEN FAILED\n"); }
  else {
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    printf("meminfo %zu bytes:\n%s\n", n, buf);
    fclose(f);
  }
  struct sysinfo si;
  if (sysinfo(&si) == 0)
    printf("sysinfo totalram=%llu freeram=%llu mem_unit=%u\n",
           (unsigned long long)si.totalram, (unsigned long long)si.freeram, si.mem_unit);
  f = fopen("/proc/self/status", "r");
  if (f) {
    while (fgets(buf, sizeof buf, f)) if (!strncmp(buf,"VmRSS",5)||!strncmp(buf,"VmSize",6)) printf("status %s", buf);
    fclose(f);
  }
  return 0;
}
