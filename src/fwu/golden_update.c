/* Golden replacement: validate staged bytes before any destination erase. */
#include <errno.h>
#include <string.h>
#include <psa/crypto.h>
#include <bootutil/image.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/util.h>
#include "fwu_internal.h"
#include "golden_key.h"

#define GOLDEN DT_CHOSEN(kfsw_golden_partition)
#define STAGE DT_CHOSEN(kfsw_fwu_partition)
#define PRIMARY DT_NODELABEL(slot0_partition)
#define DISJOINT(a, b)                                                                             \
	(DT_REG_ADDR(a) + DT_REG_SIZE(a) <= DT_REG_ADDR(b) ||                                      \
	 DT_REG_ADDR(b) + DT_REG_SIZE(b) <= DT_REG_ADDR(a))
BUILD_ASSERT(DT_NODE_EXISTS(GOLDEN), "Golden update requires a partition");
BUILD_ASSERT(DT_SAME_NODE(STAGE, DT_NODELABEL(slot1_partition)), "Stage in secondary only");
BUILD_ASSERT(DISJOINT(GOLDEN, STAGE) && DISJOINT(GOLDEN, PRIMARY), "Golden must be separate");
BUILD_ASSERT(DT_SAME_NODE(DT_MTD_FROM_FIXED_PARTITION(GOLDEN),
			  DT_MTD_FROM_FIXED_PARTITION(PRIMARY)),
	     "Golden must share flash");
#if !(CONFIG_ZTEST && CONFIG_ARCH_POSIX)
BUILD_ASSERT(DT_SAME_NODE(DT_CHOSEN(zephyr_code_partition), PRIMARY),
	     "Only flight may write Golden");
BUILD_ASSERT(IS_ENABLED(CONFIG_MCUBOOT_BOOTLOADER_MODE_SWAP_USING_OFFSET),
	     "Golden update requires the B002 swap bootloader");
#endif

/* MCUboot imgtool uses DER ECDSA signatures, PSA uses fixed-width r || s. */
static int raw_signature(const uint8_t *der, size_t size, uint8_t raw[64])
{
	size_t pos = 2U;
	if (size < 8U || der[0] != 0x30U || der[1] > size - 2U) {
		return -EBADMSG;
	}
	size_t end = der[1] + 2U;
	for (size_t i = end; i < size; i++) {
		if (der[i] != 0U) {
			return -EBADMSG;
		}
	}
	memset(raw, 0, 64U);
	for (size_t i = 0U; i < 2U; i++) {
		if (end - pos < 2U || der[pos++] != 2U) {
			return -EBADMSG;
		}
		size_t len = der[pos++];
		if (len == 0U || len > end - pos || (der[pos] & 0x80U) != 0U) {
			return -EBADMSG;
		}
		if (der[pos] == 0U && len > 1U) {
			pos++;
			len--;
			if ((der[pos] & 0x80U) == 0U) {
				return -EBADMSG;
			}
		}
		if (len > 32U) {
			return -EBADMSG;
		}
		memcpy(raw + i * 32U + 32U - len, der + pos, len);
		pos += len;
	}
	return pos == end ? 0 : -EBADMSG;
}

static int hash_region(const struct flash_area *area, uint32_t offset, uint32_t size,
		       uint8_t digest[32])
{
	uint8_t chunk[256];
	size_t length;
	psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
	int result = -EIO;
	if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
		return -EIO;
	}
	while (size != 0U) {
		size_t count = MIN(size, sizeof(chunk));
		if (flash_area_read(area, offset, chunk, count) != 0 ||
		    psa_hash_update(&hash, chunk, count) != PSA_SUCCESS) {
			goto out;
		}
		size -= count;
		offset += count;
	}
	if (psa_hash_finish(&hash, digest, 32U, &length) == PSA_SUCCESS && length == 32U) {
		result = 0;
	}
out:
	(void)psa_hash_abort(&hash);
	return result;
}

