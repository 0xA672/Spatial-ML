/*===----------------------------------------------------------------------===//
 * sml_space.c - Spatial memory, indexing, and query execution.
 *
 * Three complementary structures are maintained:
 *   1. A dense coordinate directory: coordinate -> linear index -> handle,
 *      giving O(1) point lookup (the "memory is a coordinate system" core).
 *   2. A Morton-sorted entity order grouped into cache-line-sized blocks with
 *      minimum bounding rectangles (MBRs). Range/radius queries prune whole
 *      blocks before touching individual entities (Guttman 1984; Frigo 1999).
 *   3. A kd-tree over entity MBRs supporting branch-and-bound k-nearest
 *      search (Bentley 1975).
 *
 * Index construction is lazy: allocations only mark the space dirty, and the
 * first query rebuilds the derived structures once (bulk-loading).
 *===----------------------------------------------------------------------===*/

#include "sml_runtime.h"
#include "sml_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SML_MAX_DIMS 8
#define SML_MBR_BLOCK 8
#define SML_KD_LEAF 8

/* A 64-bit interleaved key holds floor(64/ndim) bits per dimension. This is
 * the single authoritative budget, shared conceptually with the compiler's
 * specialization guard (docs/LANGUAGE_SPEC.md, "Dimension limits"). */
#define SML_MORTON_BITS(ndim) (64u / (ndim))
/* Practical ceiling for the dense directory (16M cells = 128 MiB). Beyond
 * this a sparse index is required; refusing beats an OOM kill. */
#define SML_MAX_CELLS (1ULL << 24)

typedef struct { uint64_t handle; } SMLCell;

/* Sort key for kd partitioning. Replaces the old file-scope mutable qsort
 * context (F21): the axis is baked into `key` before qsort, so the comparator
 * is pure and the build is re-entrant. */
typedef struct {
  int64_t key;
  uint64_t idx;
} KDSortItem;

typedef struct {
  uint64_t handle;
  int64_t at[SML_MAX_DIMS];
  int64_t hi[SML_MAX_DIMS];
  uint64_t morton_anchor;
  uint8_t *record;
} SMLEntity;

typedef struct {
  int64_t lo[SML_MAX_DIMS];
  int64_t hi[SML_MAX_DIMS];
  uint32_t first;
  uint32_t count;
} SMLBlock;

typedef struct {
  uint32_t l, r;
  uint32_t left, right;
  int64_t lo[SML_MAX_DIMS];
  int64_t hi[SML_MAX_DIMS];
  int leaf;
} SMLKDNode;

typedef struct SMLSpace {
  uint32_t ndim;
  int64_t dims[SML_MAX_DIMS];
  int64_t strides[SML_MAX_DIMS];
  uint64_t cells;
  SMLCell *directory;
  SMLRegion region;
  SMLEntity *entities;
  uint64_t entity_cap, entity_count;
  uint64_t *order;              /* entity indices sorted by anchor Morton key */
  SMLBlock *blocks;
  uint64_t block_count;
  /* The kd-tree owns a SEPARATE permutation. Sorting s->order in place used
   * to invalidate blocks[].first/count and their MBRs after any knn query,
   * producing false negatives in subsequent range/radius queries (F4). */
  uint64_t *kd_order;
  KDSortItem *kd_scratch;
  SMLKDNode *kd;
  uint64_t kd_cap, kd_count;
  uint32_t kd_root;
  int dirty;
  int kd_built;
  uint64_t stat_queries, stat_cells_scanned, stat_blocks_pruned,
      stat_mbr_pruned, stat_kd_pruned;
} SMLSpace;

typedef struct { SMLSpace *space; uint64_t entity_index; } SMLHandleEntry;
static SMLHandleEntry *g_handles = NULL;
static uint64_t g_handle_cap = 0, g_handle_count = 0;
static uint64_t g_spaces_created = 0, g_queries_total = 0, g_iters_total = 0;

/* ---- Morton Z-order (G. M. Morton, 1966) -------------------------------- */

uint64_t sml_morton_encode(const int64_t *coords, uint32_t ndim) {
  uint64_t r = 0;
  if (ndim == 0 || ndim > SML_MAX_DIMS) return r;
  /* Exactly floor(64/ndim) bits are available per dimension. Looping a fixed
   * 21 bits silently truncated coordinates for ndim >= 4 (F5). */
  const int bits = (int)SML_MORTON_BITS(ndim);
  for (int b = 0; b < bits; ++b)
    for (uint32_t d = 0; d < ndim; ++d) {
      const uint64_t bit = ((uint64_t)coords[d] >> b) & 1u;
      const int pos = b * (int)ndim + (int)d;
      if (pos < 64) r |= bit << (uint64_t)pos;
    }
  return r;
}

