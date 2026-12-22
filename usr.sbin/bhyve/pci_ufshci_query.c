/*-
 * Copyright (c) 2023 Samsung Electronics Co., Ltd. All rights reserved.
 * Written by Jeuk Kim <jeuk20.kim@samsung.com>
 *
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* UFS query requests: descriptors, attributes and flags. */

#include <sys/param.h>
#include <sys/endian.h>

#include <pthread.h>
#include <string.h>

#include "pci_ufshci.h"

/* The operations that a flag or an attribute supports */
#define	UFS_READ		0x01
#define	UFS_SET			0x02
#define	UFS_CLEAR		0x04
#define	UFS_TOGGLE		0x08
#define	UFS_WRITE		0x10
/* Their other access properties, UFS 2.2 tables 14-24 and 14-26 */
#define	UFS_ONCE		0x20	/* write once and power on reset */
#define	UFS_RESET		0x40	/* set to the default by any reset */
#define	UFS_RESET_EP		0x80	/* only by an EndPointReset */

#define	UFS_WRITE_FLAG		(UFS_SET | UFS_CLEAR | UFS_TOGGLE)

/* bPurgeStatus */
#define	UFS_PURGE_QUEUE_BUSY	0x04	/* a logical unit queue is not empty */
#define	UFS_PURGE_FAILED	0x05	/* general failure */

#define	UFS_NO_HIGH_PRIORITY	0x7f
#define	UFS_QUEUE_DEPTH		64
#define	UFS_RTT_CAP		32	/* as in CAP.NORTT */
#define	UFS_LOG_BLOCK_SIZE	12	/* log2 of UFS_BLOCK_SIZE */
#define	UFS_MAX_CONTEXTS	5	/* the smallest valid number */
#define	UFS_NUM_CONTEXT_IDS	15

/* Geometry, in units of 512 bytes.  An allocation unit is 4 MB. */
#define	UFS_SECTOR_SIZE		512
#define	UFS_SECTORS_PER_BLOCK	(UFS_BLOCK_SIZE / UFS_SECTOR_SIZE)
#define	UFS_SEGMENT_SIZE	1024
#define	UFS_ALLOC_UNIT_SEGMENTS	8
#define	UFS_ALLOC_UNIT_SIZE	(UFS_SEGMENT_SIZE * UFS_ALLOC_UNIT_SEGMENTS)
#define	UFS_MAX_BUFFER_SIZE	128

#define	UFS_MEM_NORMAL		0x0001
#define	UFS_MEM_RPMB		0x8000
#define	UFS_MEM_TYPE_RPMB	0x0f
#define	UFS_RPMB_LOG_BLOCK_SIZE	8

/*
 * The part of the configuration descriptor for one LU, UFS 2.2 table 14-12.
 * The structure for it in ufshci.h is a byte too long.
 */
#define	UFS_CONFIG_LU_OFFSET	22
#define	UFS_CONFIG_LU_SIZE	26
#define	UFS_CONFIG_SIZE		\
	(UFS_CONFIG_LU_OFFSET + UFS_MAX_LU * UFS_CONFIG_LU_SIZE)

/* Indexes of the string descriptors */
enum ufs_string {
	UFS_STRING_MANUFACTURER,
	UFS_STRING_PRODUCT,
	UFS_STRING_SERIAL,
	UFS_STRING_OEM_ID,
	UFS_STRING_REVISION,
};

/*
 * UFS 2.2 table 14-25.  The flags that are left out are reserved or belong to
 * a feature that dExtendedUFSFeaturesSupport does not report.
 */
static const struct ufs_flag {
	uint8_t		access;
	bool		def;
} ufs_flags[UFS_NFLAGS] = {
	[UFSHCI_FLAG_F_DEVICE_INIT] = {
		.access = UFS_READ | UFS_SET | UFS_RESET,
	},
	[UFSHCI_FLAG_F_PERMANENT_WP_EN] = {
		.access = UFS_READ | UFS_WRITE_FLAG | UFS_ONCE,
	},
	[UFSHCI_FLAS_F_POWER_ON_WP_EN] = {
		.access = UFS_READ | UFS_WRITE_FLAG | UFS_ONCE,
	},
	[UFSHCI_FLAG_F_BACKGROUND_OPS_EN] = {
		.access = UFS_READ | UFS_WRITE_FLAG | UFS_RESET,
		.def = true,
	},
	[UFSHCI_FLAG_F_PURGE_ENABLE] = {
		.access = UFS_WRITE_FLAG | UFS_RESET,
	},
	/* An EndPointReset starts the removal, which ends at once. */
	[UFSHCI_FLAG_F_PHY_RESOURCE_REMOVAL] = {
		.access = UFS_READ | UFS_SET | UFS_RESET_EP,
	},
	[UFSHCI_FLAG_F_BUSY_RTC] = {
		.access = UFS_READ,
	},
	[UFSHCI_FLAG_F_PERMANENTLY_DISABLE_FW_UPDATE] = {
		.access = UFS_READ | UFS_WRITE_FLAG | UFS_ONCE,
	},
};

