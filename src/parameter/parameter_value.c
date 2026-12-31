#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "parameter_internal.h"

size_t kfsw_param_scalar_size(enum kfsw_param_type type)
{
	switch (type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_I8:
	case KFSW_PARAM_X8:
		return sizeof(uint8_t);
	case KFSW_PARAM_U16:
	case KFSW_PARAM_I16:
	case KFSW_PARAM_X16:
		return sizeof(uint16_t);
	case KFSW_PARAM_U32:
	case KFSW_PARAM_I32:
	case KFSW_PARAM_X32:
		return sizeof(uint32_t);
	case KFSW_PARAM_U64:
	case KFSW_PARAM_I64:
	case KFSW_PARAM_X64:
		return sizeof(uint64_t);
	case KFSW_PARAM_FLOAT:
		return sizeof(float);
	case KFSW_PARAM_DOUBLE:
		return sizeof(double);
	case KFSW_PARAM_STRING:
	case KFSW_PARAM_DATA:
	case KFSW_PARAM_INVALID:
	default:
		return 0U;
	}
}

int kfsw_param_check_size(enum kfsw_param_type type, uint16_t array_size,
			  const struct kfsw_param_value *value)
{
	if (type != value->type) {
		return -EMSGSIZE;
	}
	if (type == KFSW_PARAM_STRING) {
		/* The first terminator must be the last byte claimed by the caller. */
		if ((value->size == 0U) || (value->size > array_size) ||
		    (value->size > sizeof(value->text)) ||
		    (memchr(value->text, '\0', value->size) != &value->text[value->size - 1U])) {
			return -EMSGSIZE;
		}
		return 0;
	}
	if (type == KFSW_PARAM_DATA) {
		if ((value->size == 0U) || (value->size != array_size) ||
		    (value->size > sizeof(value->bytes))) {
			return -EMSGSIZE;
		}
		return 0;
	}

	size_t width = kfsw_param_scalar_size(type);

	if ((width == 0U) || (array_size != 1U)) {
		return -ENOTSUP;
	}
	return value->size == width ? 0 : -EMSGSIZE;
}

/* strtoul and strtoull accept a leading minus and negate in unsigned arithmetic. */
static bool has_minus_sign(const char *text)
{
	while (isspace((unsigned char)*text)) {
		text++;
	}
	return *text == '-';
}

/* Check syntax first so an overflowing prefix cannot hide trailing junk. */
static int conversion_status(const char *text, const char *end)
{
	if ((end == text) || (*end != '\0')) {
		return -EINVAL;
	}
	if (errno == ERANGE) {
		return -ERANGE;
	}
	return errno == 0 ? 0 : -EINVAL;
}