void sml_morton_decode(uint64_t key, uint32_t ndim, int64_t *coords) {
  for (uint32_t d = 0; d < SML_MAX_DIMS; ++d) coords[d] = 0;
  if (ndim == 0 || ndim > SML_MAX_DIMS) return;
  const int bits = (int)SML_MORTON_BITS(ndim);
  for (int b = 0; b < bits; ++b)
    for (uint32_t d = 0; d < ndim; ++d) {
      const int pos = b * (int)ndim + (int)d;
      if (pos >= 64) continue;
      const uint64_t bit = (key >> (uint64_t)pos) & 1u;
      coords[d] |= (int64_t)(bit << b);
    }
}

/* ---- Small utilities ---------------------------------------------------- */

typedef struct {
  uint64_t *keys;
  uint64_t cap;
} U64Set;

static uint64_t mix64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

static void set_init(U64Set *s, uint64_t expected) {
  uint64_t cap = 16;
  while (cap < expected * 2 + 1) cap <<= 1;
  s->keys = (uint64_t *)calloc((size_t)cap, sizeof(uint64_t));
  s->cap = cap;
}

static int set_add(U64Set *s, uint64_t k) {
  if (!k || !s->keys) return 0;
  uint64_t h = mix64(k) & (s->cap - 1);
  while (s->keys[h]) {
    if (s->keys[h] == k) return 0;
    h = (h + 1) & (s->cap - 1);
  }
  s->keys[h] = k;
  return 1;
}

static void set_free(U64Set *s) {
  free(s->keys);
  s->keys = NULL;
  s->cap = 0;
}

typedef struct { uint64_t *v; uint64_t n, cap; } IdVec;

static int vec_push(IdVec *v, uint64_t x) {
  if (v->n == v->cap) {
    const uint64_t cap = v->cap ? v->cap * 2 : 64;
    uint64_t *nv = (uint64_t *)realloc(v->v, (size_t)cap * sizeof(uint64_t));
    if (!nv) return 0;
    v->v = nv;
    v->cap = cap;
  }
  v->v[v->n++] = x;
  return 1;
}

static int64_t cell_index(const SMLSpace *s, const int64_t *c) {
  int64_t idx = 0;
  for (uint32_t d = 0; d < s->ndim; ++d) {
    if (c[d] < 0 || c[d] >= s->dims[d]) return -1;
    idx += c[d] * s->strides[d];
  }
  return idx;
}

static int box_intersect(const SMLSpace *s, const int64_t *al,
                         const int64_t *ah, const int64_t *bl,
                         const int64_t *bh) {
  for (uint32_t d = 0; d < s->ndim; ++d)
    if (ah[d] < bl[d] || bh[d] < al[d]) return 0;
  return 1;
}

static double box_min_dist2(const SMLSpace *s, const int64_t *lo,
                            const int64_t *hi, const int64_t *center) {
  double acc = 0.0;
  for (uint32_t d = 0; d < s->ndim; ++d) {
    double x = 0.0;
    if (center[d] < lo[d]) x = (double)(lo[d] - center[d]);
    else if (center[d] > hi[d]) x = (double)(center[d] - hi[d]);
    acc += x * x;
  }
  return acc;
}

/* ---- Space lifecycle ---------------------------------------------------- */

static SMLSpace *resolve(SMLSpaceDesc *desc) {
  if (desc->runtime) return (SMLSpace *)desc->runtime;
  SMLSpace *s = (SMLSpace *)calloc(1, sizeof(SMLSpace));
  if (!s) return NULL;
  s->ndim = (uint32_t)desc->ndim;
  if (s->ndim == 0 || s->ndim > SML_MAX_DIMS) {
    free(s);
    return NULL;
  }
  uint64_t cells = 1;
  for (uint32_t d = 0; d < s->ndim; ++d) {
    s->dims[d] = desc->dims[d];
    if (s->dims[d] <= 0) { free(s); return NULL; }
    /* Guard the product against uint64_t wraparound (F19). */
    if (cells > UINT64_MAX / (uint64_t)s->dims[d]) { free(s); return NULL; }
    cells *= (uint64_t)s->dims[d];
  }
  if (cells > SML_MAX_CELLS || cells > SIZE_MAX / sizeof(SMLCell)) {
    free(s);
    return NULL;
  }
  s->strides[s->ndim - 1] = 1;
  for (uint32_t d = s->ndim - 1; d-- > 0;) {
    if (s->strides[d + 1] > INT64_MAX / s->dims[d + 1]) {
      free(s);
      return NULL;
    }
    s->strides[d] = s->strides[d + 1] * s->dims[d + 1];
  }
  s->cells = cells;
  s->directory = (SMLCell *)calloc((size_t)cells, sizeof(SMLCell));
  if (!s->directory) { free(s); return NULL; }
  region_init(&s->region, 1u << 16);
  s->dirty = 1;
  desc->runtime = s;
  ++g_spaces_created;
  return s;
}