/* UFS 2.2 table 14-27, with the same rule for what is left out */
static const struct ufs_attr {
	uint8_t		access;
	uint8_t		max_index;
	uint8_t		min_selector;
	uint8_t		max_selector;
	uint32_t	def;
	uint32_t	max;		/* the largest value to write */
} ufs_attrs[UFS_NATTRS] = {
	[UFSHCI_ATTR_B_BOOT_LUN_EN] = {
		.access = UFS_READ | UFS_WRITE,
		.max = 2,
	},
	[UFSHCI_ATTR_B_CURRENT_POWER_MODE] = {
		.access = UFS_READ | UFS_RESET,
		.def = UFS_POWER_ACTIVE,
	},
	[UFSHCI_ATTR_B_ACTIVE_ICC_LEVEL] = {
		.access = UFS_READ | UFS_WRITE | UFS_RESET,
		.max = 0x0f,
	},
	[UFSHCI_ATTR_B_OUT_OF_ORDER_DATA_EN] = {
		.access = UFS_READ | UFS_WRITE | UFS_ONCE,
		.max = 1,
	},
	[UFSHCI_ATTR_B_BACKGROUND_OP_STATUS] = {
		.access = UFS_READ,
	},
	[UFSHCI_ATTR_B_PURGE_STATUS] = {
		.access = UFS_READ | UFS_RESET,
	},
	[UFSHCI_ATTR_B_MAX_DATA_IN_SIZE] = {
		.access = UFS_READ | UFS_WRITE,
		.def = UFS_MAX_BUFFER_SIZE,
		.max = UFS_MAX_BUFFER_SIZE,
	},
	[UFSHCI_ATTR_B_MAX_DATA_OUT_SIZE] = {
		.access = UFS_READ | UFS_WRITE,
		.def = UFS_MAX_BUFFER_SIZE,
		.max = UFS_MAX_BUFFER_SIZE,
	},
	[UFSHCI_ATTR_D_DYN_CAP_NEEDED] = {
		.access = UFS_READ,
		.max_index = UFS_MAX_LU - 1,
	},
	[UFSHCI_ATTR_B_REF_CLK_FREQ] = {
		.access = UFS_READ | UFS_WRITE,
		.def = 1,		/* 26 MHz */
		.max = 3,
	},
	/* Locked, because only the bhyve configuration sets up the LUs. */
	[UFSHCI_ATTR_B_CONFIG_DESCR_LOCK] = {
		.access = UFS_READ | UFS_WRITE | UFS_ONCE,
		.def = 1,
		.max = 1,
	},
	[UFSHCI_ATTR_B_MAX_NUM_OF_RTT] = {
		.access = UFS_READ | UFS_WRITE,
		.def = 2,
		.max = UFS_RTT_CAP,
	},
	[UFSHCI_ATTR_W_EXCEPTION_EVENT_CONTROL] = {
		.access = UFS_READ | UFS_WRITE | UFS_RESET,
		.max = UINT16_MAX,
	},
	[UFSHCI_ATTR_W_EXCEPTION_EVENT_STATUS] = {
		.access = UFS_READ,
	},
	[UFSHCI_ATTR_D_SECONDS_PASSED] = {
		.access = UFS_WRITE,
		.max = UINT32_MAX,
	},
	/* wContextCapabilities is 0, so a context can only be closed. */
	[UFSHCI_ATTR_W_CONTEXT_CONF] = {
		.access = UFS_READ | UFS_WRITE,
		.max_index = UFS_MAX_LU - 1,
		.min_selector = 1,
		.max_selector = UFS_NUM_CONTEXT_IDS,
	},
	/* Not in UFS 2.2.  The model has no clock that needs time to stop. */
	[UFSHCI_ATTR_B_REF_CLK_GATING_WAIT_TIME] = {
		.access = UFS_READ,
	},
};