int kfsw_golden_validate(const struct flash_area *area, uint32_t offset, uint32_t size)
{
	struct image_header header;
	struct image_tlv_info info;
	uint8_t digest[32], expected[32], der[72], raw[64];
	uint32_t vector;
	uint32_t body_end, signed_end, pos;
	size_t signature_size = 0U;
	bool hash_seen = false, key_seen = false;
	int result;
	if (size > DT_REG_SIZE(GOLDEN) || offset > area->fa_size || size > area->fa_size - offset) {
		return -EFBIG;
	}
	if (size < sizeof(header) || flash_area_read(area, offset, &header, sizeof(header)) != 0) {
		return -EBADMSG;
	}
	if (header.ih_magic != IMAGE_MAGIC || header.ih_hdr_size < sizeof(header) ||
	    header.ih_hdr_size > size || header.ih_img_size < 8U ||
	    header.ih_img_size > size - header.ih_hdr_size || header.ih_flags != 0U ||
	    header.ih_load_addr != 0U) {
		return -EBADMSG;
	}
	body_end = header.ih_hdr_size + header.ih_img_size;
	if (header.ih_protect_tlv_size > size - body_end) {
		return -EBADMSG;
	}
	signed_end = body_end + header.ih_protect_tlv_size;
	if (flash_area_read(area, offset + header.ih_hdr_size + 4U, &vector, sizeof(vector)) != 0) {
		return -EIO;
	}
	uintptr_t start = DT_REG_ADDR(DT_MTD_FROM_FIXED_PARTITION(GOLDEN)) + DT_REG_ADDR(GOLDEN) +
			  header.ih_hdr_size;
	if ((vector & 1U) == 0U || (vector & ~1U) < start ||
	    (vector & ~1U) >= start + header.ih_img_size) {
		return -ENOEXEC;
	}
	/* Parse protected records too, before hashing. No downgrade comparison. */
	if (header.ih_protect_tlv_size != 0U) {
		if (header.ih_protect_tlv_size < sizeof(info) ||
		    flash_area_read(area, offset + body_end, &info, sizeof(info)) != 0 ||
		    info.it_magic != IMAGE_TLV_PROT_INFO_MAGIC ||
		    info.it_tlv_tot != header.ih_protect_tlv_size) {
			return -EBADMSG;
		}
		pos = body_end + sizeof(info);
		while (pos < signed_end) {
			struct image_tlv tlv;
			if (signed_end - pos < sizeof(tlv) ||
			    flash_area_read(area, offset + pos, &tlv, sizeof(tlv)) != 0 ||
			    tlv.it_type != IMAGE_TLV_SEC_CNT || tlv.it_len != 4U ||
			    tlv.it_len > signed_end - pos - sizeof(tlv)) {
				return -EBADMSG;
			}
			pos += sizeof(tlv) + tlv.it_len;
		}
	}
	if (size - signed_end < sizeof(info) ||
	    flash_area_read(area, offset + signed_end, &info, sizeof(info)) != 0 ||
	    info.it_magic != IMAGE_TLV_INFO_MAGIC || info.it_tlv_tot != size - signed_end) {
		return -EBADMSG;
	}
	result = hash_region(area, offset, signed_end, digest);
	if (result != 0) {
		return result;
	}
	pos = signed_end + sizeof(info);
	while (pos < size) {
		struct image_tlv tlv;
		if (size - pos < sizeof(tlv) ||
		    flash_area_read(area, offset + pos, &tlv, sizeof(tlv)) != 0 ||
		    tlv.it_len > size - pos - sizeof(tlv)) {
			return -EBADMSG;
		}
		pos += sizeof(tlv);
		if (tlv.it_type == IMAGE_TLV_SHA256 && !hash_seen && tlv.it_len == 32U) {
			if (flash_area_read(area, offset + pos, expected, sizeof(expected)) != 0 ||
			    memcmp(expected, digest, sizeof(digest)) != 0) {
				return -EILSEQ;
			}
			hash_seen = true;
		} else if (tlv.it_type == IMAGE_TLV_KEYHASH && !key_seen && tlv.it_len == 32U) {
			if (flash_area_read(area, offset + pos, expected, sizeof(expected)) != 0 ||
			    memcmp(expected, golden_key_hash, sizeof(expected)) != 0) {
				return -EACCES;
			}
			key_seen = true;
		} else if (tlv.it_type == IMAGE_TLV_ECDSA_SIG && signature_size == 0U &&
			   tlv.it_len <= sizeof(der) && tlv.it_len >= 8U) {
			signature_size = tlv.it_len;
			if (flash_area_read(area, offset + pos, der, signature_size) != 0) {
				return -EIO;
			}
		} else {
			return -EBADMSG;
		}
		pos += tlv.it_len;
	}
	if (!hash_seen || !key_seen || signature_size == 0U ||
	    raw_signature(der, signature_size, raw) != 0) {
		return -EBADMSG;
	}
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key = 0;
	psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attributes, 256U);
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_VERIFY_HASH);
	psa_set_key_algorithm(&attributes, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
	if (psa_import_key(&attributes, golden_public_key, sizeof(golden_public_key), &key) !=
	    PSA_SUCCESS) {
		return -EIO;
	}
	result = psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), digest, sizeof(digest), raw,
				 sizeof(raw)) == PSA_SUCCESS
			 ? 0
			 : -EACCES;
	(void)psa_destroy_key(key);
	return result;
}

int kfsw_golden_copy(const struct flash_area *stage, uint32_t offset, uint32_t size)
{
	const struct flash_area *golden;
	uint8_t chunk[256];
	uint8_t header[sizeof(struct image_header)];
	int result = flash_area_open(DT_FIXED_PARTITION_ID(GOLDEN), &golden);
	if (result != 0) {
		return result;
	}
	size_t alignment = flash_area_align(golden);
	if (alignment == 0U || sizeof(header) % alignment != 0U ||
	    sizeof(chunk) % alignment != 0U || ROUND_UP(size, alignment) > golden->fa_size) {
		result = -EINVAL;
		goto out;
	}
	result = flash_area_read(stage, offset, header, sizeof(header));
	if (result == 0) {
		result = flash_area_flatten(golden, 0, golden->fa_size);
	}
	for (uint32_t pos = sizeof(header); result == 0 && pos < size;) {
		size_t count = MIN(sizeof(chunk), size - pos);
		memset(chunk, 0xff, sizeof(chunk));
		result = flash_area_read(stage, offset + pos, chunk, count);
		if (result == 0) {
			result = flash_area_write(golden, pos, chunk, ROUND_UP(count, alignment));
		}
		pos += count;
	}
	/* Commit the header only after all body and signature bytes. */
	if (result == 0) {
		result = flash_area_write(golden, 0, header, sizeof(header));
	}
	if (result == 0) {
		result = kfsw_golden_validate(golden, 0U, size);
	}
out:
	flash_area_close(golden);
	return result;
}
