// Minimal linux-vdso.so.1 stand-in for the guest bionic: bionic lists the vDSO
// as a DT_NEEDED of libc.so, so the linker insists it exists. The functions are
// never reached: the engine services clock_gettime/gettimeofday via svc #0.
__attribute__((visibility("default"))) int __vdso_clock_gettime(int, void*) { return -38; }
__attribute__((visibility("default"))) int __vdso_gettimeofday(void*, void*) { return -38; }
__attribute__((visibility("default"))) long __vdso_time(long*) { return -38; }
