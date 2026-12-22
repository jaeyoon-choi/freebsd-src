/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* Logical units of the UFS device and their SCSI commands */

#include <sys/param.h>
#include <sys/endian.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "config.h"
#include "debug.h"
#include "pci_emul.h"
#include "pci_ufshci.h"

/* Flags of a Response UPIU, UFS 2.2 table 10-14 */
#define	UFS_RESP_FLAG_U		0x20
#define	UFS_RESP_FLAG_O		0x40

#define	UFS_SENSE_LEN		18
#define	UFS_T_WLUN		0x1e	/* device type in INQUIRY data */
#define	UFS_WRITE_BUFFER_SIZE	UFS_BLOCK_SIZE

/* Block limits of UNMAP.  blockif_delete() takes one range. */
#define	UFS_UNMAP_MAX_BLOCKS	1048576
#define	UFS_UNMAP_MAX_DESCS	1
/*
 * The most that one block_if request of an UNMAP deletes, 32 MiB.  A reset
 * waits for running requests, and the FreeBSD driver gives up after 2 seconds.
 */
#define	UFS_UNMAP_IO_SIZE	(8192 * UFS_BLOCK_SIZE)

#define	UFS_GROUP_NUMBER_MASK	0x1f
#define	UFS_GROUP_SYSTEM_DATA	0x10	/* only for writes */
#define	UFS_PRE_FETCH_10	0x34
#define	UFS_SSS_NO_FLUSH	0x04	/* in START STOP UNIT */

/* Task attributes, UFS 2.2 table 10-7 */
#define	UFS_ATTR_SIMPLE		0
#define	UFS_ATTR_ORDERED	1
#define	UFS_ATTR_HEAD_OF_QUEUE	2

/* DEVICE SPECIFIC PARAMETER of the mode parameter header */
#define	UFS_MODE_WP		0x80
#define	UFS_MODE_DPOFUA		0x10

/* The kinds of LU, which differ in their commands */
#define	UFS_LU_DISK		0x01
#define	UFS_LU_REPORT_LUNS	0x02
#define	UFS_LU_BOOT		0x04
#define	UFS_LU_RPMB		0x08
#define	UFS_LU_DEVICE		0x10
#define	UFS_LU_ANY		0xff

/* UFS 2.2 table 10-59, in the order in which REPORT LUNS returns them */
static const struct {
	uint8_t	lun;
	uint8_t	kind;
} ufs_wluns[] = {
	{ UFSHCI_WLUN_REPORT_LUNS,	UFS_LU_REPORT_LUNS },
	{ UFSHCI_WLUN_BOOT,		UFS_LU_BOOT },
	{ UFSHCI_WLUN_RPMB,		UFS_LU_RPMB },
	{ UFSHCI_WLUN_UFS_DEVICE,	UFS_LU_DEVICE },
};
_Static_assert(nitems(ufs_wluns) == UFS_NUM_WLU, "wrong number of W-LUNs");

#define	UFS_MODE_PAGE_LEN(type)	(sizeof(struct type) - 2)
_Static_assert(sizeof(struct ufs_mode_pages) ==
    sizeof(struct scsi_da_rw_recovery_page) +
    sizeof(struct scsi_caching_page) + sizeof(struct scsi_control_page),
    "the mode pages must follow each other without padding");
_Static_assert(UFS_MAX_LU <= 8, "ufs_task.luns has too few bits");

/* UFS 2.2 tables 11-63, 11-65 and 11-67 */
static const struct ufs_mode_pages ufs_mode_default = {
	.rw_recovery = {
		.page_code = SMPH_PS | SMS_RW_ERROR_RECOVERY_PAGE,
		.page_length = UFS_MODE_PAGE_LEN(scsi_da_rw_recovery_page),
		.byte3 = SMS_RWER_AWRE,
	},
	.caching = {
		.page_code = SMPH_PS | SMS_CACHING_PAGE,
		.page_length = UFS_MODE_PAGE_LEN(scsi_caching_page),
		.flags1 = SCP_WCE,
	},
	.control = {
		.page_code = SMPH_PS | SMS_CONTROL_MODE_PAGE,
		.page_length = UFS_MODE_PAGE_LEN(scsi_control_page),
		.queue_flags = SCP_QUEUE_ALG_UNRESTRICTED,
	},
};

/* A bit is set where MODE SELECT can change it.  The headers are as above. */
static const struct ufs_mode_pages ufs_mode_changeable = {
	.rw_recovery = {
		.page_code = SMPH_PS | SMS_RW_ERROR_RECOVERY_PAGE,
		.page_length = UFS_MODE_PAGE_LEN(scsi_da_rw_recovery_page),
	},
	.caching = {
		.page_code = SMPH_PS | SMS_CACHING_PAGE,
		.page_length = UFS_MODE_PAGE_LEN(scsi_caching_page),
		.flags1 = SCP_WCE | SCP_RCD,
	},
	.control = {
		.page_code = SMPH_PS | SMS_CONTROL_MODE_PAGE,
		.page_length = UFS_MODE_PAGE_LEN(scsi_control_page),
		.eca_and_aen = SCP_SWP,
	},
};

static void
ufs_scsi_init_lu(struct ufs_lu *lu, uint8_t lun, uint8_t kind,
    const struct ufs_lu_info *info, struct blockif_ctxt *bc)
{

	lu->lun = lun;
	lu->kind = kind;
	lu->info = info;
	lu->bc = bc;
	pthread_mutex_init(&lu->mtx, NULL);
	lu->ua = true;
	lu->mode = ufs_mode_default;
	lu->mode_saved = ufs_mode_default;
	TAILQ_INIT(&lu->waiting);
	TAILQ_INIT(&lu->running);
	TAILQ_INIT(&lu->tms);
	TAILQ_INIT(&lu->aborted);
	TAILQ_INIT(&lu->ending);
}

void
ufs_scsi_init(struct ufs_dev *dev)
{
	size_t i;

	for (i = 0; i < nitems(ufs_wluns); i++)
		ufs_scsi_init_lu(&dev->wlus[i], ufs_wluns[i].lun,
		    ufs_wluns[i].kind, NULL, NULL);
}

int
ufs_scsi_add_lu(struct ufs_dev *dev, int lun, nvlist_t *nvl)
{
	struct pci_devinst *pi = ufshci_devinst(dev->sc);
	struct ufs_lu_info *info = &dev->lus[lun];
	struct blockif_ctxt *bc;
	char ident[sizeof("255:31:7:7")], name[sizeof("pci.255.31.7.lun.7")];
	off_t size;
	int error, sectsz;

	snprintf(ident, sizeof(ident), "%d:%d:%d:%d", pi->pi_bus, pi->pi_slot,
	    pi->pi_func, lun);
	snprintf(name, sizeof(name), "pci.%d.%d.%d.lun.%d", pi->pi_bus,
	    pi->pi_slot, pi->pi_func, lun);

	if (get_config_value_node(nvl, "path") == NULL) {
		EPRINTLN("ufshci: %s has no path", name);
		return (EINVAL);
	}
	bc = blockif_open(nvl, ident);
	if (bc == NULL) {
		/* Getting the path below changes errno. */
		error = errno != 0 ? errno : EINVAL;
		/* A value is valid only until the next one is fetched. */
		EPRINTLN("ufshci: %s.path: cannot open \"%s\"", name,
		    get_config_value_node(nvl, "path"));
		return (error);
	}
	sectsz = blockif_sectsz(bc);
	if (UFS_BLOCK_SIZE % sectsz != 0) {
		EPRINTLN("ufshci: %s.path: the sector size %d does not divide "
		    "the block size %d", name, sectsz, UFS_BLOCK_SIZE);
		return (EINVAL);
	}
	size = blockif_size(bc);
	if (size < UFS_BLOCK_SIZE) {
		EPRINTLN("ufshci: %s.path: the disk is smaller than a block of "
		    "%d bytes", name, UFS_BLOCK_SIZE);
		return (EINVAL);
	}
	if (size % UFS_BLOCK_SIZE != 0)
		EPRINTLN("ufshci: %s.path: the last %d bytes are not used, "
		    "a block has %d bytes", name, (int)(size % UFS_BLOCK_SIZE),
		    UFS_BLOCK_SIZE);
	error = blockif_add_boot_device(pi, bc);
	if (error != 0) {
		EPRINTLN("ufshci: %s.bootindex cannot be set", name);
		return (error);
	}

	info->present = true;
	info->ro = blockif_is_ro(bc);
	info->unmap = !info->ro && blockif_candelete(bc);
	info->blocks = size / UFS_BLOCK_SIZE;
	ufs_scsi_init_lu(&dev->units[lun], lun, UFS_LU_DISK, info, bc);
	return (0);
}

/* The CDB structures have only byte members, so any address fits. */
static const void *
ufs_scsi_cdb(const struct ufs_task *t)
{

	return (((const struct ufshci_cmd_command_upiu *)(const void *)t->req)->
	    cdb);
}

/* The Expected Data Transfer Length if one of flags is set, else 0 */
static uint32_t
ufs_scsi_edtl(const struct ufs_task *t, uint8_t flags)
{
	const struct ufshci_cmd_command_upiu *req = (const void *)t->req;

	if ((req->header.operational_flags & flags) == 0)
		return (0);
	return (be32toh(req->expected_data_transfer_length));
}

/* UFS 2.2 section 10.7.2.1.  len is what the command has to transfer. */
static void
ufs_scsi_residual(struct ufs_task *t, uint32_t edtl, uint32_t len)
{
	struct ufshci_cmd_response_upiu *resp = (void *)t->resp;

	resp->header.flags = len > edtl ? UFS_RESP_FLAG_O :
	    len < edtl ? UFS_RESP_FLAG_U : 0;
	resp->residual_transfer_count =
	    htobe32(len > edtl ? len - edtl : edtl - len);
}