/*
 * UFS 4.1 qTimestamp.  It is not in the table, because it has 8 bytes and the
 * model does not keep the time.
 */
static const struct ufs_attr ufs_timestamp = {
	.access = UFS_WRITE,
};

/* Checks that op is valid for a flag or an attribute with these properties. */
static uint8_t
ufs_check_access(uint8_t access, uint8_t op)
{

	if (access == 0)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_IDN);
	if ((access & op) == 0)
		return (op == UFS_READ ?
		    UFSHCI_QUERY_RESP_CODE_PARAMETER_NOT_READABLE :
		    UFSHCI_QUERY_RESP_CODE_PARAMETER_NOT_WRITEABLE);
	return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
}

static uint8_t
ufs_write_flag(struct ufs_dev *dev, uint8_t idn, bool value)
{

	if ((ufs_flags[idn].access & UFS_ONCE) != 0 &&
	    (dev->flags_written & (1u << idn)) != 0)
		return (UFSHCI_QUERY_RESP_CODE_PARAMETER_ALREADY_WRITTEN);

	switch (idn) {
	case UFSHCI_FLAG_F_DEVICE_INIT:
		/* The initialization ends at once, which clears the flag. */
		break;
	case UFSHCI_FLAG_F_PURGE_ENABLE:
		if (!value)
			break;
		if (ufs_scsi_busy(dev)) {
			dev->attrs[UFSHCI_ATTR_B_PURGE_STATUS] =
			    UFS_PURGE_QUEUE_BUSY;
			return (UFSHCI_QUERY_RESP_CODE_GENERAL_FAILURE);
		}
		/* The data on the host cannot be purged. */
		dev->attrs[UFSHCI_ATTR_B_PURGE_STATUS] = UFS_PURGE_FAILED;
		break;
	default:
		dev->flags[idn] = value;
		break;
	}
	dev->flags_written |= 1u << idn;
	return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
}

static uint8_t
ufs_query_flag(struct ufs_dev *dev, const struct ufshci_query_request_upiu *req,
    struct ufshci_query_response_upiu *resp, uint8_t op)
{
	uint8_t code, idn;
	bool value;

	idn = req->idn;
	if (idn >= nitems(ufs_flags))
		return (UFSHCI_QUERY_RESP_CODE_INVALID_IDN);
	code = ufs_check_access(ufs_flags[idn].access, op);
	if (code != UFSHCI_QUERY_RESP_CODE_SUCCESS)
		return (code);
	if (req->index != 0)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_INDEX);
	if (req->selector != 0)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_SELECTOR);

	if (op == UFS_READ) {
		value = dev->flags[idn];
	} else {
		value = op == UFS_SET ||
		    (op == UFS_TOGGLE && !dev->flags[idn]);
		code = ufs_write_flag(dev, idn, value);
		if (code != UFSHCI_QUERY_RESP_CODE_SUCCESS)
			return (code);
	}
	resp->flag_value = value;
	return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
}

static uint32_t
ufs_read_attr(struct ufs_dev *dev, uint8_t idn)
{
	uint32_t value;

	value = dev->attrs[idn];
	/* The result of a purge is reported once. */
	if (idn == UFSHCI_ATTR_B_PURGE_STATUS)
		dev->attrs[idn] = 0;
	return (value);
}

static uint8_t
ufs_write_attr(struct ufs_dev *dev, uint8_t idn, uint32_t value)
{

	if ((ufs_attrs[idn].access & UFS_ONCE) != 0 &&
	    (dev->attrs_written & (1u << idn)) != 0)
		return (UFSHCI_QUERY_RESP_CODE_PARAMETER_ALREADY_WRITTEN);
	if (value > ufs_attrs[idn].max)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_VALUE);
	/* UFS 2.2 table 14-27, note 8 */
	if ((idn == UFSHCI_ATTR_B_MAX_DATA_IN_SIZE ||
	    idn == UFSHCI_ATTR_B_MAX_DATA_OUT_SIZE ||
	    idn == UFSHCI_ATTR_B_MAX_NUM_OF_RTT) && ufs_scsi_busy(dev))
		return (UFSHCI_QUERY_RESP_CODE_GENERAL_FAILURE);
	dev->attrs[idn] = value;
	dev->attrs_written |= 1u << idn;
	return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
}

