// Minimal linux-vdso.so.1 for the guest bionic.
//
// bionic lists the vDSO as a DT_NEEDED of libc.so and expects four
// native-bridge entry points in it. Under the Digitalis native bridge those
// entries are patched into host trampolines; here they are plain no-ops in our
// own vDSO image, which is all we need because nothing of ours calls back into
// guest code (the guest proxies reach the host with `svc #3` directly).
.text

.globl native_bridge_trace
.type native_bridge_trace, %function
native_bridge_trace:
        ret

.globl native_bridge_intercept_symbol
.type native_bridge_intercept_symbol, %function
native_bridge_intercept_symbol:
        ret

.globl native_bridge_post_init
.type native_bridge_post_init, %function
native_bridge_post_init:
        ret

.globl native_bridge_call_guest
.type native_bridge_call_guest, %function
native_bridge_call_guest:
        ret

.globl __vdso_clock_gettime
.type __vdso_clock_gettime, %function
__vdso_clock_gettime:
        mov     x0, #-38
        ret

.globl __vdso_gettimeofday
.type __vdso_gettimeofday, %function
__vdso_gettimeofday:
        mov     x0, #-38
        ret

.globl __vdso_time
.type __vdso_time, %function
__vdso_time:
        mov     x0, #-38
        ret