/* Fixed format sense data, UFS 2.2 table 10-17 */
static void
ufs_scsi_sense(uint8_t buf[UFS_SENSE_LEN], uint8_t key, uint8_t asc,
    uint8_t ascq)
{
	struct scsi_sense_data_fixed sense;	/* longer than the buffer */

	memset(&sense, 0, sizeof(sense));
	sense.error_code = SSD_CURRENT_ERROR;
	sense.flags = key;
	sense.extra_len = UFS_SENSE_LEN -
	    offsetof(struct scsi_sense_data_fixed, cmd_spec_info);
	sense.add_sense_code = asc;
	sense.add_sense_code_qual = ascq;
	memcpy(buf, &sense, UFS_SENSE_LEN);
}

/* Turns the response into a CHECK CONDITION.  The residual count stays. */
static void
ufs_scsi_check(struct ufs_task *t, uint8_t key, uint8_t asc, uint8_t ascq)
{
	struct ufshci_cmd_response_upiu *resp = (void *)t->resp;
	const uint16_t len = sizeof(resp->sense_data_len) + UFS_SENSE_LEN;

	resp->header.ext_iid_or_status = SCSI_STATUS_CHECK_COND;
	resp->header.data_segment_length = htobe16(len);
	resp->sense_data_len = htobe16(UFS_SENSE_LEN);
	ufs_scsi_sense(resp->sense_data, key, asc, ascq);
	t->resp_len = UFS_UPIU_SIZE + len;
}

/* INVALID FIELD IN CDB */
static void
ufs_scsi_bad_cdb(struct ufs_task *t)
{

	ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x24, 0x00);
}

/* Returns false after an error, which has then replaced the response. */
static bool
ufs_scsi_xfer_ok(struct ufs_task *t, enum ufs_xfer error)
{

	switch (error) {
	case UFS_XFER_OK:
		return (true);
	case UFS_XFER_BAD_PRDT:
		t->outcome = UFS_OUT_OCS;
		t->ocs = UFSHCI_UTR_OCS_INVALID_PRDT_ATTRIBUTES;
		break;
	case UFS_XFER_SHORT:
		t->outcome = UFS_OUT_OCS;
		t->ocs = UFSHCI_UTR_OCS_MISMATCH_DATA_BUFFER_SIZE;
		break;
	case UFS_XFER_BUS_ERROR:
		t->outcome = UFS_OUT_ABORTED;
		break;
	}
	return (false);
}

/* As ufs_scsi_xfer_ok() */
static bool
ufs_scsi_copy(struct ufs_dev *dev, struct ufs_task *t, void *buf, uint32_t len,
    bool to_guest)
{

	return (len == 0 || ufs_scsi_xfer_ok(t,
	    ufshci_task_copy(dev->sc, t, buf, len, to_guest)));
}

/* Ends a command that returns len bytes.  alloc is its allocation length. */
static void
ufs_scsi_data_in(struct ufs_dev *dev, struct ufs_task *t, void *buf,
    uint32_t len, uint32_t alloc)
{
	uint32_t edtl;

	len = MIN(len, alloc);
	edtl = ufs_scsi_edtl(t, UFSHCI_OPERATIONAL_FLAG_R);
	ufs_scsi_residual(t, edtl, len);
	(void)ufs_scsi_copy(dev, t, buf, MIN(len, edtl), true);
}

/*
 * Reads the len bytes of a parameter list into the bounce buffer, so len is
 * at most UFS_BLOCK_SIZE.  Returns false when the command has ended.
 */
static bool
ufs_scsi_data_out(struct ufs_dev *dev, struct ufs_task *t, uint32_t len)
{
	uint32_t edtl;

	edtl = ufs_scsi_edtl(t, UFSHCI_OPERATIONAL_FLAG_W);
	ufs_scsi_residual(t, edtl, len);
	if (edtl < len) {
		/* PARAMETER LIST LENGTH ERROR */
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x1a, 0x00);
		return (false);
	}
	return (ufs_scsi_copy(dev, t, t->bounce, len, false));
}

/* Returns whether a unit attention was pending, and clears it. */
static bool
ufs_scsi_take_ua(struct ufs_lu *lu)
{
	bool ua;

	pthread_mutex_lock(&lu->mtx);
	ua = lu->ua;
	lu->ua = false;
	pthread_mutex_unlock(&lu->mtx);
	return (ua);
}

static bool
ufs_scsi_stopped(struct ufs_lu *lu)
{
	bool stopped;

	pthread_mutex_lock(&lu->mtx);
	stopped = lu->stopped;
	pthread_mutex_unlock(&lu->mtx);
	return (stopped);
}

/* By the backend, or by the guest with the SWP bit */
static bool
ufs_scsi_write_protected_locked(const struct ufs_lu *lu)
{

	return (lu->info->ro ||
	    (lu->mode.control.eca_and_aen & SCP_SWP) != 0);
}

static bool
ufs_scsi_write_protected(struct ufs_lu *lu)
{
	bool wp;

	pthread_mutex_lock(&lu->mtx);
	wp = ufs_scsi_write_protected_locked(lu);
	pthread_mutex_unlock(&lu->mtx);
	return (wp);
}

/* Returns false when the command has ended, because the medium is too small. */
static bool
ufs_scsi_check_range(const struct ufs_lu *lu, struct ufs_task *t, uint64_t lba,
    uint32_t blocks)
{

	if (blocks <= lu->info->blocks && lba <= lu->info->blocks - blocks)
		return (true);
	/* LOGICAL BLOCK ADDRESS OUT OF RANGE */
	ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x21, 0x00);
	return (false);
}

/*
 * The commands.  lu is NULL for an LU that is absent, which only INQUIRY,
 * REQUEST SENSE and REPORT LUNS can get.
 */

static bool
ufs_scsi_has_vpd(const struct ufs_lu *lu, uint8_t page)
{

	switch (page) {
	case SVPD_SUPPORTED_PAGE_LIST:
	case SVPD_UNIT_SERIAL_NUMBER:
	case SVPD_DEVICE_ID:
	case SVPD_MODE_PAGE_POLICY:
		return (true);
	case SVPD_BLOCK_LIMITS:
	case SVPD_BDC:
		return (lu->info != NULL);
	case SVPD_LBP:
		return (lu->info != NULL && lu->info->unmap);
	default:
		return (false);
	}
}

/* Fills in a VPD page after its first byte and returns its size. */
static uint32_t
ufs_scsi_vpd(struct ufs_dev *dev, const struct ufs_lu *lu, uint8_t page,
    uint8_t *buf, size_t size)
{
	struct scsi_vpd_block_limits *limits;
	struct scsi_vpd_id_descriptor *id;
	struct scsi_vpd_logical_block_prov *lbp;
	const uint8_t *mode;
	uint8_t *data = &buf[4];
	size_t len, off;
	int i;

	len = 0;
	switch (page) {
	case SVPD_SUPPORTED_PAGE_LIST:
		for (i = 0; i <= UINT8_MAX; i++)
			if (ufs_scsi_has_vpd(lu, i))
				data[len++] = i;
		break;
	case SVPD_UNIT_SERIAL_NUMBER:
		len = strlen(dev->serial);
		memcpy(data, dev->serial, len);
		break;
	case SVPD_DEVICE_ID:
		id = (void *)data;
		id->proto_codeset = SVPD_ID_CODESET_ASCII;
		id->id_type = SVPD_ID_ASSOC_LUN | SVPD_ID_TYPE_T10;
		off = &id->identifier[0] - buf;
		id->length = snprintf((char *)id->identifier, size - off,
		    "%-8s%-16s%s:%02X", UFS_VENDOR, UFS_PRODUCT, dev->serial,
		    lu->lun);
		len = sizeof(*id) + id->length;
		break;
	case SVPD_MODE_PAGE_POLICY:
		/* UFS 2.2 table 11-72: every LU has its own copy. */
		if (lu->info == NULL)
			break;
		mode = (const void *)&ufs_mode_default;
		for (off = 0; off < sizeof(ufs_mode_default);
		    off += 2 + mode[off + 1]) {
			data[len] = mode[off] & SMPH_PC_MASK;
			len += sizeof(struct scsi_vpd_mode_page_policy_descr);
		}
		break;
	case SVPD_BLOCK_LIMITS:
		limits = (void *)buf;
		len = SVPD_BL_PL_TP;
		if (lu->info->unmap) {
			scsi_ulto4b(UFS_UNMAP_MAX_BLOCKS,
			    limits->max_unmap_lba_cnt);
			scsi_ulto4b(UFS_UNMAP_MAX_DESCS,
			    limits->max_unmap_blk_cnt);
		}
		break;
	case SVPD_BDC:
		len = sizeof(struct scsi_vpd_block_device_characteristics) - 4;
		scsi_ulto2b(SVPD_NON_ROTATING, data);
		break;
	case SVPD_LBP:
		lbp = (void *)buf;
		len = SVPD_LBP_PL_BASIC;
		lbp->flags = SVPD_LBP_UNMAP;
		lbp->prov_type = SVPD_LBP_THIN;
		break;
	}
	buf[1] = page;
	scsi_ulto2b(len, &buf[2]);
	return (4 + len);
}