static uint8_t
ufs_query_attr(struct ufs_dev *dev, const struct ufshci_query_request_upiu *req,
    struct ufshci_query_response_upiu *resp, uint8_t op)
{
	const struct ufs_attr *attr;
	uint32_t value;
	uint8_t code, idn;

	idn = req->idn;
	if (idn == UFS_IDN_TIMESTAMP)
		attr = &ufs_timestamp;
	else if (idn < nitems(ufs_attrs))
		attr = &ufs_attrs[idn];
	else
		return (UFSHCI_QUERY_RESP_CODE_INVALID_IDN);
	code = ufs_check_access(attr->access, op);
	if (code != UFSHCI_QUERY_RESP_CODE_SUCCESS)
		return (code);
	if (req->index > attr->max_index)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_INDEX);
	if (req->selector < attr->min_selector ||
	    req->selector > attr->max_selector)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_SELECTOR);

	if (attr == &ufs_timestamp) {
		/* Only a write gets here.  The response repeats the value. */
		resp->value_64 = req->value_64;
		return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
	}
	if (op == UFS_READ) {
		value = ufs_read_attr(dev, idn);
	} else {
		value = be32toh(req->value_32);
		code = ufs_write_attr(dev, idn, value);
		if (code != UFSHCI_QUERY_RESP_CODE_SUCCESS)
			return (code);
	}
	resp->value_32 = htobe32(value);
	return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
}

/* The size of an LU in allocation units */
static uint64_t
ufs_alloc_units(const struct ufs_lu_info *lu)
{

	return (howmany(lu->blocks,
	    UFS_ALLOC_UNIT_SIZE / UFS_SECTORS_PER_BLOCK));
}

static void
ufs_device_desc(struct ufs_dev *dev, struct ufshci_device_descriptor *desc)
{
	int lun;

	desc->bLength = sizeof(*desc);
	desc->bDescriptorIDN = UFSHCI_DESC_TYPE_DEVICE;
	desc->bDeviceSubClass = 0x01;		/* embedded, not bootable */
	for (lun = 0; lun < UFS_MAX_LU; lun++)
		if (ufs_dev_lu_info(dev, lun)->present)
			desc->bNumberLU++;
	desc->bNumberWLU = UFS_NUM_WLU;
	desc->bInitPowerMode = 0x01;		/* Active */
	desc->bHighPriorityLUN = UFS_NO_HIGH_PRIORITY;
	desc->bSecurityLU = 0;			/* no RPMB commands */
	desc->wSpecVersion = htobe16(0x0410);
	desc->wManufactureDate = htobe16(0x1226);	/* December 2026 */
	desc->iManufacturerName = UFS_STRING_MANUFACTURER;
	desc->iProductName = UFS_STRING_PRODUCT;
	desc->iSerialNumber = UFS_STRING_SERIAL;
	desc->iOemID = UFS_STRING_OEM_ID;
	desc->iProductRevisionLevel = UFS_STRING_REVISION;
	/* No vendor, so that no guest applies a vendor quirk */
	desc->wManufacturerID = 0;
	desc->bUD0BaseOffset = UFS_CONFIG_LU_OFFSET;
	desc->bUDConfigPLength = UFS_CONFIG_LU_SIZE;
	desc->bDeviceRTTCap = UFS_RTT_CAP;
	desc->bQueueDepth = UFS_QUEUE_DEPTH;
	desc->bNumSecureWPArea = UFS_MAX_LU;	/* at least bNumberLU */
}

static void
ufs_configuration_desc(struct ufs_dev *dev, uint8_t *desc)
{
	const struct ufs_lu_info *lu;
	uint8_t *unit;
	int lun;

	desc[0] = UFS_CONFIG_SIZE;
	desc[1] = UFSHCI_DESC_TYPE_CONFIGURATION;
	desc[5] = 0x01;				/* bInitPowerMode */
	desc[6] = UFS_NO_HIGH_PRIORITY;		/* bHighPriorityLUN */
	for (lun = 0; lun < UFS_MAX_LU; lun++) {
		lu = ufs_dev_lu_info(dev, lun);
		unit = &desc[UFS_CONFIG_LU_OFFSET + lun * UFS_CONFIG_LU_SIZE];
		unit[0] = lu->present;		/* bLUEnable */
		unit[2] = lu->ro ? kPermanentWriteProtect : kNoWriteProtect;
		be32enc(&unit[4],		/* dNumAllocUnits */
		    MIN(ufs_alloc_units(lu), UINT32_MAX));
		unit[9] = UFS_LOG_BLOCK_SIZE;	/* bLogicalBlockSize */
		unit[10] = lu->unmap ? 0x02 : 0; /* bProvisioningType */
	}
}

