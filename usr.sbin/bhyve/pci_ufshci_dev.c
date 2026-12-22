/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* UFS device emulation: takes request UPIUs and answers them. */

#include <sys/param.h>
#include <sys/endian.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cam/scsi/scsi_all.h>

#include "config.h"
#include "debug.h"
#include "pci_ufshci.h"

/* Basic Header Status of a REJECT UPIU, UFS 2.2 section 10.7.10.1 */
#define	UFS_REJECT_STATUS_OFFSET	12
#define	UFS_REJECT_INVALID_TYPE		0x01

struct ufs_dev *
ufs_dev_create(struct pci_ufshci_softc *sc, nvlist_t *nvl)
{
	struct ufs_dev *dev;

	dev = calloc(1, sizeof(*dev));
	if (dev == NULL)
		return (NULL);
	dev->sc = sc;
	if (strlcpy(dev->serial, get_config_value_node(nvl, "ser"),
	    sizeof(dev->serial)) >= sizeof(dev->serial)) {
		EPRINTLN("ufshci: ser is longer than %d characters",
		    UFS_SERIAL_LEN);
		free(dev);
		errno = EINVAL;
		return (NULL);
	}
	pthread_mutex_init(&dev->mtx, NULL);
	ufs_query_init(dev);
	return (dev);
}

const struct ufs_lu_info *
ufs_dev_lu_info(struct ufs_dev *dev, int lun)
{

	if (lun < 0 || lun >= UFS_MAX_LU)
		return (NULL);
	return (&dev->lus[lun]);
}

uint8_t
ufs_dev_power_mode(struct ufs_dev *dev)
{
	uint8_t mode;

	pthread_mutex_lock(&dev->mtx);
	mode = dev->attrs[UFSHCI_ATTR_B_CURRENT_POWER_MODE];
	pthread_mutex_unlock(&dev->mtx);
	return (mode);
}

void
ufs_dev_set_power_mode(struct ufs_dev *dev, uint8_t mode)
{

	pthread_mutex_lock(&dev->mtx);
	dev->attrs[UFSHCI_ATTR_B_CURRENT_POWER_MODE] = mode;
	pthread_mutex_unlock(&dev->mtx);
}

void *
ufs_dev_response(struct ufs_task *t, uint8_t type)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;
	struct ufshci_upiu_header *resp = (void *)t->resp;

	memset(t->resp, 0, sizeof(t->resp));
	resp->trans_type = type;
	resp->task_tag = req->task_tag;
	t->resp_len = UFS_UPIU_SIZE;
	t->outcome = UFS_OUT_RESPONSE;
	return (resp);
}

/* The answer to an invalid Transaction Type, UFS 2.2 section 10.7.10 */
static void
ufs_dev_reject(struct ufs_task *t)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;
	struct ufshci_upiu_header *resp;

	resp = ufs_dev_response(t, UFSHCI_UPIU_TRANSACTION_CODE_REJECT_UPIU);
	resp->lun = req->lun;
	resp->iid = req->iid;
	resp->response = UFSHCI_RESPONSE_CODE_TARGET_FAILURE;
	t->resp[UFS_REJECT_STATUS_OFFSET] = UFS_REJECT_INVALID_TYPE;
}

/* There are no logical units yet. */
void
ufs_scsi_submit(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;
	struct ufshci_cmd_response_upiu *resp;
	struct scsi_sense_data_fixed *sense;
	const uint16_t len = sizeof(resp->sense_data_len) +
	    sizeof(resp->sense_data);

	resp = ufs_dev_response(t, UFSHCI_UPIU_TRANSACTION_CODE_RESPONSE);
	resp->header.lun = req->lun;
	resp->header.iid = req->iid;
	resp->header.cmd_set_type = req->cmd_set_type;
	resp->header.ext_iid_or_status = SCSI_STATUS_CHECK_COND;
	resp->header.data_segment_length = htobe16(len);
	resp->sense_data_len = htobe16(sizeof(resp->sense_data));
	t->resp_len += len;

	/* LOGICAL UNIT NOT SUPPORTED */
	sense = (void *)resp->sense_data;
	sense->error_code = SSD_CURRENT_ERROR;
	sense->flags = SSD_KEY_ILLEGAL_REQUEST;
	sense->extra_len = sizeof(resp->sense_data) -
	    offsetof(struct scsi_sense_data_fixed, cmd_spec_info);
	sense->add_sense_code = 0x25;

	ufshci_task_done(dev->sc, t);
}

void
ufs_dev_submit(struct ufs_dev *dev, struct ufs_task *t)
{
	const struct ufshci_upiu_header *req = (const void *)t->req;

	/* The HD and DD bits also make a type invalid. */
	switch (req->trans_type) {
	case UFSHCI_UPIU_TRANSACTION_CODE_NOP_OUT:
		(void)ufs_dev_response(t, UFSHCI_UPIU_TRANSACTION_CODE_NOP_IN);
		ufshci_task_done(dev->sc, t);
		break;
	case UFSHCI_UPIU_TRANSACTION_CODE_QUERY_REQUEST:
		ufs_query_exec(dev, t);
		ufshci_task_done(dev->sc, t);
		break;
	case UFSHCI_UPIU_TRANSACTION_CODE_COMMAND:
		/* Completes the task itself, maybe later in another thread. */
		ufs_scsi_submit(dev, t);
		break;
	default:
		ufs_dev_reject(t);
		ufshci_task_done(dev->sc, t);
		break;
	}
}