/* UFS 2.2 section 11.3.2 */
static void
ufs_scsi_inquiry(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct scsi_inquiry *cdb = ufs_scsi_cdb(t);
	struct scsi_inquiry_data *inq;
	uint8_t buf[256];
	char names[SID_VENDOR_SIZE + SID_PRODUCT_SIZE + SID_REVISION_SIZE + 1];
	uint32_t len;

	_Static_assert(sizeof(buf) >= sizeof(*inq), "buffer too small");
	memset(buf, 0, sizeof(buf));
	inq = (void *)buf;
	if (lu == NULL)
		inq->device = SID_QUAL_BAD_LU << 5 | T_NODEVICE;
	else
		inq->device = lu->info != NULL ? T_DIRECT : UFS_T_WLUN;

	if ((cdb->byte2 & SI_EVPD) != 0) {
		if (lu == NULL) {
			/* LOGICAL UNIT NOT SUPPORTED */
			ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x25, 0x00);
			return;
		}
		if (!ufs_scsi_has_vpd(lu, cdb->page_code)) {
			ufs_scsi_bad_cdb(t);
			return;
		}
		len = ufs_scsi_vpd(dev, lu, cdb->page_code, buf, sizeof(buf));
	} else {
		if (cdb->page_code != 0) {
			ufs_scsi_bad_cdb(t);
			return;
		}
		len = SHORT_INQUIRY_LENGTH;
		inq->version = SCSI_REV_SPC4;
		inq->response_format = 2;
		inq->additional_length = len -
		    offsetof(struct scsi_inquiry_data, spc3_flags);
		inq->flags = SID_CmdQue;
		snprintf(names, sizeof(names), "%-*s%-*s%-*s",
		    SID_VENDOR_SIZE, UFS_VENDOR, SID_PRODUCT_SIZE, UFS_PRODUCT,
		    SID_REVISION_SIZE, UFS_REVISION);
		memcpy(inq->vendor, names, SID_VENDOR_SIZE);
		memcpy(inq->product, names + SID_VENDOR_SIZE,
		    SID_PRODUCT_SIZE);
		memcpy(inq->revision, names + SID_VENDOR_SIZE +
		    SID_PRODUCT_SIZE, SID_REVISION_SIZE);
	}
	ufs_scsi_data_in(dev, t, buf, len, scsi_2btoul(cdb->length));
}

/* UFS 2.2 section 11.3.17 */
static void
ufs_scsi_request_sense(struct ufs_dev *dev, struct ufs_lu *lu,
    struct ufs_task *t)
{
	const struct scsi_request_sense *cdb = ufs_scsi_cdb(t);
	uint8_t buf[UFS_SENSE_LEN];
	uint8_t mode;

	/* The unit attention stays when this command fails. */
	if ((cdb->byte2 & SRS_DESC) != 0) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	mode = ufs_dev_power_mode(dev);
	if (lu == NULL)
		ufs_scsi_sense(buf, SSD_KEY_ILLEGAL_REQUEST, 0x25, 0x00);
	else if (ufs_scsi_take_ua(lu))
		ufs_scsi_sense(buf, SSD_KEY_UNIT_ATTENTION, 0x29, 0x00);
	else if (ufs_scsi_stopped(lu) || mode == UFS_POWER_SLEEP ||
	    mode == UFS_POWER_POWERDOWN)
		/* INITIALIZING COMMAND REQUIRED */
		ufs_scsi_sense(buf, SSD_KEY_NOT_READY, 0x04, 0x02);
	else if (mode != UFS_POWER_ACTIVE)
		/* TRANSITIONING TO ANOTHER POWER CONDITION */
		ufs_scsi_sense(buf, SSD_KEY_NO_SENSE, 0x00, 0x1f);
	else
		ufs_scsi_sense(buf, SSD_KEY_NO_SENSE, 0x00, 0x00);
	ufs_scsi_data_in(dev, t, buf, sizeof(buf), cdb->length);
}

/* UFS 2.2 section 11.3.12 */
static void
ufs_scsi_report_luns(struct ufs_dev *dev, struct ufs_lu *lu __unused,
    struct ufs_task *t)
{
	const struct scsi_report_luns *cdb = ufs_scsi_cdb(t);
	uint8_t buf[8 + 8 * (UFS_MAX_LU + UFS_NUM_WLU)];
	uint32_t len;
	int i;

	if (cdb->select_report > RPL_REPORT_ALL) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	memset(buf, 0, sizeof(buf));
	len = 8;
	if (cdb->select_report != RPL_REPORT_WELLKNOWN) {
		for (i = 0; i < UFS_MAX_LU; i++) {
			if (!ufs_dev_lu_info(dev, i)->present)
				continue;
			buf[len + 1] = i;
			len += 8;
		}
	}
	if (cdb->select_report != RPL_REPORT_DEFAULT) {
		for (i = 0; i < UFS_NUM_WLU; i++) {
			buf[len] = RPL_LUNDATA_ATYP_EXTLUN |
			    RPL_LUNDATA_EXT_EAM_WK;
			buf[len + 1] = dev->wlus[i].lun &
			    ~UFSHCI_UPIU_WLUN_ID_MASK;
			len += 8;
		}
	}
	scsi_ulto4b(len - 8, buf);
	ufs_scsi_data_in(dev, t, buf, len, be32dec(cdb->length));
}

/* UFS 2.2 section 11.3.11, and 10.8.5 for the Boot well-known LU */
static void
ufs_scsi_test_unit_ready(struct ufs_dev *dev __unused, struct ufs_lu *lu,
    struct ufs_task *t)
{

	/* No LU is mapped to it: NOT READY, MANUAL INTERVENTION REQUIRED */
	if (lu->kind == UFS_LU_BOOT)
		ufs_scsi_check(t, SSD_KEY_NOT_READY, 0x04, 0x03);
}

/* UFS 2.2 section 11.3.8 */
static void
ufs_scsi_read_capacity_10(struct ufs_dev *dev, struct ufs_lu *lu,
    struct ufs_task *t)
{
	struct scsi_read_capacity_data data;

	scsi_ulto4b(MIN(lu->info->blocks - 1, UINT32_MAX), data.addr);
	scsi_ulto4b(UFS_BLOCK_SIZE, data.length);
	ufs_scsi_data_in(dev, t, &data, sizeof(data), sizeof(data));
}

/* UFS 2.2 section 11.3.9 */
static void
ufs_scsi_read_capacity_16(struct ufs_dev *dev, struct ufs_lu *lu,
    struct ufs_task *t)
{
	const struct scsi_read_capacity_16 *cdb = ufs_scsi_cdb(t);
	struct scsi_read_capacity_data_long data;

	if ((cdb->service_action & SERVICE_ACTION_MASK) !=
	    SRC16_SERVICE_ACTION) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	memset(&data, 0, sizeof(data));
	scsi_u64to8b(lu->info->blocks - 1, data.addr);
	scsi_ulto4b(UFS_BLOCK_SIZE, data.length);
	data.lalba_lbp[0] = lu->info->unmap ? SRC16_LBPME : 0;
	ufs_scsi_data_in(dev, t, &data, sizeof(data), be32dec(cdb->alloc_len));
}

/* UFS 2.2 sections 11.3.4 and 11.4 */
static void
ufs_scsi_mode_sense(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct scsi_mode_sense_10 *cdb = ufs_scsi_cdb(t);
	struct scsi_mode_header_10 *header;
	struct ufs_mode_pages pages;
	const uint8_t *page;
	uint8_t buf[sizeof(*header) + sizeof(pages)];
	uint8_t code;
	size_t len, off, size;

	pthread_mutex_lock(&lu->mtx);
	switch (cdb->page & SMS_PAGE_CTRL_MASK) {
	case SMS_PAGE_CTRL_CURRENT:
		pages = lu->mode;
		break;
	case SMS_PAGE_CTRL_CHANGEABLE:
		pages = ufs_mode_changeable;
		break;
	case SMS_PAGE_CTRL_DEFAULT:
		pages = ufs_mode_default;
		break;
	default:
		pages = lu->mode_saved;
		break;
	}
	pthread_mutex_unlock(&lu->mtx);

	/* No page has subpages. */
	memset(buf, 0, sizeof(buf));
	code = cdb->page & SMS_PAGE_CODE;
	len = sizeof(*header);
	for (off = 0; off < sizeof(pages); off += size) {
		page = (const uint8_t *)&pages + off;
		size = 2 + page[1];
		if (code == SMS_ALL_PAGES_PAGE ||
		    code == (page[0] & SMPH_PC_MASK)) {
			memcpy(&buf[len], page, size);
			len += size;
		}
	}
	if (len == sizeof(*header) || (cdb->subpage != SMS_SUBPAGE_PAGE_0 &&
	    cdb->subpage != SMS_SUBPAGE_ALL)) {
		ufs_scsi_bad_cdb(t);
		return;
	}

	header = (void *)buf;
	scsi_ulto2b(len - sizeof(header->data_length), header->data_length);
	header->dev_spec = UFS_MODE_DPOFUA;
	if (ufs_scsi_write_protected(lu))
		header->dev_spec |= UFS_MODE_WP;
	ufs_scsi_data_in(dev, t, buf, len, scsi_2btoul(cdb->length));
}

/*
 * Applies a mode parameter list, UFS 2.2 section 11.4.1.  Returns 0 or an
 * additional sense code.
 */
static uint8_t
ufs_scsi_mode_apply(struct ufs_mode_pages *pages, const uint8_t *list,
    size_t len)
{
	const struct scsi_mode_header_10 *header = (const void *)list;
	const uint8_t *mask, *new;
	uint8_t *page;
	size_t i, off, pos, size;

	if (len < sizeof(*header))
		return (0x1a);	/* PARAMETER LIST LENGTH ERROR */
	if (scsi_2btoul(header->blk_desc_len) != 0)
		return (0x26);	/* INVALID FIELD IN PARAMETER LIST */
	for (pos = sizeof(*header); pos < len; pos += size) {
		if (len - pos < 2)
			return (0x1a);
		new = &list[pos];
		for (off = 0; off < sizeof(*pages); off += 2 + page[1]) {
			page = (uint8_t *)pages + off;
			if ((page[0] & SMPH_PC_MASK) ==
			    (new[0] & (SMPH_SPF | SMPH_PC_MASK)))
				break;
		}
		if (off >= sizeof(*pages) || new[1] != page[1])
			return (0x26);
		size = 2 + page[1];
		if (len - pos < size)
			return (0x1a);
		mask = (const uint8_t *)&ufs_mode_changeable + off;
		for (i = 2; i < size; i++) {
			if (((new[i] ^ page[i]) & ~mask[i]) != 0)
				return (0x26);
			page[i] = new[i];
		}
	}
	return (0);
}