static void
ufs_geometry_desc(struct ufs_dev *dev, struct ufshci_geometry_descriptor *desc)
{
	uint64_t units;
	int lun;

	units = 0;
	for (lun = 0; lun < UFS_MAX_LU; lun++)
		units += ufs_alloc_units(ufs_dev_lu_info(dev, lun));

	desc->bLength = sizeof(*desc);
	desc->bDescriptorIDN = UFSHCI_DESC_TYPE_GEOMETRY;
	desc->qTotalRawDeviceCapacity = htobe64(units * UFS_ALLOC_UNIT_SIZE);
	desc->bMaxNumberLU = 0;			/* 8 LUs */
	desc->dSegmentSize = htobe32(UFS_SEGMENT_SIZE);
	desc->bAllocationUnitSize = UFS_ALLOC_UNIT_SEGMENTS;
	desc->bMinAddrBlockSize = UFS_SECTORS_PER_BLOCK;
	desc->bOptimalReadBlockSize = UFS_SECTORS_PER_BLOCK;
	desc->bOptimalWriteBlockSize = UFS_SECTORS_PER_BLOCK;
	desc->bMaxInBufferSize = UFS_MAX_BUFFER_SIZE;
	desc->bMaxOutBufferSize = UFS_MAX_BUFFER_SIZE;
	desc->bMaxContexIDNumber = UFS_MAX_CONTEXTS;
	desc->wSupportedMemoryTypes = htobe16(UFS_MEM_NORMAL | UFS_MEM_RPMB);
}

static bool
ufs_unit_desc(struct ufs_dev *dev, uint8_t lun, uint8_t *buf)
{
	const struct ufs_lu_info *lu;
	struct ufshci_rpmb_unit_descriptor *rpmb;
	struct ufshci_unit_descriptor *desc;

	if (lun == UFSHCI_WLUN_RPMB) {
		/* The model has no RPMB commands, so this LU has no blocks. */
		rpmb = (void *)buf;
		rpmb->bLength = sizeof(*rpmb);
		rpmb->bDescriptorIDN = UFSHCI_DESC_TYPE_UNIT;
		rpmb->bUnitIndex = lun;
		rpmb->bLUEnable = 1;
		rpmb->bMemoryType = UFS_MEM_TYPE_RPMB;
		rpmb->bLogicalBlockSize = UFS_RPMB_LOG_BLOCK_SIZE;
		return (true);
	}
	if (lun >= UFS_MAX_LU)
		return (false);

	/* An LU that is absent has a descriptor as well, with bLUEnable 0. */
	lu = ufs_dev_lu_info(dev, lun);
	desc = (void *)buf;
	desc->bLength = sizeof(*desc);
	desc->bDescriptorIDN = UFSHCI_DESC_TYPE_UNIT;
	desc->bUnitIndex = lun;
	desc->bLUEnable = lu->present;
	desc->bLUQueueDepth = 0;		/* all share bQueueDepth */
	desc->bLUWriteProtect = lu->ro ? kPermanentWriteProtect :
	    kNoWriteProtect;
	desc->bLogicalBlockSize = UFS_LOG_BLOCK_SIZE;
	desc->qLogicalBlockCount = htobe64(lu->blocks);
	desc->dEraseBlockSize = htobe32(lu->present ? 1 : 0);
	desc->bProvisioningType = lu->unmap ? 0x02 : 0;
	desc->qPhyMemResourceCount = htobe64(lu->blocks);
	return (true);
}