static uint64_t register_handle(SMLSpace *s, uint64_t entity_index) {
  if (g_handle_count + 1 >= g_handle_cap) {
    const uint64_t cap = g_handle_cap ? g_handle_cap * 2 : 1024;
    SMLHandleEntry *nh = (SMLHandleEntry *)realloc(
        g_handles, (size_t)cap * sizeof(SMLHandleEntry));
    if (!nh) return 0;
    g_handles = nh;
    g_handle_cap = cap;
  }
  const uint64_t h = ++g_handle_count;  /* 0 is reserved for "vacant" */
  g_handles[h].space = s;
  g_handles[h].entity_index = entity_index;
  return h;
}

/* ---- Lazy index construction -------------------------------------------- */

static void rebuild_index(SMLSpace *s) {
  free(s->order);
  free(s->blocks);
  s->order = (uint64_t *)malloc((size_t)(s->entity_count ? s->entity_count : 1) *
                                sizeof(uint64_t));
  if (!s->order) { s->blocks = NULL; s->block_count = 0; return; }
  for (uint64_t i = 0; i < s->entity_count; ++i) s->order[i] = i;
  /* qsort_s is not portable; use a simple deterministic merge sort keyed by
   * Morton anchor to keep the order stable and reproducible. */
  for (uint64_t gap = 1; gap < s->entity_count; gap <<= 1) {
    for (uint64_t l = 0; l + gap < s->entity_count; l += gap << 1) {
      const uint64_t m = l + gap;
      const uint64_t r = m + gap < s->entity_count ? m + gap : s->entity_count;
      uint64_t i = l, j = m, k = l;
      uint64_t *tmp = (uint64_t *)malloc((size_t)(r - l) * sizeof(uint64_t));
      if (!tmp) continue;  /* keep the partially sorted order; queries stay correct */
      while (i < m && j < r) {
        if (s->entities[s->order[i]].morton_anchor <=
            s->entities[s->order[j]].morton_anchor)
          tmp[k - l] = s->order[i++];
        else
          tmp[k - l] = s->order[j++];
        ++k;
      }
      while (i < m) tmp[k++ - l] = s->order[i++];
      while (j < r) tmp[k++ - l] = s->order[j++];
      memcpy(s->order + l, tmp, (size_t)(r - l) * sizeof(uint64_t));
      free(tmp);
    }
  }

  const uint64_t nb = (s->entity_count + SML_MBR_BLOCK - 1) / SML_MBR_BLOCK;
  s->blocks = (SMLBlock *)calloc((size_t)(nb ? nb : 1), sizeof(SMLBlock));
  if (!s->blocks) { s->block_count = 0; s->dirty = 1; return; }
  s->block_count = nb;
  for (uint64_t b = 0; b < nb; ++b) {
    SMLBlock *blk = &s->blocks[b];
    blk->first = (uint32_t)(b * SML_MBR_BLOCK);
    blk->count = (uint32_t)((s->entity_count - blk->first) < SML_MBR_BLOCK
                               ? (s->entity_count - blk->first)
                               : SML_MBR_BLOCK);
    for (uint32_t d = 0; d < SML_MAX_DIMS; ++d) {
      blk->lo[d] = INT64_MAX;
      blk->hi[d] = INT64_MIN;
    }
    for (uint32_t k = 0; k < blk->count; ++k) {
      const uint64_t e = s->order[blk->first + k];
      for (uint32_t d = 0; d < s->ndim; ++d) {
        if (s->entities[e].at[d] < blk->lo[d]) blk->lo[d] = s->entities[e].at[d];
        if (s->entities[e].hi[d] > blk->hi[d]) blk->hi[d] = s->entities[e].hi[d];
      }
    }
  }
  s->kd_built = 0;
  s->dirty = 0;
}