/*
 * Whether written data must be on the medium: with WCE 0, UFS 2.2 section
 * 11.4.2.3.1, and with SWP 1, section 11.4.2.1.1.
 */
static bool
ufs_scsi_write_through(const struct ufs_mode_pages *mode)
{

	return ((mode->caching.flags1 & SCP_WCE) == 0 ||
	    (mode->control.eca_and_aen & SCP_SWP) != 0);
}

/* UFS 2.2 section 11.3.3.  The saved values last as long as bhyve runs. */
static void
ufs_scsi_mode_select(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct scsi_mode_select_10 *cdb = ufs_scsi_cdb(t);
	struct ufs_mode_pages pages;
	uint32_t len;
	uint8_t asc;

	len = scsi_2btoul(cdb->length);
	if ((cdb->byte2 & SMS_PF) == 0 || len > UFS_BLOCK_SIZE) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	if (!ufs_scsi_data_out(dev, t, len))
		return;

	pthread_mutex_lock(&lu->mtx);
	pages = lu->mode;
	asc = len == 0 ? 0 : ufs_scsi_mode_apply(&pages, t->bounce, len);
	if (asc == 0) {
		/* Also without a change: an earlier flush may have failed. */
		t->flush_last = !lu->info->ro && ufs_scsi_write_through(&pages);
		lu->mode = pages;
		if ((cdb->byte2 & SMS_SP) != 0)
			lu->mode_saved = pages;
	}
	pthread_mutex_unlock(&lu->mtx);
	if (asc != 0)
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, asc, 0x00);
}

/* UFS 2.2 section 11.3.23.  Only the default self test is supported. */
static void
ufs_scsi_send_diagnostic(struct ufs_dev *dev __unused,
    struct ufs_lu *lu __unused, struct ufs_task *t)
{
	const struct scsi_send_diag *cdb = ufs_scsi_cdb(t);

	if ((cdb->byte2 & SSD_SELF_TEST_CODE_MASK) != 0 ||
	    scsi_2btoul(cdb->length) != 0)
		ufs_scsi_bad_cdb(t);
}

/* UFS 2.2 section 11.3.28 */
static void
ufs_scsi_write_buffer(struct ufs_dev *dev, struct ufs_lu *lu __unused,
    struct ufs_task *t)
{
	const struct scsi_write_buffer *cdb = ufs_scsi_cdb(t);
	uint32_t len;

	/*
	 * This also refuses mode 0Eh, the firmware download that UFS requires.
	 * The model has no firmware update.
	 */
	if ((cdb->byte2 & RWB_MODE) != RWB_MODE_DATA) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	len = scsi_3btoul(cdb->length);
	if (cdb->buffer_id != 0 ||
	    scsi_3btoul(cdb->offset) + len > UFS_WRITE_BUFFER_SIZE) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	/* There is no READ BUFFER, so the data is not kept. */
	(void)ufs_scsi_data_out(dev, t, len);
}

/*
 * Whether one of the LUs is write protected.  All locks are held at once, so
 * that no MODE SELECT comes between the checks of two LUs.
 */
static bool
ufs_scsi_any_write_protected(struct ufs_dev *dev, uint8_t luns)
{
	struct ufs_lu *lu;
	bool wp;
	int i;

	for (i = 0; i < UFS_MAX_LU; i++)
		if ((luns & (1u << i)) != 0)
			pthread_mutex_lock(&dev->units[i].mtx);
	wp = false;
	for (i = 0; i < UFS_MAX_LU; i++) {
		if ((luns & (1u << i)) == 0)
			continue;
		lu = &dev->units[i];
		if (ufs_scsi_write_protected_locked(lu))
			wp = true;
		pthread_mutex_unlock(&lu->mtx);
	}
	return (wp);
}

/*
 * Checks a FORMAT UNIT and returns a bit for each LU to format.  0 means that
 * the command has ended with an error.
 */
static uint8_t
ufs_scsi_format_luns(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct scsi_format_unit *cdb = ufs_scsi_cdb(t);
	uint8_t luns;
	int i;

	/* UFS 2.2 section 12.2.3.4: no parameter list and no vendor bits */
	if ((cdb->byte2 & ~(SF_LONGLIST | FU_CMPLST)) != 0 ||
	    cdb->vendor_specific != 0) {
		ufs_scsi_bad_cdb(t);
		return (0);
	}
	luns = 0;
	if (lu->kind == UFS_LU_DISK)
		luns = 1u << lu->lun;
	else
		for (i = 0; i < UFS_MAX_LU; i++)
			if (ufs_dev_lu_info(dev, i)->present)
				luns |= 1u << i;
	if (ufs_scsi_any_write_protected(dev, luns)) {
		/* WRITE PROTECTED */
		ufs_scsi_check(t, SSD_KEY_DATA_PROTECT, 0x27, 0x00);
		return (0);
	}
	return (luns);
}

