/* Internal declarations shared by the runtime translation units. */
#ifndef SML_INTERNAL_H
#define SML_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

struct SMLRegionBlock;
typedef struct SMLRegionBlock SMLRegionBlock;
typedef struct SMLRegion {
  SMLRegionBlock *head;
  size_t block_size;
  size_t total;
} SMLRegion;

void region_init(SMLRegion *r, size_t block_size);
void *region_alloc(SMLRegion *r, size_t bytes, size_t align);
void region_destroy(SMLRegion *r);

uint64_t sml_morton_encode(const int64_t *coords, uint32_t ndim);
void sml_morton_decode(uint64_t key, uint32_t ndim, int64_t *coords);

#endif /* SML_INTERNAL_H */
