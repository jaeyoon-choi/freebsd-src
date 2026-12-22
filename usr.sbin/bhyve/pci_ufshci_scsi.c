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
ufs_scsi_copy(struct ufs_dev *dev, struct ufs_task *t, void *buf, uint32_t len,
    bool to_guest)
{

	if (len == 0)
		return (true);
	switch (ufshci_task_copy(dev->sc, t, buf, len, to_guest)) {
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

	/* The unit attention stays when this command fails. */
	if ((cdb->byte2 & SRS_DESC) != 0) {
		ufs_scsi_bad_cdb(t);
		return;
	}
	if (lu == NULL)
		ufs_scsi_sense(buf, SSD_KEY_ILLEGAL_REQUEST, 0x25, 0x00);
	else if (ufs_scsi_take_ua(lu))
		ufs_scsi_sense(buf, SSD_KEY_UNIT_ATTENTION, 0x29, 0x00);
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
 * Checks a FORMAT UNIT and returns a bit for each LU to format.  0 means that
 * the command has ended with an error.
 */
static uint32_t
ufs_scsi_format_luns(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{
	const struct scsi_format_unit *cdb = ufs_scsi_cdb(t);
	uint32_t luns;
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
	for (i = 0; i < UFS_MAX_LU; i++) {
		if ((luns & (1u << i)) != 0 &&
		    ufs_scsi_write_protected(&dev->units[i])) {
			/* WRITE PROTECTED */
			ufs_scsi_check(t, SSD_KEY_DATA_PROTECT, 0x27, 0x00);
			return (0);
		}
	}
	return (luns);
}

/* UFS 2.2 sections 11.3.18 and 12.2.3.4 */
static void
ufs_scsi_format_unit(struct ufs_dev *dev, struct ufs_lu *lu, struct ufs_task *t)
{

	if (ufs_scsi_format_luns(dev, lu, t) == 0)
		return;
	/* Nothing can write the zeros yet: FORMAT COMMAND FAILED */
	ufs_scsi_check(t, SSD_KEY_MEDIUM_ERROR, 0x31, 0x01);
}

static const struct ufs_scsi_cmd {
	uint8_t	opcode;
	uint8_t	kinds;		/* of LU, UFS 2.2 table 10-59 */
	bool	ignores_ua;	/* runs with a unit attention pending */
	void	(*exec)(struct ufs_dev *, struct ufs_lu *, struct ufs_task *);
} ufs_scsi_cmds[] = {
	{ TEST_UNIT_READY, UFS_LU_ANY, false, ufs_scsi_test_unit_ready },
	{ REQUEST_SENSE, UFS_LU_ANY, true, ufs_scsi_request_sense },
	{ FORMAT_UNIT, UFS_LU_DISK | UFS_LU_DEVICE, false,
	    ufs_scsi_format_unit },
	{ INQUIRY, UFS_LU_ANY, true, ufs_scsi_inquiry },
	{ SEND_DIAGNOSTIC, UFS_LU_DISK, false, ufs_scsi_send_diagnostic },
	{ READ_CAPACITY, UFS_LU_DISK, false, ufs_scsi_read_capacity_10 },
	{ WRITE_BUFFER, UFS_LU_DISK, false, ufs_scsi_write_buffer },
	{ MODE_SELECT_10, UFS_LU_DISK, false, ufs_scsi_mode_select },
	{ MODE_SENSE_10, UFS_LU_DISK, false, ufs_scsi_mode_sense },
	{ SERVICE_ACTION_IN, UFS_LU_DISK, false, ufs_scsi_read_capacity_16 },
	{ REPORT_LUNS, UFS_LU_DISK | UFS_LU_REPORT_LUNS, true,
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

static void
ufs_scsi_exec(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;
	const struct ufs_scsi_cmd *cmd;
	struct ufshci_upiu_header *resp;
	struct ufs_lu *lu;
	uint8_t opcode;
	size_t i;

	resp = ufs_dev_response(t, UFSHCI_UPIU_TRANSACTION_CODE_RESPONSE);
	resp->lun = req->lun;
	resp->iid = req->iid;
	resp->cmd_set_type = req->cmd_set_type;
	if (req->cmd_set_type != UFSHCI_COMMAND_SET_TYPE_SCSI) {
		/* UFS 2.2 section 10.7.10: a response without data */
		resp->response = UFSHCI_RESPONSE_CODE_TARGET_FAILURE;
		return;
	}
	/* Right for a command that transfers no data */
	ufs_scsi_residual(t, ufs_scsi_edtl(t, UFSHCI_OPERATIONAL_FLAG_R |
	    UFSHCI_OPERATIONAL_FLAG_W), 0);

	opcode = *(const uint8_t *)ufs_scsi_cdb(t);
	lu = ufs_scsi_find_lu(dev, req->lun);
	if (lu == NULL) {
		ufs_scsi_exec_absent(dev, t, req->lun, opcode);
		return;
	}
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
	cmd->exec(dev, lu, t);
}

void
ufs_scsi_submit(struct ufs_dev *dev, struct ufs_task *t)
{

	ufs_scsi_exec(dev, t);
	ufshci_task_done(dev->sc, t);
}