static void ensure_index(SMLSpace *s) {
  if (s->dirty) rebuild_index(s);
}

/* ---- kd-tree (Bentley 1975) with MBR pruning ---------------------------- */

/* The comparator is pure: the axis is baked into KDSortItem::key before
 * qsort, so no file-scope mutable context is needed (F21). One scratch buffer
 * is reused for every partition, avoiding an allocation per merge pass. */
static int kd_item_cmp(const void *pa, const void *pb) {
  const KDSortItem *a = (const KDSortItem *)pa;
  const KDSortItem *b = (const KDSortItem *)pb;
  if (a->key != b->key) return a->key < b->key ? -1 : 1;
  if (a->idx != b->idx) return a->idx < b->idx ? -1 : 1;
  return 0;
}

static void kd_sort_range(SMLSpace *s, uint32_t l, uint32_t r, uint32_t axis) {
  const uint32_t n = r - l;
  if (n < 2 || !s->kd_scratch) return;
  for (uint32_t k = 0; k < n; ++k) {
    const uint64_t e = s->kd_order[l + k];
    s->kd_scratch[k].key = s->entities[e].at[axis];
    s->kd_scratch[k].idx = e;
  }
  qsort(s->kd_scratch, (size_t)n, sizeof(KDSortItem), kd_item_cmp);
  for (uint32_t k = 0; k < n; ++k) s->kd_order[l + k] = s->kd_scratch[k].idx;
}

static uint32_t kd_new_node(SMLSpace *s) {
  /* kd_ensure pre-allocates 2*n+1 nodes for a balanced tree; never grow
   * (and never dereference a failed realloc) mid-build. */
  if (s->kd_count >= s->kd_cap) return UINT32_MAX;
  return (uint32_t)s->kd_count++;
}

static uint32_t kd_build(SMLSpace *s, uint32_t l, uint32_t r, uint32_t depth) {
  const uint32_t n = kd_new_node(s);
  if (n == UINT32_MAX) return UINT32_MAX;
  SMLKDNode *nd = &s->kd[n];
  nd->l = l; nd->r = r; nd->left = nd->right = UINT32_MAX;
  nd->leaf = (r - l) <= SML_KD_LEAF;
  for (uint32_t d = 0; d < SML_MAX_DIMS; ++d) {
    nd->lo[d] = INT64_MAX;
    nd->hi[d] = INT64_MIN;
  }
  for (uint32_t k = l; k < r; ++k) {
    const SMLEntity *e = &s->entities[s->kd_order[k]];
    for (uint32_t d = 0; d < s->ndim; ++d) {
      if (e->at[d] < nd->lo[d]) nd->lo[d] = e->at[d];
      if (e->hi[d] > nd->hi[d]) nd->hi[d] = e->hi[d];
    }
  }
  if (nd->leaf) return n;
  const uint32_t axis = depth % s->ndim;
  kd_sort_range(s, l, r, axis);
  const uint32_t mid = l + (r - l) / 2;
  if (mid > l) nd->left = kd_build(s, l, mid, depth + 1);
  if (mid < r) nd->right = kd_build(s, mid, r, depth + 1);
  return n;
}

static int kd_ensure(SMLSpace *s) {
  ensure_index(s);
  if (!s->order) return 0;
  if (s->kd_built && s->kd_root != UINT32_MAX) return 1;
  const uint64_t n = s->entity_count ? s->entity_count : 1;
  free(s->kd_order);
  free(s->kd_scratch);
  free(s->kd);
  s->kd_order = (uint64_t *)malloc((size_t)n * sizeof(uint64_t));
  s->kd_scratch = (KDSortItem *)malloc((size_t)n * sizeof(KDSortItem));
  s->kd_cap = 2 * n + 1;
  s->kd = (SMLKDNode *)malloc((size_t)s->kd_cap * sizeof(SMLKDNode));
  s->kd_count = 0;
  s->kd_root = UINT32_MAX;
  s->kd_built = 0;
  if (!s->kd_order || !s->kd_scratch || !s->kd) return 0;
  for (uint64_t i = 0; i < s->entity_count; ++i)
    s->kd_order[i] = s->order[i];  /* copy the Morton permutation */
  s->kd_root = kd_build(s, 0, (uint32_t)s->entity_count, 0);
  s->kd_built = s->kd_root != UINT32_MAX;
  return s->kd_built;
}