/* UFS 2.2 sections 11.3.18 and 12.2.3.4 */
static void
ufs_scsi_format_unit(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{

	t->luns = ufs_scsi_format_luns(dev, lu, t);
	if (t->luns == 0)
		return;
	/* TPRZ is 0, so UNMAP does not promise zeros. */
	memset(t->bounce, 0, UFS_BLOCK_SIZE);
	t->io = UFS_IO_FORMAT;
}

/* Selects the next one of the LUs in luns. */
static void
ufs_scsi_next_lu(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufs_lu *lu;

	lu = &dev->units[ffs(t->luns) - 1];
	t->luns &= t->luns - 1;
	t->bc = lu->bc;
	if (t->io == UFS_IO_FORMAT)
		t->total = lu->info->blocks * UFS_BLOCK_SIZE;
	t->done = 0;
	t->flush_last = true;
}

/*
 * Changes the power mode of the device, UFS 2.2 table 7-5.  In Sleep and
 * PowerDown the disks are flushed even if the mode stays the same, because an
 * earlier command may have had NO_FLUSH set.
 */
static void
ufs_scsi_change_mode(struct ufs_dev *dev, struct ufs_task *t, uint8_t how)
{
	const uint8_t pc = how & SSS_PC_MASK;
	const uint8_t target = pc | pc >> 4;	/* 2h gives 22h */
	uint32_t *mode = &dev->attrs[UFSHCI_ATTR_B_CURRENT_POWER_MODE];
	bool busy, valid;
	int i;

	pthread_mutex_lock(&dev->mtx);
	busy = *mode == UFS_POWER_PRE(*mode);
	valid = pc == SSS_PC_ACTIVE || pc == SSS_PC_STANDBY ||
	    (pc == SSS_PC_IDLE && *mode != UFS_POWER_POWERDOWN);
	if (!busy && valid && target != *mode) {
		if (target == UFS_POWER_ACTIVE)
			*mode = target;
		else {
			t->old_mode = *mode;
			t->new_mode = target;
			*mode = UFS_POWER_PRE(target);
		}
	}
	pthread_mutex_unlock(&dev->mtx);

	if (busy) {
		/* START STOP UNIT COMMAND IN PROGRESS */
		ufs_scsi_check(t, SSD_KEY_NOT_READY, 0x04, 0x1a);
		return;
	}
	if (!valid) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	if (target == UFS_POWER_ACTIVE || (how & UFS_SSS_NO_FLUSH) != 0)
		return;
	for (i = 0; i < UFS_MAX_LU; i++)
		if (dev->lus[i].present && !dev->lus[i].ro)
			t->luns |= 1u << i;
}

/*
 * UFS 2.2 sections 7.4.2 and 7.4.4.  With IMMED the response comes after the
 * change as well, so that it can report a failed flush.
 */
static void
ufs_scsi_start_stop(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct scsi_start_stop_unit *cdb = ufs_scsi_cdb(t);
	const bool stop = (cdb->how & SSS_START) == 0;

	if (lu->kind == UFS_LU_DEVICE) {
		ufs_scsi_change_mode(dev, t, cdb->how);
		return;
	}
	/* Only the Device well-known LU has other power conditions. */
	if ((cdb->how & SSS_PC_MASK) != SSS_PC_START_VALID)
		return;
	pthread_mutex_lock(&lu->mtx);
	lu->stopped = stop;
	pthread_mutex_unlock(&lu->mtx);
	t->flush_last = stop && (cdb->how & UFS_SSS_NO_FLUSH) == 0 &&
	    !lu->info->ro;
}

/* UFS 2.2 sections 11.3.5 to 11.3.7 and 11.3.14 to 11.3.16 */
static void
ufs_scsi_rw(struct ufs_lu *lu, struct ufs_task *t, enum ufs_io io)
{
	const uint8_t *cdb = ufs_scsi_cdb(t);
	uint32_t edtl, len;
	uint8_t group;
	bool fua, rcd;

	if (!ufs_scsi_check_range(lu, t, t->lba, t->blocks))
		return;
	group = 0;
	fua = false;
	switch (cdb[0]) {
	case READ_10:
	case WRITE_10:
		group = cdb[6] & UFS_GROUP_NUMBER_MASK;
		fua = (cdb[1] & SRW10_FUA) != 0;
		break;
	case READ_16:
	case WRITE_16:
		group = cdb[14] & UFS_GROUP_NUMBER_MASK;
		fua = (cdb[1] & SRW16_FUA) != 0;
		break;
	}
	/* The Expected Data Transfer Length has 32 bits. */
	if (group > UFS_GROUP_SYSTEM_DATA ||
	    (group == UFS_GROUP_SYSTEM_DATA && io == UFS_IO_READ) ||
	    t->blocks > UINT32_MAX / UFS_BLOCK_SIZE) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	len = t->blocks * UFS_BLOCK_SIZE;

	if (io == UFS_IO_READ) {
		edtl = ufs_scsi_edtl(t, UFSHCI_OPERATIONAL_FLAG_R);
		ufs_scsi_residual(t, edtl, len);
		pthread_mutex_lock(&lu->mtx);
		rcd = (lu->mode.caching.flags1 & SCP_RCD) != 0;
		pthread_mutex_unlock(&lu->mtx);
		t->total = MIN(len, edtl);
		t->flush_first = (fua || rcd) && t->total != 0 && !lu->info->ro;
	} else {
		if (ufs_scsi_write_protected(lu)) {
			/* WRITE PROTECTED */
			ufs_scsi_check(t, SSD_KEY_DATA_PROTECT, 0x27, 0x00);
			return;
		}
		edtl = ufs_scsi_edtl(t, UFSHCI_OPERATIONAL_FLAG_W);
		ufs_scsi_residual(t, edtl, len);
		if (edtl < len) {
			ufs_scsi_bad_cdb(t);
			return;
		}
		t->total = len;
		t->flush_last = fua && len != 0;
	}
	t->io = io;
}

static void
ufs_scsi_read(struct ufs_dev *dev __unused, struct ufs_lu *lu,
    struct ufs_task *t)
{

	ufs_scsi_rw(lu, t, UFS_IO_READ);
}

static void
ufs_scsi_write(struct ufs_dev *dev __unused, struct ufs_lu *lu,
    struct ufs_task *t)
{

	ufs_scsi_rw(lu, t, UFS_IO_WRITE);
}

/* UFS 2.2 section 11.3.13 */
static void
ufs_scsi_verify(struct ufs_dev *dev __unused, struct ufs_lu *lu,
    struct ufs_task *t)
{
	const struct scsi_verify_10 *cdb = ufs_scsi_cdb(t);

	if ((cdb->byte2 & SVFY_BYTCHK) != 0) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	if (!ufs_scsi_check_range(lu, t, t->lba, t->blocks))
		return;
	t->io = UFS_IO_VERIFY;
	t->total = (uint64_t)t->blocks * UFS_BLOCK_SIZE;
	t->flush_first = t->total != 0 && !lu->info->ro;
}

/* UFS 2.2 section 11.3.19.  The host decides what it caches. */
static void
ufs_scsi_pre_fetch(struct ufs_dev *dev __unused, struct ufs_lu *lu,
    struct ufs_task *t)
{

	/* A length of 0 means all blocks from the LBA on. */
	(void)ufs_scsi_check_range(lu, t, t->lba, MAX(t->blocks, 1));
}

/* UFS 2.2 section 11.3.24.  A flush always covers the whole LU. */
static void
ufs_scsi_sync_cache(struct ufs_dev *dev __unused, struct ufs_lu *lu,
    struct ufs_task *t)
{
	const struct scsi_sync_cache *cdb = ufs_scsi_cdb(t);

	if ((cdb->byte2 & SSC_IMMED) != 0) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	/* A length of 0 means all blocks from the LBA on. */
	if (ufs_scsi_check_range(lu, t, t->lba, MAX(t->blocks, 1)))
		t->flush_last = !lu->info->ro;
}

/* UFS 2.2 section 11.3.26 */
static void
ufs_scsi_unmap(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct scsi_unmap *cdb = ufs_scsi_cdb(t);
	const struct scsi_unmap_header *header = (const void *)t->bounce;
	const struct scsi_unmap_desc *desc = (const void *)&header[1];
	uint32_t blocks, descs_len, len;
	uint64_t lba;

	if (!lu->info->unmap) {
		/* INVALID COMMAND OPERATION CODE */
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x20, 0x00);
		return;
	}
	if ((cdb->byte2 & SU_ANCHOR) != 0) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	if (ufs_scsi_write_protected(lu)) {
		/* WRITE PROTECTED */
		ufs_scsi_check(t, SSD_KEY_DATA_PROTECT, 0x27, 0x00);
		return;
	}
	len = scsi_2btoul(cdb->length);
	if (len == 0)
		return;
	/* The model uses no more than one descriptor. */
	if (!ufs_scsi_data_out(dev, t, MIN(len, UFS_BLOCK_SIZE)))
		return;
	if (len < sizeof(*header) ||
	    scsi_2btoul(header->desc_length) > len - sizeof(*header)) {
		/* PARAMETER LIST LENGTH ERROR */
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x1a, 0x00);
		return;
	}
	descs_len = scsi_2btoul(header->desc_length);
	if (descs_len < sizeof(*desc))
		return;
	lba = be64dec(desc->lba);
	blocks = be32dec(desc->length);
	if (descs_len / sizeof(*desc) > UFS_UNMAP_MAX_DESCS ||
	    blocks > UFS_UNMAP_MAX_BLOCKS) {
		/* INVALID FIELD IN PARAMETER LIST */
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x26, 0x00);
		return;
	}
	if (!ufs_scsi_check_range(lu, t, lba, blocks))
		return;
	t->io = UFS_IO_UNMAP;
	t->lba = lba;
	t->total = (uint64_t)blocks * UFS_BLOCK_SIZE;
}

static const struct ufs_scsi_cmd {
	uint8_t	opcode;
	uint8_t	kinds;		/* of LU, UFS 2.2 table 10-59 */
	bool	ignores_ua;	/* runs with a unit attention pending */
	bool	medium;		/* needs an LU that is not stopped */
	/* Ends the command, or sets what ufs_scsi_io() has to do. */
	void	(*exec)(struct ufs_dev *, struct ufs_lu *, struct ufs_task *);
} ufs_scsi_cmds[] = {
	{ TEST_UNIT_READY, UFS_LU_ANY, false, true, ufs_scsi_test_unit_ready },
	{ REQUEST_SENSE, UFS_LU_ANY, true, false, ufs_scsi_request_sense },
	{ FORMAT_UNIT, UFS_LU_DISK | UFS_LU_DEVICE, false, true,
	    ufs_scsi_format_unit },
	{ READ_6, UFS_LU_DISK, false, true, ufs_scsi_read },
	{ READ_6, UFS_LU_BOOT, false, true, ufs_scsi_test_unit_ready },
	{ WRITE_6, UFS_LU_DISK, false, true, ufs_scsi_write },
	{ INQUIRY, UFS_LU_ANY, true, false, ufs_scsi_inquiry },
	{ SEND_DIAGNOSTIC, UFS_LU_DISK, false, false,
	    ufs_scsi_send_diagnostic },
	{ START_STOP_UNIT, UFS_LU_DISK | UFS_LU_DEVICE, false, false,
	    ufs_scsi_start_stop },
	{ READ_CAPACITY, UFS_LU_DISK, false, false, ufs_scsi_read_capacity_10 },
	{ READ_10, UFS_LU_DISK, false, true, ufs_scsi_read },
	{ READ_10, UFS_LU_BOOT, false, true, ufs_scsi_test_unit_ready },
	{ WRITE_10, UFS_LU_DISK, false, true, ufs_scsi_write },
	{ VERIFY_10, UFS_LU_DISK, false, true, ufs_scsi_verify },
	{ UFS_PRE_FETCH_10, UFS_LU_DISK, false, true, ufs_scsi_pre_fetch },
	{ SYNCHRONIZE_CACHE, UFS_LU_DISK, false, true, ufs_scsi_sync_cache },
	{ WRITE_BUFFER, UFS_LU_DISK, false, false, ufs_scsi_write_buffer },
	{ UNMAP, UFS_LU_DISK, false, true, ufs_scsi_unmap },
	{ MODE_SELECT_10, UFS_LU_DISK, false, false, ufs_scsi_mode_select },
	{ MODE_SENSE_10, UFS_LU_DISK, false, false, ufs_scsi_mode_sense },
	{ READ_16, UFS_LU_DISK, false, true, ufs_scsi_read },
	{ READ_16, UFS_LU_BOOT, false, true, ufs_scsi_test_unit_ready },
	{ WRITE_16, UFS_LU_DISK, false, true, ufs_scsi_write },
	{ SERVICE_ACTION_IN, UFS_LU_DISK, false, false,
	    ufs_scsi_read_capacity_16 },
	{ REPORT_LUNS, UFS_LU_DISK | UFS_LU_REPORT_LUNS, true, false,
	    ufs_scsi_report_luns },
};

static struct ufs_lu *
ufs_scsi_find_lu(struct ufs_dev *dev, uint8_t lun)
{
	int i;

	if (lun < UFS_MAX_LU)
		return (dev->lus[lun].present ? &dev->units[lun] : NULL);
	for (i = 0; i < UFS_NUM_WLU; i++)
		if (dev->wlus[i].lun == lun)
			return (&dev->wlus[i]);
	return (NULL);
}

/* What SPC requires from a device for an LU that it does not have */
static void
ufs_scsi_exec_absent(struct ufs_dev *dev, struct ufs_task *t, uint8_t lun,
    uint8_t opcode)
{

	if (opcode == INQUIRY)
		ufs_scsi_inquiry(dev, NULL, t);
	else if (opcode == REQUEST_SENSE)
		ufs_scsi_request_sense(dev, NULL, t);
	else if (opcode == REPORT_LUNS && lun == 0)
		ufs_scsi_report_luns(dev, NULL, t);
	else	/* LOGICAL UNIT NOT SUPPORTED */
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x25, 0x00);
}

/*
 * Ends a command that the power mode does not allow, UFS 2.2 table 7-14, and
 * table 7-6 for the Device well-known LU.  lu is NULL for an absent LU.
 */
