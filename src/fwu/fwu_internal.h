#ifndef KFSW_FWU_INTERNAL_H
#define KFSW_FWU_INTERNAL_H

/* A writable-target reader excludes begin, abort, and upgrade scheduling. */
int kfsw_fwu_secondary_acquire(void);
void kfsw_fwu_secondary_release(void);

#if CONFIG_KFSW_GOLDEN_UPDATE
#include <stdint.h>
#include <zephyr/storage/flash_map.h>
/* All calls hold the canonical FWU lock. No externally supplied callbacks. */
int kfsw_golden_validate(const struct flash_area *area, uint32_t offset, uint32_t size);
int kfsw_golden_copy(const struct flash_area *stage, uint32_t offset, uint32_t size);
#endif

#endif