typedef struct { double d2; uint64_t handle; } KNNBest;

/* Bounded max-heap of the k nearest candidates: O(n log k) instead of the
 * former O(n*k) shift insertion (F20). Ties break on handle for determinism. */
typedef struct { KNNBest *v; uint64_t n, k; } KNNHeap;

static int knn_greater(const KNNBest *a, const KNNBest *b) {
  if (a->d2 != b->d2) return a->d2 > b->d2;
  return a->handle > b->handle;
}

static void knn_sift_up(KNNHeap *h, uint64_t i) {
  while (i > 0) {
    const uint64_t p = (i - 1) / 2;
    if (!knn_greater(&h->v[i], &h->v[p])) break;
    const KNNBest t = h->v[i];
    h->v[i] = h->v[p];
    h->v[p] = t;
    i = p;
  }
}

static void knn_sift_down(KNNHeap *h, uint64_t i) {
  for (;;) {
    const uint64_t l = 2 * i + 1, r = l + 1;
    uint64_t m = i;
    if (l < h->n && knn_greater(&h->v[l], &h->v[m])) m = l;
    if (r < h->n && knn_greater(&h->v[r], &h->v[m])) m = r;
    if (m == i) break;
    const KNNBest t = h->v[i];
    h->v[i] = h->v[m];
    h->v[m] = t;
    i = m;
  }
}

static void knn_offer(KNNHeap *h, double d2, uint64_t handle) {
  if (h->k == 0 || handle == 0) return;
  if (h->n < h->k) {
    h->v[h->n].d2 = d2;
    h->v[h->n].handle = handle;
    knn_sift_up(h, h->n);
    ++h->n;
    return;
  }
  KNNBest cand = {d2, handle};
  if (!knn_greater(&h->v[0], &cand)) return;
  h->v[0] = cand;
  knn_sift_down(h, 0);
}

static double knn_worst(const KNNHeap *h) {
  /* Until k candidates have been found the true k-th distance is unbounded;
   * returning the current worst here used to prune valid subtrees early. */
  return h->n < h->k ? INFINITY : h->v[0].d2;
}

static int knn_result_cmp(const void *pa, const void *pb) {
  const KNNBest *a = (const KNNBest *)pa;
  const KNNBest *b = (const KNNBest *)pb;
  if (a->d2 != b->d2) return a->d2 < b->d2 ? -1 : 1;
  if (a->handle != b->handle) return a->handle < b->handle ? -1 : 1;
  return 0;
}

static void knn_search(SMLSpace *s, uint32_t node, const int64_t *center,
                       KNNHeap *heap) {
  if (node == UINT32_MAX) return;
  const SMLKDNode *nd = &s->kd[node];
  const double mbr = box_min_dist2(s, nd->lo, nd->hi, center);
  if (mbr > knn_worst(heap)) {
    ++s->stat_kd_pruned;
    return;
  }
  if (nd->leaf) {
    for (uint32_t i = nd->l; i < nd->r; ++i) {
      const SMLEntity *e = &s->entities[s->kd_order[i]];
      const double d2 = box_min_dist2(s, e->at, e->hi, center);
      if (d2 <= knn_worst(heap)) knn_offer(heap, d2, e->handle);
      else ++s->stat_mbr_pruned;
    }
    return;
  }
  uint32_t a = nd->left, b = nd->right;
  if (a != UINT32_MAX && b != UINT32_MAX &&
      box_min_dist2(s, s->kd[b].lo, s->kd[b].hi, center) <
          box_min_dist2(s, s->kd[a].lo, s->kd[a].hi, center)) {
    const uint32_t t = a; a = b; b = t;
  }
  knn_search(s, a, center, heap);
  knn_search(s, b, center, heap);
}

/* ---- Query collection --------------------------------------------------- */

static void collect_range(SMLSpace *s, const int64_t *loq, const int64_t *hiq,
                          IdVec *out, U64Set *seen) {
  ensure_index(s);
  for (uint64_t b = 0; b < s->block_count; ++b) {
    const SMLBlock *blk = &s->blocks[b];
    if (!box_intersect(s, blk->lo, blk->hi, loq, hiq)) {
      ++s->stat_blocks_pruned;
      continue;
    }
    for (uint32_t k = 0; k < blk->count; ++k) {
      const SMLEntity *e = &s->entities[s->order[blk->first + k]];
      if (!box_intersect(s, e->at, e->hi, loq, hiq)) {
        ++s->stat_mbr_pruned;
        continue;
      }
      if (set_add(seen, e->handle)) vec_push(out, e->handle);
    }
  }
}

