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

typedef struct { uint64_t handle; } SMLCell;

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
  for (int b = 0; b < 21; ++b)
    for (uint32_t d = 0; d < ndim; ++d) {
      const uint64_t bit = ((uint64_t)coords[d] >> b) & 1u;
      const int pos = b * (int)ndim + (int)d;
      if (pos < 64) r |= bit << (uint64_t)pos;
    }
  return r;
}

void sml_morton_decode(uint64_t key, uint32_t ndim, int64_t *coords) {
  for (uint32_t d = 0; d < ndim; ++d) coords[d] = 0;
  for (int b = 0; b < 21; ++b)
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

static void vec_push(IdVec *v, uint64_t x) {
  if (v->n == v->cap) {
    v->cap = v->cap ? v->cap * 2 : 64;
    v->v = (uint64_t *)realloc(v->v, (size_t)v->cap * sizeof(uint64_t));
  }
  v->v[v->n++] = x;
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
    cells *= (uint64_t)s->dims[d];
  }
  s->strides[s->ndim - 1] = 1;
  for (uint32_t d = s->ndim - 1; d-- > 0;)
    s->strides[d] = s->strides[d + 1] * s->dims[d + 1];
  s->cells = cells;
  s->directory = (SMLCell *)calloc((size_t)cells, sizeof(SMLCell));
  region_init(&s->region, 1u << 16);
  s->dirty = 1;
  desc->runtime = s;
  ++g_spaces_created;
  return s;
}

