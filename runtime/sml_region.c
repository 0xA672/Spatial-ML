/*===----------------------------------------------------------------------===//
 * sml_region.c - Region allocator, numeric kernels, I/O, timing.
 *
 * Region allocation follows Hanson (1990): objects share a compile/runtime
 * phase lifetime, so bulk reclamation replaces per-object free and removes
 * fragmentation from entity records entirely.
 *===----------------------------------------------------------------------===*/

#include "sml_runtime.h"
#include "sml_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Region allocator ---------------------------------------------------- */

struct SMLRegionBlock {
  struct SMLRegionBlock *next;
  size_t used;
  size_t cap;
  unsigned char data[];
};

void region_init(SMLRegion *r, size_t block_size) {
  r->head = NULL;
  r->block_size = block_size ? block_size : (1u << 16);
  r->total = 0;
}

void *region_alloc(SMLRegion *r, size_t bytes, size_t align) {
  if (bytes == 0) bytes = 1;
  if (align < 8) align = 8;
  if (!r->head || r->head->used + bytes + align > r->head->cap) {
    const size_t cap = bytes + align > r->block_size
                           ? bytes + align
                           : r->block_size;
    SMLRegionBlock *b = (SMLRegionBlock *)malloc(sizeof(SMLRegionBlock) + cap);
    if (!b) return NULL;
    b->next = r->head;
    b->used = 0;
    b->cap = cap;
    r->head = b;
  }
  SMLRegionBlock *b = r->head;
  const uintptr_t base = (uintptr_t)(b->data + b->used);
  const uintptr_t aligned = (base + align - 1) & ~(uintptr_t)(align - 1);
  const size_t pad = aligned - base;
  b->used += pad + bytes;
  r->total += pad + bytes;
  memset((void *)aligned, 0, bytes);
  return (void *)aligned;
}

void region_destroy(SMLRegion *r) {
  SMLRegionBlock *b = r->head;
  while (b) {
    SMLRegionBlock *next = b->next;
    free(b);
    b = next;
  }
  r->head = NULL;
  r->total = 0;
}

/* ---- I/O ---------------------------------------------------------------- */

void sml_print_i64(int64_t v) { printf("%lld\n", (long long)v); }
void sml_print_f64(double v) { printf("%.10g\n", v); }
void sml_print_str(const char *s) { printf("%s\n", s ? s : "(null)"); }
void sml_print_nl(void) { putchar('\n'); }

/* ---- Numeric kernels ---------------------------------------------------- */

double sml_dist(const void *a, const void *b, int64_t ndim) {
  const int64_t *x = (const int64_t *)a;
  const int64_t *y = (const int64_t *)b;
  double s = 0.0;
  for (int64_t i = 0; i < ndim; ++i) {
    const double d = (double)(x[i] - y[i]);
    s += d * d;
  }
  return sqrt(s);
}

double sml_dot(const void *a, const void *b, int64_t n) {
  const double *x = (const double *)a;
  const double *y = (const double *)b;
  double s = 0.0;
  for (int64_t i = 0; i < n; ++i) s += x[i] * y[i];
  return s;
}

double sml_sum(const void *a, int64_t n) {
  const double *x = (const double *)a;
  double s = 0.0;
  for (int64_t i = 0; i < n; ++i) s += x[i];
  return s;
}

uint64_t sml_cycle_count(void) {
#if defined(__x86_64__) || defined(__i386__)
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
#else
  return 0;
#endif
}