static void collect_radius(SMLSpace *s, const int64_t *center, double r,
                           IdVec *out, U64Set *seen) {
  ensure_index(s);
  const double r2 = r * r;
  int64_t blo[SML_MAX_DIMS], bhi[SML_MAX_DIMS];
  for (uint32_t d = 0; d < s->ndim; ++d) {
    blo[d] = (int64_t)floor((double)center[d] - r);
    bhi[d] = (int64_t)ceil((double)center[d] + r);
    if (blo[d] < 0) blo[d] = 0;
    if (bhi[d] >= s->dims[d]) bhi[d] = s->dims[d] - 1;
  }
  for (uint64_t b = 0; b < s->block_count; ++b) {
    const SMLBlock *blk = &s->blocks[b];
    if (box_min_dist2(s, blk->lo, blk->hi, center) > r2 + 1e-12) {
      ++s->stat_blocks_pruned;
      continue;
    }
    for (uint32_t k = 0; k < blk->count; ++k) {
      const SMLEntity *e = &s->entities[s->order[blk->first + k]];
      if (box_min_dist2(s, e->at, e->hi, center) > r2 + 1e-12) {
        ++s->stat_mbr_pruned;
        continue;
      }
      /* Exact test: walk the occupied cells of the entity box that also lie
       * inside the query's bounding box. */
      int hit = 0;
      int64_t c[SML_MAX_DIMS];
      for (uint32_t d = 0; d < s->ndim; ++d) c[d] = blo[d] > e->at[d] ? blo[d] : e->at[d];
      for (;;) {
        int inside = 1;
        for (uint32_t d = 0; d < s->ndim; ++d)
          if (c[d] < blo[d] || c[d] > bhi[d] || c[d] > e->hi[d]) inside = 0;
        if (inside) {
          double acc = 0.0;
          for (uint32_t d = 0; d < s->ndim; ++d) {
            const double x = (double)(c[d] - center[d]);
            acc += x * x;
          }
          if (acc <= r2 + 1e-12) { hit = 1; break; }
        }
        uint32_t d = 0;
        for (; d < s->ndim; ++d) {
          ++c[d];
          if (c[d] <= bhi[d] && c[d] <= e->hi[d]) break;
          c[d] = blo[d] > e->at[d] ? blo[d] : e->at[d];
        }
        if (d == s->ndim) break;
      }
      if (hit && set_add(seen, e->handle)) vec_push(out, e->handle);
      ++s->stat_cells_scanned;
    }
  }
}

/* ---- Iterator ----------------------------------------------------------- */

typedef enum { IT_IDS, IT_CODES } SMLIterKind;

typedef struct SMLIterator {
  SMLSpace *space;
  SMLIterKind kind;
  uint64_t *ids;
  uint64_t id_count;
  const int64_t *codes;
  uint64_t code_count;
  uint64_t pos;
  int64_t current;
  U64Set seen;
} SMLIterator;

static int64_t make_iterator(SMLSpace *s, SMLIterKind kind) {
  SMLIterator *it = (SMLIterator *)calloc(1, sizeof(SMLIterator));
  if (!it) return 0;
  it->space = s;
  it->kind = kind;
  it->current = 0;
  ++g_iters_total;
  return (int64_t)(intptr_t)it;
}

int64_t sml_iter_next(int64_t handle) {
  SMLIterator *it = (SMLIterator *)(intptr_t)handle;
  if (!it) return 0;
  if (it->kind == IT_IDS) {
    if (it->pos >= it->id_count) return 0;
    it->current = (int64_t)it->ids[it->pos++];
    return 1;
  }
  /* IT_CODES: decode compiler-materialised Morton keys and look up the dense
   * directory. No runtime geometry is evaluated on this path. */
  while (it->pos < it->code_count) {
    const uint64_t key = (uint64_t)it->codes[it->pos++];
    int64_t c[SML_MAX_DIMS];
    sml_morton_decode(key, it->space->ndim, c);
    const int64_t idx = cell_index(it->space, c);
    if (idx < 0) continue;
    const uint64_t h = it->space->directory[idx].handle;
    if (h && set_add(&it->seen, h)) {
      it->current = (int64_t)h;
      return 1;
    }
  }
  return 0;
}