static void
ufs_scsi_refuse(struct ufs_task *t, const struct ufs_lu *lu, uint8_t mode)
{

	if (mode != UFS_POWER_PRE(mode))
		/* INITIALIZING COMMAND REQUIRED */
		ufs_scsi_check(t, SSD_KEY_NOT_READY, 0x04, 0x02);
	else if (lu != NULL && lu->kind == UFS_LU_DEVICE)
		/* COMMAND SEQUENCE ERROR */
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x2c, 0x00);
	else	/* START STOP UNIT COMMAND IN PROGRESS */
		ufs_scsi_check(t, SSD_KEY_NOT_READY, 0x04, 0x1a);
}

/*
 * UFS 2.2 table 7-4.  Returns false when the command has ended, because the
 * power mode does not allow it.  A change of the mode waits for all commands
 * that got true here, except those that every mode allows.
 */
static bool
ufs_scsi_check_mode(struct ufs_dev *dev, const struct ufs_lu *lu,
    struct ufs_task *t, uint8_t opcode)
{
	uint8_t mode;

	if (lu->kind == UFS_LU_DEVICE &&
	    (opcode == START_STOP_UNIT || opcode == REQUEST_SENSE))
		return (true);
	pthread_mutex_lock(&dev->mtx);
	mode = dev->attrs[UFSHCI_ATTR_B_CURRENT_POWER_MODE];
	if (mode == UFS_POWER_ACTIVE) {
		dev->nactive++;
		t->counted = true;
	}
	pthread_mutex_unlock(&dev->mtx);
	if (!t->counted)
		ufs_scsi_refuse(t, lu, mode);
	return (t->counted);
}

static void
ufs_scsi_exec(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct ufs_scsi_cmd *cmd;
	uint8_t opcode;
	size_t i;

	opcode = *(const uint8_t *)ufs_scsi_cdb(t);
	if (!ufs_scsi_check_mode(dev, lu, t, opcode))
		return;
	for (i = 0; i < nitems(ufs_scsi_cmds); i++) {
		cmd = &ufs_scsi_cmds[i];
		if (cmd->opcode == opcode && (cmd->kinds & lu->kind) != 0)
			break;
	}
	if (i == nitems(ufs_scsi_cmds)) {
		/* INVALID COMMAND OPERATION CODE */
		ufs_scsi_check(t, SSD_KEY_ILLEGAL_REQUEST, 0x20, 0x00);
		return;
	}
	if (!cmd->ignores_ua && ufs_scsi_take_ua(lu)) {
		/* POWER ON, RESET, OR BUS DEVICE RESET OCCURRED */
		ufs_scsi_check(t, SSD_KEY_UNIT_ATTENTION, 0x29, 0x00);
		return;
	}
	if (cmd->medium && ufs_scsi_stopped(lu)) {
		/* INITIALIZING COMMAND REQUIRED */
		ufs_scsi_check(t, SSD_KEY_NOT_READY, 0x04, 0x02);
		return;
	}
	cmd->exec(dev, lu, t);
}

/*
 * The queues.  A task in lu->running has one owner at a time: the thread that
 * runs it, or block_if while it has a request.  Only the owner may touch it,
 * except for link and end_lba, which lu->mtx protects.  A task in
 * dev->mode_change has no owner until ufs_scsi_resume() returns it.
 */

/* Turns the response into the error of the block_if request that failed. */
static void
ufs_scsi_io_failed(struct ufs_task *t)
{

	if (t->io == UFS_IO_READ || t->io == UFS_IO_WRITE)
		ufs_scsi_residual(t, ufs_scsi_edtl(t, t->io == UFS_IO_READ ?
		    UFSHCI_OPERATIONAL_FLAG_R : UFSHCI_OPERATIONAL_FLAG_W),
		    t->done);
	if (t->len != 0 && (t->io == UFS_IO_READ || t->io == UFS_IO_VERIFY))
		/* UNRECOVERED READ ERROR */
		ufs_scsi_check(t, SSD_KEY_MEDIUM_ERROR, 0x11, 0x00);
	else	/* WRITE ERROR */
		ufs_scsi_check(t, SSD_KEY_MEDIUM_ERROR, 0x0c, 0x00);
	t->new_mode = t->old_mode;
}

/*
 * Sets the buffers and the length of the next request, which is not a flush.
 * Returns false when the command has ended.
 */
static bool
ufs_scsi_io_buffers(struct ufs_dev *dev, struct ufs_task *t)
{
	struct blockif_req *br = &t->breq;
	uint64_t left;
	size_t len;
	int i;

	left = t->total - t->done;
	t->bounced = false;
	switch (t->io) {
	case UFS_IO_READ:
	case UFS_IO_WRITE:
		len = 0;
		if (left >= UFS_BLOCK_SIZE && !ufs_scsi_xfer_ok(t,
		    ufshci_task_iov(dev->sc, t, rounddown(left, UFS_BLOCK_SIZE),
		    br->br_iov, &br->br_iovcnt, &len)))
			return (false);
		if (len != 0)
			break;
		/* Either the PRDT or the end of a read splits a block. */
		if (t->io == UFS_IO_WRITE &&
		    !ufs_scsi_copy(dev, t, t->bounce, UFS_BLOCK_SIZE, false))
			return (false);
		t->bounced = true;
		len = UFS_BLOCK_SIZE;
		br->br_iov[0].iov_base = t->bounce;
		br->br_iov[0].iov_len = len;
		br->br_iovcnt = 1;
		break;
	case UFS_IO_VERIFY:
	case UFS_IO_FORMAT:
		br->br_iovcnt = MIN(left / UFS_BLOCK_SIZE, BLOCKIF_IOV_MAX);
		for (i = 0; i < br->br_iovcnt; i++) {
			br->br_iov[i].iov_base = t->bounce;
			br->br_iov[i].iov_len = UFS_BLOCK_SIZE;
		}
		len = (size_t)br->br_iovcnt * UFS_BLOCK_SIZE;
		break;
	case UFS_IO_UNMAP:
		/*
		 * Ends at a multiple of the largest size, so that two requests
		 * do not share a block of the host file system.
		 */
		len = MIN(left, UFS_UNMAP_IO_SIZE -
		    (t->lba * UFS_BLOCK_SIZE + t->done) % UFS_UNMAP_IO_SIZE);
		/* block_if gets the end of a range from the entries. */
		br->br_iov[0].iov_base = NULL;
		br->br_iov[0].iov_len = len;
		br->br_iovcnt = 1;
		break;
	case UFS_IO_NONE:	/* total is 0 */
		return (false);
	}
	t->len = len;
	return (true);
}

/*
 * Whether a change of the power mode has to wait for other commands.  If so,
 * another thread may already have gone on with it.
 */
static bool
ufs_scsi_suspend(struct ufs_dev *dev, struct ufs_task *t)
{
	bool wait;

	pthread_mutex_lock(&dev->mtx);
	wait = dev->nactive != 0;
	if (wait)
		dev->mode_change = t;
	pthread_mutex_unlock(&dev->mtx);
	return (wait);
}

/* Returns the change that ufs_scsi_suspend() held, if it can go on. */
static struct ufs_task *
ufs_scsi_resume(struct ufs_dev *dev)
{
	struct ufs_task *t;

	t = NULL;
	pthread_mutex_lock(&dev->mtx);
	if (dev->nactive == 0) {
		t = dev->mode_change;
		dev->mode_change = NULL;
	}
	pthread_mutex_unlock(&dev->mtx);
	return (t);
}

static void	ufs_scsi_io_done(struct blockif_req *, int);

/*
 * Starts the next block_if request.  Returns true when the command has ended.
 * Otherwise ufs_scsi_io_done() or ufs_scsi_run() goes on and may already have
 * ended the task.
 */
static bool
ufs_scsi_io(struct ufs_dev *dev, struct ufs_task *t)
{
	struct blockif_req *br = &t->breq;
	struct ufs_lu *lu = t->lu;
	uint64_t lba;
	int error;

	if (ufshci_task_dropped(dev->sc, t)) {
		/* Without its flushes a change of the power mode is undone. */
		t->new_mode = t->old_mode;
		t->outcome = UFS_OUT_ABORTED;
		return (true);
	}
	br->br_callback = ufs_scsi_io_done;
	br->br_param = t;
	if (t->new_mode != 0 && ufs_scsi_suspend(dev, t))
		return (false);
	if (t->luns != 0 && t->done == t->total && !t->flush_last)
		ufs_scsi_next_lu(dev, t);
	if (t->flush_first || t->done == t->total) {
		if (!t->flush_first && !t->flush_last)
			return (true);
		if (t->flush_first)
			t->flush_first = false;
		else
			t->flush_last = false;
		t->len = 0;
		br->br_iovcnt = 0;
		br->br_offset = 0;
		br->br_resid = 0;
		error = blockif_flush(t->bc, br);
	} else {
		if (!ufs_scsi_io_buffers(dev, t))
			return (true);
		lba = t->lba + t->done / UFS_BLOCK_SIZE;
		br->br_offset = lba * UFS_BLOCK_SIZE;
		br->br_resid = t->len;
		pthread_mutex_lock(&lu->mtx);
		t->end_lba = t->bc == lu->bc ?
		    lba + t->len / UFS_BLOCK_SIZE : 0;
		pthread_mutex_unlock(&lu->mtx);
		if (t->io == UFS_IO_WRITE || t->io == UFS_IO_FORMAT)
			error = blockif_write(t->bc, br);
		else if (t->io == UFS_IO_UNMAP)
			error = blockif_delete(t->bc, br);
		else
			error = blockif_read(t->bc, br);
	}
	if (error == 0)
		return (false);
	ufs_scsi_io_failed(t);
	return (true);
}