/* Some strings have a fixed width, that of their INQUIRY field. */
static bool
ufs_string_desc(struct ufs_dev *dev, uint8_t index, uint8_t *desc)
{
	const char *str;
	size_t i, len, width;

	width = 0;
	switch (index) {
	case UFS_STRING_MANUFACTURER:
		str = UFS_VENDOR;
		width = 8;
		break;
	case UFS_STRING_PRODUCT:
		str = UFS_PRODUCT;
		width = 16;
		break;
	case UFS_STRING_SERIAL:
		str = dev->serial;
		break;
	case UFS_STRING_OEM_ID:
		str = "";
		break;
	case UFS_STRING_REVISION:
		str = UFS_REVISION;
		width = 4;
		break;
	default:
		return (false);
	}

	len = strlen(str);
	width = MAX(width, len);
	desc[0] = 2 + width * 2;
	desc[1] = UFSHCI_DESC_TYPE_STRING;
	for (i = 0; i < width; i++)
		be16enc(&desc[2 + i * 2], i < len ? (uint8_t)str[i] : ' ');
	return (true);
}

static void
ufs_interconnect_desc(struct ufshci_interconnect_descriptor *desc)
{

	desc->bLength = sizeof(*desc);
	desc->bDescriptorIDN = UFSHCI_DESC_TYPE_INTERCONNECT;
	desc->bcdUniproVersion = htobe16(0x0200);
	desc->bcdMphyVersion = htobe16(0x0500);
}

static uint8_t
ufs_read_desc(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_query_request_upiu *req = (const void *)t->req;
	struct ufshci_query_response_upiu *resp = (void *)t->resp;
	uint8_t desc[UFSHCI_QUERY_DATA_SEGMENT_SIZE] = { 0 };
	uint16_t len;
	bool valid;

	valid = req->index == 0;
	switch (req->idn) {
	case UFSHCI_DESC_TYPE_DEVICE:
		ufs_device_desc(dev, (void *)desc);
		break;
	case UFSHCI_DESC_TYPE_CONFIGURATION:
		ufs_configuration_desc(dev, desc);
		break;
	case UFSHCI_DESC_TYPE_UNIT:
		valid = ufs_unit_desc(dev, req->index, desc);
		break;
	case UFSHCI_DESC_TYPE_INTERCONNECT:
		ufs_interconnect_desc((void *)desc);
		break;
	case UFSHCI_DESC_TYPE_STRING:
		valid = ufs_string_desc(dev, req->index, desc);
		break;
	case UFSHCI_DESC_TYPE_GEOMETRY:
		ufs_geometry_desc(dev, (void *)desc);
		break;
	case UFSHCI_DESC_TYPE_POWER:
		/* The current of each ICC level is not known. */
		desc[0] = sizeof(struct ufshci_power_parameters_descriptor);
		desc[1] = UFSHCI_DESC_TYPE_POWER;
		break;
	case UFSHCI_DESC_TYPE_DEVICE_HEALTH:
		/* 0 also means that there is no information. */
		desc[0] = sizeof(struct ufshci_device_healthd_descriptor);
		desc[1] = UFSHCI_DESC_TYPE_DEVICE_HEALTH;
		break;
	default:
		return (UFSHCI_QUERY_RESP_CODE_INVALID_IDN);
	}
	if (!valid)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_INDEX);
	if (req->selector != 0)
		return (UFSHCI_QUERY_RESP_CODE_INVALID_SELECTOR);

	/* desc[0] is the size of the descriptor. */
	len = MIN(be16toh(req->length), desc[0]);
	memcpy(resp->command_data, desc, len);
	resp->length = htobe16(len);
	resp->header.data_segment_length = htobe16(len);
	/* The data segment is padded to a multiple of 4 bytes. */
	t->resp_len += roundup2(len, 4);
	return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
}

/* The LUs are set up with the bhyve configuration, not by the guest. */
static uint8_t
ufs_write_desc(const struct ufshci_query_request_upiu *req)
{

	switch (req->idn) {
	case UFSHCI_DESC_TYPE_DEVICE:
	case UFSHCI_DESC_TYPE_CONFIGURATION:
	case UFSHCI_DESC_TYPE_UNIT:
	case UFSHCI_DESC_TYPE_INTERCONNECT:
	case UFSHCI_DESC_TYPE_STRING:
	case UFSHCI_DESC_TYPE_GEOMETRY:
	case UFSHCI_DESC_TYPE_POWER:
	case UFSHCI_DESC_TYPE_DEVICE_HEALTH:
		return (UFSHCI_QUERY_RESP_CODE_PARAMETER_NOT_WRITEABLE);
	default:
		return (UFSHCI_QUERY_RESP_CODE_INVALID_IDN);
	}
}