int64_t sml_iter_handle(int64_t handle) {
  SMLIterator *it = (SMLIterator *)(intptr_t)handle;
  return it ? it->current : 0;
}

void sml_iter_free(int64_t handle) {
  SMLIterator *it = (SMLIterator *)(intptr_t)handle;
  if (!it) return;
  free(it->ids);
  set_free(&it->seen);
  free(it);
}

/* ---- Public API --------------------------------------------------------- */

int64_t sml_entity_alloc(SMLSpaceDesc *desc, const void *record) {
  SMLSpace *s = resolve(desc);
  if (!s) return 0;
  const int64_t *at = (const int64_t *)record;
  const int64_t *ext = (const int64_t *)record + s->ndim;
  int64_t hi[SML_MAX_DIMS];
  uint64_t ncells = 1;
  for (uint32_t d = 0; d < s->ndim; ++d) {
    if (ext[d] < 1 || at[d] < 0 || at[d] + ext[d] > s->dims[d]) return 0;
    hi[d] = at[d] + ext[d] - 1;
    if (ncells > UINT64_MAX / (uint64_t)ext[d]) return 0;
    ncells *= (uint64_t)ext[d];
  }
  /* Validation pass: reject overlapping footprints. */
  int64_t c[SML_MAX_DIMS];
  for (uint32_t d = 0; d < s->ndim; ++d) c[d] = at[d];
  for (;;) {
    const int64_t idx = cell_index(s, c);
    if (idx >= 0 && s->directory[idx].handle != 0) return 0;
    uint32_t d = 0;
    for (; d < s->ndim; ++d) {
      if (++c[d] <= hi[d]) break;
      c[d] = at[d];
    }
    if (d == s->ndim) break;
  }
  (void)ncells;

  if (s->entity_count == s->entity_cap) {
    const uint64_t cap = s->entity_cap ? s->entity_cap * 2 : 256;
    SMLEntity *ne = (SMLEntity *)realloc(s->entities,
                                         (size_t)cap * sizeof(SMLEntity));
    if (!ne) return 0;
    s->entities = ne;
    s->entity_cap = cap;
  }
  uint8_t *rec = (uint8_t *)region_alloc(&s->region, (size_t)desc->entity_bytes, 8);
  if (!rec) return 0;
  memcpy(rec, record, (size_t)desc->entity_bytes);
  const uint64_t eidx = s->entity_count++;
  SMLEntity *e = &s->entities[eidx];
  e->record = rec;
  for (uint32_t d = 0; d < s->ndim; ++d) {
    e->at[d] = at[d];
    e->hi[d] = hi[d];
  }
  for (uint32_t d = s->ndim; d < SML_MAX_DIMS; ++d) { e->at[d] = 0; e->hi[d] = 0; }
  e->morton_anchor = sml_morton_encode(at, s->ndim);
  e->handle = register_handle(s, eidx);
  if (e->handle == 0) {
    --s->entity_count;  /* allocation failed; leave the space consistent */
    return 0;
  }

  for (uint32_t d = 0; d < s->ndim; ++d) c[d] = at[d];
  for (;;) {
    const int64_t idx = cell_index(s, c);
    if (idx >= 0) s->directory[idx].handle = e->handle;
    uint32_t d = 0;
    for (; d < s->ndim; ++d) {
      if (++c[d] <= hi[d]) break;
      c[d] = at[d];
    }
    if (d == s->ndim) break;
  }
  s->dirty = 1;
  return (int64_t)e->handle;
}

int64_t sml_space_at(SMLSpaceDesc *desc, const void *coord, int64_t ndim) {
  (void)ndim;
  SMLSpace *s = resolve(desc);
  if (!s) return 0;
  const int64_t idx = cell_index(s, (const int64_t *)coord);
  if (idx < 0) return 0;
  return (int64_t)s->directory[idx].handle;
}

void *sml_entity_field(int64_t handle, int64_t byte_offset) {
  if (handle <= 0 || (uint64_t)handle > g_handle_count) return NULL;
  SMLHandleEntry *he = &g_handles[handle];
  if (!he->space || he->entity_index >= he->space->entity_count) return NULL;
  return he->space->entities[he->entity_index].record + byte_offset;
}

static int64_t finish_ids(SMLSpace *s, SMLIterator *it, IdVec *out) {
  if (!it) { free(out->v); return 0; }
  it->ids = out->v;
  it->id_count = out->n;
  it->pos = 0;
  ++s->stat_queries;
  ++g_queries_total;
  return (int64_t)(intptr_t)it;
}