int kfsw_param_parse_text(const char *text, struct kfsw_param_value *value)
{
	char *end = NULL;
	unsigned long long unsigned_value = 0U;
	long long signed_value = 0;

	if ((text == NULL) || (value == NULL)) {
		return -EINVAL;
	}
	errno = 0;
	switch (value->type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_U16:
	case KFSW_PARAM_U32:
	case KFSW_PARAM_U64:
	case KFSW_PARAM_X8:
	case KFSW_PARAM_X16:
	case KFSW_PARAM_X32:
	case KFSW_PARAM_X64:
		if (has_minus_sign(text)) {
			return -ERANGE;
		}
		unsigned_value = strtoull(text, &end, 0);
		break;
	case KFSW_PARAM_I8:
	case KFSW_PARAM_I16:
	case KFSW_PARAM_I32:
	case KFSW_PARAM_I64:
		signed_value = strtoll(text, &end, 0);
		break;
#if CONFIG_KFSW_PARAM_FLOAT
	case KFSW_PARAM_FLOAT: {
		float parsed = strtof(text, &end);
		int status = conversion_status(text, end);

		if (status != 0) {
			return status;
		}
		value->scalar.f32 = parsed;
		return 0;
	}
	case KFSW_PARAM_DOUBLE: {
		double parsed = strtod(text, &end);
		int status = conversion_status(text, end);

		if (status != 0) {
			return status;
		}
		value->scalar.f64 = parsed;
		return 0;
	}
#endif
	case KFSW_PARAM_STRING: {
		size_t length = 0U;

		while ((length + 1U < sizeof(value->text)) && (text[length] != '\0')) {
			value->text[length] = text[length];
			length++;
		}
		if (text[length] != '\0') {
			return -EMSGSIZE;
		}
		value->text[length] = '\0';
		value->size = length + 1U;
		return 0;
	}
	case KFSW_PARAM_DATA: {
		/* Comma-separated, with the declared number of elements. */
		const char *cursor = text;
		size_t count = 0U;

		for (;;) {
			unsigned long element;

			if (count == sizeof(value->bytes)) {
				return -EMSGSIZE;
			}
			if (has_minus_sign(cursor)) {
				return -EINVAL;
			}
			errno = 0;
			element = strtoul(cursor, &end, 0);
			if ((errno == ERANGE) || (end == cursor) || (element > UINT8_MAX)) {
				return -EINVAL;
			}
			value->bytes[count++] = (uint8_t)element;
			if (*end == '\0') {
				break;
			}
			if ((*end != ',') || (end[1] == '\0')) {
				return -EINVAL;
			}
			cursor = end + 1;
		}
		value->size = count;
		return 0;
	}
	case KFSW_PARAM_INVALID:
	default:
		return -ENOTSUP;
	}

	int status = conversion_status(text, end);

	if (status != 0) {
		return status;
	}
	switch (value->type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_X8:
		if (unsigned_value > UINT8_MAX) {
			return -ERANGE;
		}
		value->scalar.u8 = (uint8_t)unsigned_value;
		break;
	case KFSW_PARAM_U16:
	case KFSW_PARAM_X16:
		if (unsigned_value > UINT16_MAX) {
			return -ERANGE;
		}
		value->scalar.u16 = (uint16_t)unsigned_value;
		break;
	case KFSW_PARAM_U32:
	case KFSW_PARAM_X32:
		if (unsigned_value > UINT32_MAX) {
			return -ERANGE;
		}
		value->scalar.u32 = (uint32_t)unsigned_value;
		break;
	case KFSW_PARAM_U64:
	case KFSW_PARAM_X64:
		value->scalar.u64 = (uint64_t)unsigned_value;
		break;
	case KFSW_PARAM_I8:
		if ((signed_value < INT8_MIN) || (signed_value > INT8_MAX)) {
			return -ERANGE;
		}
		value->scalar.i8 = (int8_t)signed_value;
		break;
	case KFSW_PARAM_I16:
		if ((signed_value < INT16_MIN) || (signed_value > INT16_MAX)) {
			return -ERANGE;
		}
		value->scalar.i16 = (int16_t)signed_value;
		break;
	case KFSW_PARAM_I32:
		if ((signed_value < INT32_MIN) || (signed_value > INT32_MAX)) {
			return -ERANGE;
		}
		value->scalar.i32 = (int32_t)signed_value;
		break;
	case KFSW_PARAM_I64:
		value->scalar.i64 = (int64_t)signed_value;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

const char *kfsw_param_band_name(uint8_t table)
{
	if ((table >= KFSW_PARAM_TABLE_CORE_FIRST) && (table <= KFSW_PARAM_TABLE_CORE_LAST)) {
		return "core";
	}
	if ((table >= KFSW_PARAM_TABLE_SERVICE_FIRST) && (table <= KFSW_PARAM_TABLE_SERVICE_LAST)) {
		return "service";
	}
	if ((table >= KFSW_PARAM_TABLE_MODULE_FIRST) && (table <= KFSW_PARAM_TABLE_MODULE_LAST)) {
		return "module";
	}
	return "invalid";
}

/*
 * One letter per property, like libparam's mask:
 *
 *   r  read-only
 *   w  writable
 *   p  persistent, so it survives a reset
 *   b  boot: the write is read when the node next starts
 *
 * Without "b" a value applies as soon as it is set.
 */
const char *kfsw_param_mode_name(uint32_t flags)
{
	const bool persistent = (flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U;

	/* String literals, so the shell and the CSP server can both call this. */
	if ((flags & KFSW_PARAM_FLAG_READ_ONLY) != 0U) {
		/* A read-only value is never applied, so "b" would say nothing. */
		return persistent ? "rp" : "r";
	}
	if ((flags & KFSW_PARAM_FLAG_LIVE) != 0U) {
		return persistent ? "wp" : "w";
	}
	return persistent ? "wpb" : "wb";
}

const char *kfsw_param_type_name(enum kfsw_param_type type)
{
	switch (type) {
	case KFSW_PARAM_U8:
		return "u8";
	case KFSW_PARAM_U16:
		return "u16";
	case KFSW_PARAM_U32:
		return "u32";
	case KFSW_PARAM_U64:
		return "u64";
	case KFSW_PARAM_I8:
		return "i8";
	case KFSW_PARAM_I16:
		return "i16";
	case KFSW_PARAM_I32:
		return "i32";
	case KFSW_PARAM_I64:
		return "i64";
	case KFSW_PARAM_X8:
		return "x8";
	case KFSW_PARAM_X16:
		return "x16";
	case KFSW_PARAM_X32:
		return "x32";
	case KFSW_PARAM_X64:
		return "x64";
	case KFSW_PARAM_FLOAT:
		return "float";
	case KFSW_PARAM_DOUBLE:
		return "double";
	case KFSW_PARAM_STRING:
		return "string";
	case KFSW_PARAM_DATA:
		return "data";
	case KFSW_PARAM_INVALID:
	default:
		return "invalid";
	}
}