static uint8_t
ufs_query_read(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_query_request_upiu *req = (const void *)t->req;
	struct ufshci_query_response_upiu *resp = (void *)t->resp;

	switch (req->opcode) {
	case UFSHCI_QUERY_OPCODE_NOP:
		return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
	case UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR:
		return (ufs_read_desc(dev, t));
	case UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE:
		return (ufs_query_attr(dev, req, resp, UFS_READ));
	case UFSHCI_QUERY_OPCODE_READ_FLAG:
		return (ufs_query_flag(dev, req, resp, UFS_READ));
	default:
		return (UFSHCI_QUERY_RESP_CODE_INVALID_OPCODE);
	}
}

static uint8_t
ufs_query_write(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_query_request_upiu *req = (const void *)t->req;
	struct ufshci_query_response_upiu *resp = (void *)t->resp;

	switch (req->opcode) {
	case UFSHCI_QUERY_OPCODE_NOP:
		return (UFSHCI_QUERY_RESP_CODE_SUCCESS);
	case UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR:
		return (ufs_write_desc(req));
	case UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE:
		return (ufs_query_attr(dev, req, resp, UFS_WRITE));
	case UFSHCI_QUERY_OPCODE_SET_FLAG:
		return (ufs_query_flag(dev, req, resp, UFS_SET));
	case UFSHCI_QUERY_OPCODE_CLEAR_FLAG:
		return (ufs_query_flag(dev, req, resp, UFS_CLEAR));
	case UFSHCI_QUERY_OPCODE_TOGGLE_FLAG:
		return (ufs_query_flag(dev, req, resp, UFS_TOGGLE));
	default:
		return (UFSHCI_QUERY_RESP_CODE_INVALID_OPCODE);
	}
}

void
ufs_query_exec(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_query_request_upiu *req = (const void *)t->req;
	struct ufshci_query_response_upiu *resp;
	uint8_t code;

	resp = ufs_dev_response(t, UFSHCI_UPIU_TRANSACTION_CODE_QUERY_RESPONSE);
	resp->header.ext_iid_or_function = req->header.ext_iid_or_function;
	resp->opcode = req->opcode;
	resp->idn = req->idn;
	resp->index = req->index;
	resp->selector = req->selector;

	pthread_mutex_lock(&dev->mtx);
	switch (req->header.ext_iid_or_function) {
	case UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST:
		code = ufs_query_read(dev, t);
		break;
	case UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST:
		code = ufs_query_write(dev, t);
		break;
	default:
		code = UFSHCI_QUERY_RESP_CODE_GENERAL_FAILURE;
		break;
	}
	pthread_mutex_unlock(&dev->mtx);
	resp->header.response = code;
}

/* Sets the defaults of those flags and attributes that have a property. */
static void
ufs_query_defaults(struct ufs_dev *dev, uint8_t property)
{
	size_t i;

	for (i = 0; i < nitems(ufs_flags); i++)
		if ((ufs_flags[i].access & property) != 0)
			dev->flags[i] = ufs_flags[i].def;
	for (i = 0; i < nitems(ufs_attrs); i++)
		if ((ufs_attrs[i].access & property) != 0)
			dev->attrs[i] = ufs_attrs[i].def;
}

/* The state after power on */
void
ufs_query_init(struct ufs_dev *dev)
{
	int lun;

	ufs_query_defaults(dev, 0xff);
	dev->attrs_written = 1u << UFSHCI_ATTR_B_CONFIG_DESCR_LOCK;
	/* A guest must not clear it, UFS 2.2 section 12.3.2. */
	for (lun = 0; lun < UFS_MAX_LU; lun++) {
		if (!ufs_dev_lu_info(dev, lun)->ro)
			continue;
		dev->flags[UFSHCI_FLAG_F_PERMANENT_WP_EN] = true;
		dev->flags_written |= 1u << UFSHCI_FLAG_F_PERMANENT_WP_EN;
	}
}

/* UFS 2.2 table 7-3 */
void
ufs_query_reset(struct ufs_dev *dev, enum ufs_reset kind)
{

	pthread_mutex_lock(&dev->mtx);
	ufs_query_defaults(dev, kind == UFS_RESET_ENDPOINT ?
	    UFS_RESET | UFS_RESET_EP : UFS_RESET);
	pthread_mutex_unlock(&dev->mtx);
}