/*
 * Whether a running block_if request ends where the task starts.  block_if
 * would delay the task, which then counts as running without any progress.
 * This holds a task for one request at most, as block_if does.
 */
static bool
ufs_scsi_held(const struct ufs_lu *lu, const struct ufs_task *t)
{
	const struct ufs_task *r;

	if (t->lba == 0 || t->released)
		return (false);
	TAILQ_FOREACH(r, &lu->running, link)
		if (r->end_lba == t->lba)
			return (true);
	return (false);
}

/* The task to start next or NULL, UFS 2.2 section 10.7.1.1 */
static struct ufs_task *
ufs_scsi_next(const struct ufs_lu *lu)
{
	const struct ufs_task *first;
	struct ufs_task *t;

	if (lu->nrunning >= UFS_LU_INFLIGHT)
		return (NULL);
	first = TAILQ_FIRST(&lu->waiting);
	TAILQ_FOREACH(t, &lu->waiting, link) {
		switch (t->attr) {
		case UFS_ATTR_HEAD_OF_QUEUE:
			break;
		case UFS_ATTR_ORDERED:
			return (t == first && lu->nrunning == 0 ? t : NULL);
		default:
			if (lu->nexclusive != 0 ||
			    first->attr == UFS_ATTR_HEAD_OF_QUEUE)
				return (NULL);
			break;
		}
		if (!ufs_scsi_held(lu, t))
			return (t);
	}
	return (NULL);
}

static void
ufs_scsi_enqueue(struct ufs_lu *lu, struct ufs_task *t)
{
	struct ufs_task *next;

	pthread_mutex_lock(&lu->mtx);
	t->seq = lu->next_seq++;
	next = NULL;
	if (t->attr == UFS_ATTR_HEAD_OF_QUEUE)
		TAILQ_FOREACH(next, &lu->waiting, link)
			if (next->attr != UFS_ATTR_HEAD_OF_QUEUE)
				break;
	if (next != NULL)
		TAILQ_INSERT_BEFORE(next, t, link);
	else
		TAILQ_INSERT_TAIL(&lu->waiting, t, link);
	pthread_mutex_unlock(&lu->mtx);
}

/*
 * Stands for a task in lu->ending, because the controller may use the task for
 * a new request before ufshci_task_done() returns.
 */
struct ufs_ending {
	TAILQ_ENTRY(ufs_ending)	link;
	uint64_t		seq;
	uint8_t			iid;
	uint8_t			tag;
};

/* Called with the LU lock held, when t leaves its list to be completed. */
static void
ufs_scsi_add_ending(struct ufs_lu *lu, struct ufs_ending *ending,
    const struct ufs_task *t)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;

	ending->seq = t->seq;
	ending->iid = req->iid;
	ending->tag = req->task_tag;
	TAILQ_INSERT_TAIL(&lu->ending, ending, link);
}

/*
 * Whether a function is for the command with this number, Initiator ID and
 * tag, UFS 2.2 section 10.9.8
 */
static bool
ufs_scsi_is_target(const struct ufs_tm *tm, uint64_t seq, uint8_t iid,
    uint8_t tag)
{

	if (seq >= tm->seq)
		return (false);
	switch (tm->func) {
	case UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK:
	case UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK:
		return (iid == tm->iid && tag == tm->tag);
	case UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK_SET:
	case UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASKSET:
		return (iid == tm->iid);
	default:
		return (true);
	}
}

static bool
ufs_scsi_is_target_task(const struct ufs_tm *tm, const struct ufs_task *t)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;

	return (ufs_scsi_is_target(tm, t->seq, req->iid, req->task_tag));
}

static bool
ufs_scsi_has_target(const struct ufs_task_list *list, const struct ufs_tm *tm)
{
	const struct ufs_task *t;

	TAILQ_FOREACH(t, list, link)
		if (ufs_scsi_is_target_task(tm, t))
			return (true);
	return (false);
}

/* Whether a target of tm is not completed.  None is in waiting. */
static bool
ufs_scsi_tm_waits(const struct ufs_lu *lu, const struct ufs_tm *tm)
{
	const struct ufs_ending *ending;

	TAILQ_FOREACH(ending, &lu->ending, link)
		if (ufs_scsi_is_target(tm, ending->seq, ending->iid,
		    ending->tag))
			return (true);
	return (ufs_scsi_has_target(&lu->running, tm) ||
	    ufs_scsi_has_target(&lu->aborted, tm));
}

/* The state of an LU after a reset */
static void
ufs_scsi_reset_lu_locked(struct ufs_lu *lu)
{

	lu->ua = true;
	lu->stopped = false;
	lu->mode = lu->mode_saved;
}

/* Answers the functions in lu->tms whose targets are all completed. */
static void
ufs_scsi_answer_tms(struct ufs_dev *dev, struct ufs_lu *lu)
{
	struct ufs_tm *tm;

	for (;;) {
		pthread_mutex_lock(&lu->mtx);
		TAILQ_FOREACH(tm, &lu->tms, link)
			if (!ufs_scsi_tm_waits(lu, tm))
				break;
		if (tm != NULL) {
			TAILQ_REMOVE(&lu->tms, tm, link);
			/*
			 * This comes after the end of all earlier commands.
			 * Otherwise one of them could take the unit attention
			 * or change the mode pages again.
			 */
			if (tm->func ==
			    UFSHCI_TASK_MGMT_FUNCTION_LOGICAL_UNIT_RESET)
				ufs_scsi_reset_lu_locked(lu);
		}
		pthread_mutex_unlock(&lu->mtx);
		if (tm == NULL)
			return;

		ufs_dev_tm_done(dev, tm,
		    UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_COMPLETE);
	}
}

/* Completes a task.  Afterwards it may belong to a new request. */
static void
ufs_scsi_end(struct ufs_dev *dev, struct ufs_task *t)
{
	struct ufs_lu *lu = t->lu;
	struct ufs_ending ending;
	const bool counted = t->counted;
	const bool exclusive = t->attr != UFS_ATTR_SIMPLE;
	bool tms;

	if (t->new_mode != 0)
		ufs_dev_set_power_mode(dev, t->new_mode);

	pthread_mutex_lock(&lu->mtx);
	TAILQ_REMOVE(&lu->running, t, link);
	ufs_scsi_add_ending(lu, &ending, t);
	pthread_mutex_unlock(&lu->mtx);

	ufshci_task_done(dev->sc, t);

	pthread_mutex_lock(&lu->mtx);
	TAILQ_REMOVE(&lu->ending, &ending, link);
	lu->nrunning--;
	if (exclusive)
		lu->nexclusive--;
	tms = !TAILQ_EMPTY(&lu->tms);
	pthread_mutex_unlock(&lu->mtx);

	if (counted) {
		pthread_mutex_lock(&dev->mtx);
		dev->nactive--;
		pthread_mutex_unlock(&dev->mtx);
	}
	if (tms)
		ufs_scsi_answer_tms(dev, lu);
}

/*
 * Starts all tasks that can start, and a change of the power mode that waited.
 * Called after every change of the queue.
 */
static void
ufs_scsi_run(struct ufs_dev *dev, struct ufs_lu *lu)
{
	struct ufs_task *t;

	for (;;) {
		pthread_mutex_lock(&lu->mtx);
		t = ufs_scsi_next(lu);
		if (t != NULL) {
			TAILQ_REMOVE(&lu->waiting, t, link);
			TAILQ_INSERT_TAIL(&lu->running, t, link);
			lu->nrunning++;
			if (t->attr != UFS_ATTR_SIMPLE)
				lu->nexclusive++;
		}
		pthread_mutex_unlock(&lu->mtx);

		if (t != NULL) {
			/* Maybe too late for ufs_scsi_cancel_dropped() */
			if (!ufshci_task_dropped(dev->sc, t))
				ufs_scsi_exec(dev, lu, t);
		} else if ((t = ufs_scsi_resume(dev)) != NULL)
			lu = t->lu;
		else
			return;
		if (ufs_scsi_io(dev, t))
			ufs_scsi_end(dev, t);
	}
}

/*
 * Called when all data of a write is written, but not flushed.  Earlier, the
 * flush of a MODE SELECT that turns WCE off, or of a START STOP UNIT, could
 * miss a part of the data.
 */
static void
ufs_scsi_written(struct ufs_lu *lu, struct ufs_task *t)
{

	pthread_mutex_lock(&lu->mtx);
	if (lu->stopped || ufs_scsi_write_through(&lu->mode))
		t->flush_last = true;
	pthread_mutex_unlock(&lu->mtx);
}

/* The callback of block_if.  The next request may start where br ended. */
static void
ufs_scsi_io_done(struct blockif_req *br, int err)
{
	struct ufs_task *t = br->br_param;
	struct ufs_dev *dev = t->dev;
	struct ufs_lu *lu = t->lu;
	struct ufs_task *w;
	uint64_t len;
	bool ended;

	ufshci_dev_enter(dev->sc);
	pthread_mutex_lock(&lu->mtx);
	TAILQ_FOREACH(w, &lu->waiting, link)
		if (w->lba == t->end_lba)
			w->released = true;
	t->end_lba = 0;
	pthread_mutex_unlock(&lu->mtx);

	if (err != 0 || br->br_resid != 0) {
		ufs_scsi_io_failed(t);
		ended = true;
	} else {
		/* A read can end inside the last block. */
		len = MIN(t->len, t->total - t->done);
		ended = len != 0 && t->io == UFS_IO_READ && t->bounced &&
		    !ufs_scsi_copy(dev, t, t->bounce, len, true);
		if (!ended) {
			t->done += len;
			if (len != 0 && t->io == UFS_IO_WRITE &&
			    t->done == t->total)
				ufs_scsi_written(lu, t);
			ended = ufs_scsi_io(dev, t);
		}
	}
	if (ended)
		ufs_scsi_end(dev, t);
	ufs_scsi_run(dev, lu);
	ufshci_dev_leave(dev->sc);
}