static uint64_t register_handle(SMLSpace *s, uint64_t entity_index) {
  if (g_handle_count + 1 >= g_handle_cap) {
    const uint64_t cap = g_handle_cap ? g_handle_cap * 2 : 1024;
    g_handles = (SMLHandleEntry *)realloc(
        g_handles, (size_t)cap * sizeof(SMLHandleEntry));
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
  for (uint64_t i = 0; i < s->entity_count; ++i) s->order[i] = i;
  /* qsort_s is not portable; use a simple deterministic merge sort keyed by
   * Morton anchor to keep the order stable and reproducible. */
  for (uint64_t gap = 1; gap < s->entity_count; gap <<= 1) {
    for (uint64_t l = 0; l + gap < s->entity_count; l += gap << 1) {
      const uint64_t m = l + gap;
      const uint64_t r = m + gap < s->entity_count ? m + gap : s->entity_count;
      uint64_t i = l, j = m, k = l;
      uint64_t *tmp = (uint64_t *)malloc((size_t)(r - l) * sizeof(uint64_t));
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

static SMLSpace *g_kd_sort_space = NULL;
static uint32_t g_kd_sort_axis = 0;

static int kd_cmp(const void *pa, const void *pb) {
  const uint64_t ia = *(const uint64_t *)pa;
  const uint64_t ib = *(const uint64_t *)pb;
  const int64_t va = g_kd_sort_space->entities[ia].at[g_kd_sort_axis];
  const int64_t vb = g_kd_sort_space->entities[ib].at[g_kd_sort_axis];
  if (va != vb) return va < vb ? -1 : 1;
  return ia < ib ? -1 : (ia > ib ? 1 : 0);
}

static void kd_sort_range(SMLSpace *s, uint32_t l, uint32_t r, uint32_t axis) {
  g_kd_sort_space = s;
  g_kd_sort_axis = axis;
  qsort(s->order + l, (size_t)(r - l), sizeof(uint64_t), kd_cmp);
}

static uint32_t kd_new_node(SMLSpace *s) {
  if (s->kd_count == s->kd_cap) {
    s->kd_cap = s->kd_cap ? s->kd_cap * 2 : 256;
    s->kd = (SMLKDNode *)realloc(s->kd,
                                (size_t)s->kd_cap * sizeof(SMLKDNode));
  }
  return (uint32_t)s->kd_count++;
}

static uint32_t kd_build(SMLSpace *s, uint32_t l, uint32_t r, uint32_t depth) {
  const uint32_t n = kd_new_node(s);
  SMLKDNode *nd = &s->kd[n];
  nd->l = l; nd->r = r; nd->left = nd->right = UINT32_MAX;
  nd->leaf = (r - l) <= SML_KD_LEAF;
  for (uint32_t d = 0; d < SML_MAX_DIMS; ++d) {
    nd->lo[d] = INT64_MAX;
    nd->hi[d] = INT64_MIN;
  }
  for (uint32_t k = l; k < r; ++k) {
    const SMLEntity *e = &s->entities[s->order[k]];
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

static void kd_ensure(SMLSpace *s) {
  ensure_index(s);
  if (s->kd_built && s->kd_root != UINT32_MAX) return;
  s->kd_count = 0;
  if (s->entity_count == 0) {
    s->kd_root = kd_build(s, 0, 0, 0);
  } else {
    s->kd_root = kd_build(s, 0, (uint32_t)s->entity_count, 0);
  }
  s->kd_built = 1;
}

typedef struct { double d2; uint64_t handle; } KNNBest;

static void knn_insert(KNNBest *best, uint64_t k, double d2, uint64_t h) {
  if (k == 0) return;
  uint64_t pos = k;
  for (uint64_t i = 0; i < k; ++i) {
    if (best[i].handle == 0 || d2 < best[i].d2) { pos = i; break; }
  }
  if (pos == k) return;
  for (uint64_t i = k - 1; i > pos; --i) best[i] = best[i - 1];
  best[pos].d2 = d2;
  best[pos].handle = h;
}

static double knn_worst(const KNNBest *best, uint64_t k) {
  for (uint64_t i = k; i-- > 0;)
    if (best[i].handle) return best[i].d2;
  return INFINITY;
}

static void knn_search(SMLSpace *s, uint32_t node, const int64_t *center,
                       uint64_t k, KNNBest *best) {
  if (node == UINT32_MAX) return;
  const SMLKDNode *nd = &s->kd[node];
  const double mbr = box_min_dist2(s, nd->lo, nd->hi, center);
  if (mbr > knn_worst(best, k)) {
    ++s->stat_kd_pruned;
    return;
  }
  if (nd->leaf) {
    for (uint32_t i = nd->l; i < nd->r; ++i) {
      const SMLEntity *e = &s->entities[s->order[i]];
      const double d2 = box_min_dist2(s, e->at, e->hi, center);
      if (d2 <= knn_worst(best, k))
        knn_insert(best, k, d2, e->handle);
      else
        ++s->stat_mbr_pruned;
    }
    return;
  }
  uint32_t a = nd->left, b = nd->right;
  if (a != UINT32_MAX && b != UINT32_MAX &&
      box_min_dist2(s, s->kd[b].lo, s->kd[b].hi, center) <
          box_min_dist2(s, s->kd[a].lo, s->kd[a].hi, center)) {
    const uint32_t t = a; a = b; b = t;
  }
  knn_search(s, a, center, k, best);
  knn_search(s, b, center, k, best);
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
    s->entity_cap = s->entity_cap ? s->entity_cap * 2 : 256;
    s->entities = (SMLEntity *)realloc(
        s->entities, (size_t)s->entity_cap * sizeof(SMLEntity));
  }
  uint8_t *rec = (uint8_t *)region_alloc(&s->region, (size_t)desc->entity_bytes, 8);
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
  kd_ensure(s);
  const uint64_t kk = (uint64_t)k;
  KNNBest *best = (KNNBest *)calloc((size_t)kk, sizeof(KNNBest));
  knn_search(s, s->kd_root, (const int64_t *)center, kk, best);
  IdVec out = {0};
  for (uint64_t i = 0; i < kk; ++i)
    if (best[i].handle) vec_push(&out, best[i].handle);
  free(best);
  SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_IDS);
  return finish_ids(s, it, &out);
}

int64_t sml_query_codes(SMLSpaceDesc *desc, const int64_t *codes, int64_t n) {
  SMLSpace *s = resolve(desc);
  if (!s || n <= 0) return 0;
  SMLIterator *it = (SMLIterator *)(intptr_t)make_iterator(s, IT_CODES);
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
