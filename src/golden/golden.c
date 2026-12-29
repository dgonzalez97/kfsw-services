#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <bootutil/image.h>

#include <kfsw/services/boot_budget.h>
#include <kfsw/services/golden.h>

#define GOLDEN_NODE DT_CHOSEN(kfsw_golden_partition)

bool kfsw_golden_present(void)
{
#if DT_NODE_EXISTS(GOLDEN_NODE)
	const struct flash_area *area;
	uint8_t header[4];
	bool found = false;

	if (flash_area_open(DT_FIXED_PARTITION_ID(GOLDEN_NODE), &area) != 0) {
		return false;
	}
	if (flash_area_read(area, 0U, header, sizeof(header)) == 0) {
		found = sys_get_le32(header) == IMAGE_MAGIC;
	}
	flash_area_close(area);
	return found;
#else
	return false;
#endif
}

int kfsw_golden_enter(struct k_work_delayable *reboot_work, uint32_t delay_ms)
{
	return kfsw_boot_budget_request_recovery(reboot_work, delay_ms);
}
