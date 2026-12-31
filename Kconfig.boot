menu "Golden recovery"

config KFSW_GOLDEN
	bool "Request Golden recovery on the next reboot"
	depends on KFSW_BOOT_STORE
	select MCUBOOT_BOOTUTIL_LIB
	help
	  Set the early flash boot budget to zero. MCUboot validates and runs
	  Golden in place, after completing swaps and reverts.

config KFSW_GOLDEN_UPDATE
	bool "Allow ground replacement of Golden in orbit"
	depends on KFSW_FWU_LITE && !KFSW_GOLDEN_IMAGE && !KFSW_FWU_RECOVERY
	depends on (BOOTLOADER_MCUBOOT && MCUBOOT_IMG_MANAGER) || (ZTEST && ARCH_POSIX)
	default n
	select KFSW_EVENT
	select MCUBOOT_BOOTUTIL_LIB
	select PSA_WANT_ALG_ECDSA
	select PSA_WANT_ECC_SECP_R1_256
	select PSA_WANT_KEY_TYPE_ECC_PUBLIC_KEY
	help
	  Stage through FWU lite, then explicitly replace Golden from confirmed
	  flight only, with no pending swap and the PIN of the node.
	  Validate the P-256 signature with this image's MCUboot signing public
	  key and Golden bounds/vector before erasing. This is non-atomic:
	  a power cut can leave Golden invalid; MCUboot retains valid flight.
	  No downgrade guard is required (owner decision B019/B020, 2026-12-05).
	  PROVISIONAL: support the NUCLEO swap layout and ECDSA P-256 only;
	  use a 6144-byte upload server stack by default when enabled.
	  Not available in Golden itself. Disabled builds contain no writer.

config KFSW_GOLDEN_IMAGE
	bool "This is the Golden recovery image"
	help
	  Recovery stays latched and never refills its own boot budget.
	  Activation of a replacement flight image refills the budget.

endmenu

menu "Boot policy"

config KFSW_BOOT_BUDGET
	bool "Refill the boot budget after a stable flight run"
	depends on KFSW_BOOT_STORE && !KFSW_GOLDEN_IMAGE
	help
	  MCUboot consumes attempts before jumping, including commanded resets.
	  This service schedules only the stable-run refill.

config KFSW_BOOT_BUDGET_STABLE_S
	int "Stable run that refills the boot budget, in seconds"
	depends on KFSW_BOOT_BUDGET
	default 600
	range 0 86400
	help
	  Refill the budget once the image has run this long. With
	  KFSW_HEALTH the window must also pass with supervision running and
	  no deadline fault, or the check waits for another whole window. The
	  budget then counts startups that never became stable, not every
	  reset of a healthy image. After a ground watchdog reset the refill
	  also waits for a ground feed. 0 leaves refills to an update and to the
	  ground.

config KFSW_BOOT_CONFIRM_AT_START
	bool "Confirm the running image once it has started"
	depends on KFSW_HEALTH
	default n
	depends on BOOTLOADER_MCUBOOT && MCUBOOT_IMG_MANAGER && !KFSW_GOLDEN_IMAGE
	help
	  Reaching the end of startup confirms a trial in slot0. An image that
	  an operator confirms should leave this off. Golden executes in place
	  and must never confirm slot0.

endmenu