/* Gets the range of blocks that a CDB has.  Other commands have none. */
static void
ufs_scsi_decode_range(struct ufs_task *t)
{
	const uint8_t *cdb = ufs_scsi_cdb(t);

	t->lba = 0;
	t->blocks = 0;
	switch (cdb[0]) {
	case READ_6:
	case WRITE_6:
		t->lba = scsi_3btoul(&cdb[1]) & (SRW_TOPADDR << 16 | 0xffff);
		t->blocks = cdb[4] != 0 ? cdb[4] : 256;
		break;
	case READ_10:
	case WRITE_10:
	case VERIFY_10:
	case SYNCHRONIZE_CACHE:
	case UFS_PRE_FETCH_10:
		t->lba = be32dec(&cdb[2]);
		t->blocks = be16dec(&cdb[7]);
		break;
	case READ_16:
	case WRITE_16:
		t->lba = be64dec(&cdb[2]);
		t->blocks = be32dec(&cdb[10]);
		break;
	}
}

void
ufs_scsi_submit(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;
	struct ufshci_upiu_header *resp;
	struct ufs_lu *lu;
	uint8_t mode;

	resp = ufs_dev_response(t, UFSHCI_UPIU_TRANSACTION_CODE_RESPONSE);
	resp->lun = req->lun;
	resp->iid = req->iid;
	resp->cmd_set_type = req->cmd_set_type;
	if (req->cmd_set_type != UFSHCI_COMMAND_SET_TYPE_SCSI) {
		/* UFS 2.2 section 10.7.10: a response without data */
		resp->response = UFSHCI_RESPONSE_CODE_TARGET_FAILURE;
		ufshci_task_done(dev->sc, t);
		return;
	}
	/* Right for a command that transfers no data */
	ufs_scsi_residual(t, ufs_scsi_edtl(t, UFSHCI_OPERATIONAL_FLAG_R |
	    UFSHCI_OPERATIONAL_FLAG_W), 0);

	lu = ufs_scsi_find_lu(dev, req->lun);
	if (lu == NULL) {
		mode = ufs_dev_power_mode(dev);
		if (mode == UFS_POWER_ACTIVE)
			ufs_scsi_exec_absent(dev, t, req->lun,
			    *(const uint8_t *)ufs_scsi_cdb(t));
		else
			ufs_scsi_refuse(t, NULL, mode);
		ufshci_task_done(dev->sc, t);
		return;
	}

	t->dev = dev;
	t->lu = lu;
	t->attr = req->task_attribute;
	if (t->attr != UFS_ATTR_ORDERED && t->attr != UFS_ATTR_HEAD_OF_QUEUE)
		t->attr = UFS_ATTR_SIMPLE;
	t->io = UFS_IO_NONE;
	t->bc = lu->bc;
	t->luns = 0;
	t->counted = false;
	t->new_mode = 0;
	t->old_mode = 0;
	t->flush_first = false;
	t->flush_last = false;
	t->total = 0;
	t->done = 0;
	t->end_lba = 0;
	t->released = false;
	ufs_scsi_decode_range(t);
	ufs_scsi_enqueue(lu, t);
	ufs_scsi_run(dev, lu);
}

/* Completes the removed tasks, also those that another thread removed. */
static void
ufs_scsi_end_aborted(struct ufs_dev *dev, struct ufs_lu *lu)
{
	struct ufs_ending ending;
	struct ufs_task *t;

	pthread_mutex_lock(&lu->mtx);
	while ((t = TAILQ_FIRST(&lu->aborted)) != NULL) {
		TAILQ_REMOVE(&lu->aborted, t, link);
		ufs_scsi_add_ending(lu, &ending, t);
		pthread_mutex_unlock(&lu->mtx);

		t->outcome = UFS_OUT_ABORTED;
		ufshci_task_done(dev->sc, t);

		pthread_mutex_lock(&lu->mtx);
		TAILQ_REMOVE(&lu->ending, &ending, link);
	}
	pthread_mutex_unlock(&lu->mtx);
}

/*
 * Removes the waiting commands of a function.  The running ones go on, and the
 * last command that is completed leads to the answer.
 */
static void
ufs_scsi_cancel(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_tm *tm)
{
	struct ufs_task *next, *t;

	pthread_mutex_lock(&lu->mtx);
	tm->seq = lu->next_seq;
	TAILQ_FOREACH_SAFE(t, &lu->waiting, link, next) {
		if (!ufs_scsi_is_target_task(tm, t))
			continue;
		TAILQ_REMOVE(&lu->waiting, t, link);
		TAILQ_INSERT_TAIL(&lu->aborted, t, link);
	}
	TAILQ_INSERT_TAIL(&lu->tms, tm, link);
	pthread_mutex_unlock(&lu->mtx);

	ufs_scsi_end_aborted(dev, lu);
	ufs_scsi_answer_tms(dev, lu);
	/* Others may have waited for a removed command. */
	ufs_scsi_run(dev, lu);
}

/*
 * UFS 2.2 sections 10.9.8.5 and 10.9.8.6.  FUNCTION COMPLETE tells the guest
 * that the command is gone, so it has to wait while the command is completed.
 */
static void
ufs_scsi_query(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_tm *tm)
{
	bool found;

	pthread_mutex_lock(&lu->mtx);
	tm->seq = lu->next_seq;
	found = ufs_scsi_has_target(&lu->waiting, tm) ||
	    ufs_scsi_has_target(&lu->running, tm);
	if (!found)
		TAILQ_INSERT_TAIL(&lu->tms, tm, link);
	pthread_mutex_unlock(&lu->mtx);

	if (found)
		ufs_dev_tm_done(dev, tm,
		    UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_SUCCEEDED);
	else
		ufs_scsi_answer_tms(dev, lu);
}

/* UFS 2.2 section 10.7.6 */
void
ufs_scsi_task_mgmt(struct ufs_dev *dev, struct ufs_tm *tm)
{
	const struct ufshci_task_mgmt_request_upiu *req =
	    (const void *)tm->req;
	struct ufs_lu *lu;

	lu = ufs_scsi_find_lu(dev, req->header.lun);
	if (lu == NULL) {
		ufs_dev_tm_done(dev, tm,
		    UFSHCI_TASK_MGMT_SERVICE_RESPONSE_INCORRECT_LUN);
		return;
	}

	tm->func = req->header.ext_iid_or_function;
	tm->iid = req->header.iid;
	tm->tag = be32toh(req->input_param2) & 0xff;
	switch (tm->func) {
	case UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK:
	case UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK_SET:
	case UFSHCI_TASK_MGMT_FUNCTION_CLEAR_TASK_SET:
	case UFSHCI_TASK_MGMT_FUNCTION_LOGICAL_UNIT_RESET:
		ufs_scsi_cancel(dev, lu, tm);
		break;
	case UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK:
	case UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASKSET:
		ufs_scsi_query(dev, lu, tm);
		break;
	default:
		ufs_dev_tm_done(dev, tm,
		    UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_NOT_SUPPORTED);
		break;
	}
}

static void
ufs_scsi_cancel_dropped_lu(struct ufs_dev *dev, struct ufs_lu *lu)
{
	struct ufs_task *next, *t;

	pthread_mutex_lock(&lu->mtx);
	TAILQ_FOREACH_SAFE(t, &lu->waiting, link, next) {
		/* A task that got a new request in the meantime stays. */
		if (!ufshci_task_dropped(dev->sc, t))
			continue;
		TAILQ_REMOVE(&lu->waiting, t, link);
		TAILQ_INSERT_TAIL(&lu->aborted, t, link);
	}
	pthread_mutex_unlock(&lu->mtx);

	ufs_scsi_end_aborted(dev, lu);
	ufs_scsi_answer_tms(dev, lu);
	/* Others may have waited for a removed command. */
	ufs_scsi_run(dev, lu);
}

void
ufs_scsi_cancel_dropped(struct ufs_dev *dev)
{
	int i;

	for (i = 0; i < UFS_MAX_LU; i++)
		if (dev->lus[i].present)
			ufs_scsi_cancel_dropped_lu(dev, &dev->units[i]);
	for (i = 0; i < UFS_NUM_WLU; i++)
		ufs_scsi_cancel_dropped_lu(dev, &dev->wlus[i]);
}

static void
ufs_scsi_reset_lu(struct ufs_lu *lu)
{

	pthread_mutex_lock(&lu->mtx);
	ufs_scsi_reset_lu_locked(lu);
	pthread_mutex_unlock(&lu->mtx);
}

/* The queues are empty already, because their commands have ended. */
void
ufs_scsi_reset(struct ufs_dev *dev)
{
	int i;

	for (i = 0; i < UFS_MAX_LU; i++)
		if (dev->lus[i].present)
			ufs_scsi_reset_lu(&dev->units[i]);
	for (i = 0; i < UFS_NUM_WLU; i++)
		ufs_scsi_reset_lu(&dev->wlus[i]);
}

static bool
ufs_scsi_lu_busy(struct ufs_lu *lu)
{
	bool busy;

	pthread_mutex_lock(&lu->mtx);
	busy = !TAILQ_EMPTY(&lu->waiting) || !TAILQ_EMPTY(&lu->running);
	pthread_mutex_unlock(&lu->mtx);
	return (busy);
}

bool
ufs_scsi_busy(struct ufs_dev *dev)
{
	int i;

	for (i = 0; i < UFS_MAX_LU; i++)
		if (dev->lus[i].present && ufs_scsi_lu_busy(&dev->units[i]))
			return (true);
	for (i = 0; i < UFS_NUM_WLU; i++)
		if (ufs_scsi_lu_busy(&dev->wlus[i]))
			return (true);
	return (false);
}
