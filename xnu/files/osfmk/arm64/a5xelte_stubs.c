/*
 * Stubs for symbols normally supplied by Apple's compiler-rt kernel runtime
 * (and by hackios' generic_arm64_support.c in the old tree).
 */
#include <stdint.h>

int __cxa_atexit(void (*func)(void *), void *arg, void *dso);
int
__cxa_atexit(void (*func)(void *) __unused, void *arg __unused, void *dso __unused)
{
	return 0;
}

uint64_t __llvm_profile_get_size_for_buffer_internal(const void *, const void *, const void *,
    const void *, const void *, const void *);
int __llvm_profile_write_buffer_internal(char *, const void *, const void *,
    const void *, const void *, const void *, const void *);

uint64_t
__llvm_profile_get_size_for_buffer_internal(const void *a __unused, const void *b __unused,
    const void *c __unused, const void *d __unused, const void *e __unused, const void *f __unused)
{
	return 0;
}

int
__llvm_profile_write_buffer_internal(char *buf __unused, const void *a __unused, const void *b __unused,
    const void *c __unused, const void *d __unused, const void *e __unused, const void *f __unused)
{
	return -1;
}
