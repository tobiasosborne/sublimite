#include "base/base.h"

#ifdef BASE_MALLOC_GUARD_RELEASE
#include <stdatomic.h>

/* glibc entry points bypass the interposers without a dlsym bootstrap. */
extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);

/* The archive is linked into the executable. Local-exec TLS is reserved at
 * thread startup and accessed at a fixed offset without a resolver call. */
static _Thread_local size_t guard_own __attribute__((tls_model("local-exec"))) = SIZE_MAX;

/* SIZE_MAX encodes the closed window. An open window saturates one below it.
 * The CAS and end's exchange order worker increments against window closure. */
_Static_assert(__atomic_always_lock_free(sizeof(size_t), 0), "lock-free guard counter");
static _Atomic size_t guard_other = SIZE_MAX;

static void count_call(void)
{
    if (guard_own != SIZE_MAX) {
        if (guard_own < SIZE_MAX - 1) guard_own++;
        return;
    }

    size_t count = atomic_load_explicit(&guard_other, memory_order_relaxed);
    while (count < SIZE_MAX - 1 &&
           !atomic_compare_exchange_weak_explicit(&guard_other, &count, count + 1,
                                                  memory_order_relaxed, memory_order_relaxed)) {}
}

void *malloc(size_t n)
{
    count_call();
    return __libc_malloc(n);
}

void *calloc(size_t n, size_t m)
{
    count_call();
    return __libc_calloc(n, m);
}

void *realloc(void *p, size_t n)
{
    count_call();
    return __libc_realloc(p, n);
}

bool base_malloc_guard_active(void) { return true; }

void base_malloc_guard_begin(void)
{
    guard_own = 0;
    atomic_store_explicit(&guard_other, 0, memory_order_relaxed);
}

size_t base_malloc_guard_end(size_t *other_count)
{
    size_t other = atomic_exchange_explicit(&guard_other, SIZE_MAX, memory_order_relaxed);
    size_t own = guard_own;
    guard_own = SIZE_MAX;
    if (other_count) *other_count = other;
    return own;
}

#else
/* Sanitizer runtimes interpose the allocator themselves. */
bool base_malloc_guard_active(void) { return false; }
void base_malloc_guard_begin(void) {}
size_t base_malloc_guard_end(size_t *other_count)
{
    if (other_count) *other_count = 0;
    return 0;
}
#endif