int64_t sml_query_range(SMLSpaceDesc *desc, const void *lo, const void *hi) {
  SMLSpace *s = resolve(desc);
  if (!s) return 0;
  int64_t l[SML_MAX_DIMS], h[SML_MAX_DIMS];
  for (uint32_t d = 0; d < s->ndim; ++d) {
    l[d] = ((const int64_t *)lo)[d];
    h[d] = ((const int64_t *)hi)[d];
    if (l[d] < 0) l[d] = 0;
    if (h[d] >= s->dims[d]) h[d] = s->dims[d] - 1;
  }
  IdVec out = {0};
  U64Set seen;
  set_init(&seen, s->entity_count + 16);
  collect_range(s, l, h, &out, &seen);
  SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_IDS);
  set_free(&seen);
  return finish_ids(s, it, &out);
}

int64_t sml_query_radius(SMLSpaceDesc *desc, const void *center, double r) {
  SMLSpace *s = resolve(desc);
  if (!s || r < 0.0) return 0;
  IdVec out = {0};
  U64Set seen;
  set_init(&seen, s->entity_count + 16);
  collect_radius(s, (const int64_t *)center, r, &out, &seen);
  SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_IDS);
  set_free(&seen);
  return finish_ids(s, it, &out);
}

int64_t sml_query_knn(SMLSpaceDesc *desc, const void *center, int64_t k) {
  SMLSpace *s = resolve(desc);
  if (!s || k <= 0) return 0;
  IdVec out = {0};
  /* Clamping k avoids a huge calloc (e.g. k = INT64_MAX) and keeps the heap
   * bounded by the number of entities (F19/F20). */
  const uint64_t kk = (uint64_t)k < s->entity_count
                          ? (uint64_t)k : s->entity_count;
  if (kk == 0 || !kd_ensure(s)) {
    SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_IDS);
    return finish_ids(s, it, &out);
  }
  KNNBest *best = (KNNBest *)calloc((size_t)kk, sizeof(KNNBest));
  if (!best) {
    SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_IDS);
    return finish_ids(s, it, &out);
  }
  KNNHeap heap = {best, 0, kk};
  knn_search(s, s->kd_root, (const int64_t *)center, &heap);
  qsort(best, (size_t)heap.n, sizeof(KNNBest), knn_result_cmp);
  for (uint64_t i = 0; i < heap.n; ++i) vec_push(&out, best[i].handle);
  free(best);
  SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_IDS);
  return finish_ids(s, it, &out);
}

int64_t sml_query_codes(SMLSpaceDesc *desc, const int64_t *codes, int64_t n) {
  SMLSpace *s = resolve(desc);
  if (!s || n <= 0) return 0;
  SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_CODES);
  if (!it) return 0;
  it->codes = codes;
  it->code_count = (uint64_t)n;
  set_init(&it->seen, (uint64_t)n + 16);
  ++s->stat_queries;
  ++g_queries_total;
  return (int64_t)(intptr_t)it;
}

void sml_space_stats(SMLSpaceDesc *desc) {
  SMLSpace *s = resolve(desc);
  if (!s) return;
  ensure_index(s);
  uint64_t occupied = 0;
  for (uint64_t i = 0; i < s->cells; ++i)
    if (s->directory[i].handle) ++occupied;
  printf("space: ndim=%u cells=%llu occupied=%llu entities=%llu\n",
         s->ndim, (unsigned long long)s->cells,
         (unsigned long long)occupied,
         (unsigned long long)s->entity_count);
  printf("       morton-blocks=%llu region-bytes=%zu queries=%llu\n",
         (unsigned long long)s->block_count, s->region.total,
         (unsigned long long)s->stat_queries);
  printf("       pruned: blocks=%llu mbr=%llu kd=%llu cells-scanned=%llu\n",
         (unsigned long long)s->stat_blocks_pruned,
         (unsigned long long)s->stat_mbr_pruned,
         (unsigned long long)s->stat_kd_pruned,
         (unsigned long long)s->stat_cells_scanned);
}

void sml_runtime_report(void) {
  printf("runtime: spaces=%llu handles=%llu queries=%llu iterators=%llu\n",
         (unsigned long long)g_spaces_created,
         (unsigned long long)g_handle_count,
         (unsigned long long)g_queries_total,
         (unsigned long long)g_iters_total);
}
