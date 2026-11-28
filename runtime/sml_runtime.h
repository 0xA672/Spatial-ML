/*===----------------------------------------------------------------------===//
 * sml_runtime.h - Public ABI between generated x86-64 code and the runtime.
 *
 * The compiler emits a 12-qword SMLSpaceDesc object for every `space`
 * declaration. Word 0 is a lazily initialised pointer, so no static
 * constructors or init-order machinery is required.
 *
 * References:
 *   G. M. Morton (1966)              - Z-order / Morton keys
 *   J. L. Bentley (CACM 1975)        - multidimensional binary search trees
 *   A. Guttman (SIGMOD 1984)         - R-tree minimum bounding rectangles
 *   H. Tropf & H. Herzog (1981)      - Z-order range decomposition
 *   M. Frigo et al. (FOCS 1999)      - cache-oblivious blocking
 *   D. R. Hanson (SPE 1990)          - region-based allocation
 *===----------------------------------------------------------------------===*/

#ifndef SML_RUNTIME_H
#define SML_RUNTIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Exact layout of the compiler-emitted data descriptor (12 x int64_t). */
typedef struct SMLSpaceDesc {
  void *runtime;             /* 0 until first use */
  int64_t ndim;
  int64_t dims[8];
  int64_t entity_bytes;
  int64_t payload_offset;
} SMLSpaceDesc;

/* ---- I/O ---------------------------------------------------------------- */
void sml_print_i64(int64_t v);
void sml_print_f64(double v);
void sml_print_str(const char *s);
void sml_print_nl(void);

/* ---- Numeric kernels ---------------------------------------------------- */
double sml_dist(const void *a, const void *b, int64_t ndim);
double sml_dot(const void *a, const void *b, int64_t n);
double sml_sum(const void *a, int64_t n);
uint64_t sml_cycle_count(void);

/* ---- Entity allocation and field access --------------------------------- */
/* `record` is a compiler-built stack buffer whose first 2*ndim qwords are the
 * `at` and `ext` coordinate vectors; the remaining bytes are opaque payload. */
int64_t sml_entity_alloc(SMLSpaceDesc *desc, const void *record);
int64_t sml_space_at(SMLSpaceDesc *desc, const void *coord, int64_t ndim);
void *sml_entity_field(int64_t handle, int64_t byte_offset);

/* ---- Spatial queries ---------------------------------------------------- */
int64_t sml_query_radius(SMLSpaceDesc *desc, const void *center, double r);
int64_t sml_query_range(SMLSpaceDesc *desc, const void *lo, const void *hi);
int64_t sml_query_knn(SMLSpaceDesc *desc, const void *center, int64_t k);
/* Specialised entry point: `codes` is a compiler-generated, sorted array of
 * Morton keys covering the query region; geometry has been resolved at compile
 * time by the compiler's spatial-specialization pass. */
int64_t sml_query_codes(SMLSpaceDesc *desc, const int64_t *codes, int64_t n);

/* ---- Iterator protocol -------------------------------------------------- */
int64_t sml_iter_next(int64_t it);
int64_t sml_iter_handle(int64_t it);
void sml_iter_free(int64_t it);

/* ---- Diagnostics -------------------------------------------------------- */
void sml_space_stats(SMLSpaceDesc *desc);
void sml_runtime_report(void);

#ifdef __cplusplus
}
#endif

#endif /* SML_RUNTIME_H */
