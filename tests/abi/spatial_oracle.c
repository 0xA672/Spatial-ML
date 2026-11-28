/* F4/F26 spatial oracle.
 *
 * Allocates entities whose Morton order deliberately differs from the kd
 * tree's x-axis order, then checks that a point range query finds exactly the
 * entity recorded in the dense directory -- before AND after a knn query.
 * knn used to sort the shared `order` array and leave the MBR blocks stale,
 * so post-knn range queries produced false negatives.
 *
 * Build: gcc -no-pie -O1 -std=c11 -o oracle spatial_oracle.c \
 *            runtime/sml_region.c runtime/sml_space.c -Iruntime -lm
 */
#include "sml_runtime.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#define N 32
#define MAXD 8

/* 2*ndim coordinate words + one f64 payload. */
typedef struct {
  int64_t at[3];
  int64_t ext[3];
  double value;
} Record;

static int64_t coords[N][3];

static int count_iter(int64_t it) {
  int n = 0;
  while (sml_iter_next(it)) ++n;
  sml_iter_free(it);
  return n;
}

static int check_phase(SMLSpaceDesc *desc, const char *phase) {
  int bad = 0;
  for (int i = 0; i < N; ++i) {
    const int64_t expected = sml_space_at(desc, coords[i], 3);
    const int64_t q = sml_query_range(desc, coords[i], coords[i]);
    const int got = count_iter(q);
    if (expected == 0 || got != 1) {
      if (bad < 6)
        printf("  %s: i=%d coord=(%lld,%lld,%lld) at=%lld hits=%d\n",
               phase, i, (long long)coords[i][0], (long long)coords[i][1],
               (long long)coords[i][2], (long long)expected, got);
      ++bad;
    }
  }
  /* Radius queries must also be unaffected. */
  for (int i = 0; i < N; i += 4) {
    const int64_t q = sml_query_radius(desc, coords[i], 0.5);
    const int got = count_iter(q);
    if (got < 1) {
      if (bad < 6)
        printf("  %s: radius i=%d hits=%d\n", phase, i, got);
      ++bad;
    }
  }
  return bad;
}

int main(void) {
  SMLSpaceDesc desc;
  memset(&desc, 0, sizeof(desc));
  desc.ndim = 3;
  desc.dims[0] = 64;
  desc.dims[1] = 64;
  desc.dims[2] = 4;
  desc.entity_bytes = (int64_t)sizeof(Record);
  desc.payload_offset = 48;

  for (int i = 0; i < N; ++i) {
    /* Low bits of x interleave with y in Morton order; the kd tree sorts by
     * x first, so the two permutations are genuinely different. */
    coords[i][0] = i % 8;
    coords[i][1] = (i / 8) * 8;
    coords[i][2] = 0;
    Record r;
    memset(&r, 0, sizeof(r));
    for (int d = 0; d < 3; ++d) { r.at[d] = coords[i][d]; r.ext[d] = 1; }
    r.value = (double)i;
    if (sml_entity_alloc(&desc, &r) == 0) {
      printf("FAIL alloc i=%d\n", i);
      return 1;
    }
  }

  const int before = check_phase(&desc, "before-knn");

  int64_t center[3] = {4, 16, 0};
  const int64_t knn = sml_query_knn(&desc, center, 5);
  const int kcount = count_iter(knn);
  if (kcount != 5) printf("  knn returned %d (expected 5)\n", kcount);

  const int after = check_phase(&desc, "after-knn");

  /* F19/F20: k larger than entity_count must be clamped, not calloc'd raw. */
  const int64_t huge = sml_query_knn(&desc, center, INT64_MAX);
  const int hugecount = count_iter(huge);
  if (hugecount != N) printf("  clamp k=INT64_MAX returned %d (expected %d)\n",
                             hugecount, N);

  if (before || after || kcount != 5 || hugecount != N) {
    printf("FAIL spatial_oracle before=%d after=%d knn=%d clamp=%d\n",
           before, after, kcount, hugecount);
    return 1;
  }
  printf("OK\n");
  return 0;
}
