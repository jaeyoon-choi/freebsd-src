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

#include "config.h"
#include "debug.h"
#include "pci_emul.h"
#include "pci_ufshci.h"

/* Basic Header Status of a REJECT UPIU, UFS 2.2 section 10.7.10.1 */
#define	UFS_REJECT_STATUS_OFFSET	12
#define	UFS_REJECT_INVALID_TYPE		0x01

/* Adds the LUs that have a node "lun.N".  Returns 0 or an errno value. */
static int
ufs_dev_add_lus(struct ufs_dev *dev, nvlist_t *nvl)
{
	const struct pci_devinst *pi = ufshci_devinst(dev->sc);
	nvlist_t *luns[UFS_MAX_LU] = { NULL };
	nvlist_t *lun_nvl;
	const char *name;
	void *cookie;
	int error, lun, type;

	lun_nvl = find_relative_config_node(nvl, "lun");
	if (lun_nvl == NULL) {
		EPRINTLN("ufshci: pci.%d.%d.%d has no logical unit, set "
		    "lun.0.path or add a path to the -s option", pi->pi_bus,
		    pi->pi_slot, pi->pi_func);
		return (EINVAL);
	}

	cookie = NULL;
	while ((name = nvlist_next(lun_nvl, &type, &cookie)) != NULL) {
		lun = name[0] - '0';
		if (lun < 0 || lun >= UFS_MAX_LU || name[1] != '\0') {
			EPRINTLN("ufshci: pci.%d.%d.%d.lun.%s: "
			    "the number is not in the range 0 to %d",
			    pi->pi_bus, pi->pi_slot, pi->pi_func, name,
			    UFS_MAX_LU - 1);
			return (EINVAL);
		}
		if (type != NV_TYPE_NVLIST) {
			EPRINTLN("ufshci: pci.%d.%d.%d.lun.%s is not a node, "
			    "set lun.%s.path", pi->pi_bus, pi->pi_slot,
			    pi->pi_func, name, name);
			return (EINVAL);
		}
		luns[lun] = find_relative_config_node(lun_nvl, name);
	}
	for (lun = 0; lun < UFS_MAX_LU; lun++) {
		if (luns[lun] == NULL)
			continue;
		error = ufs_scsi_add_lu(dev, lun, luns[lun]);
		if (error != 0)
			return (error);
	}
	return (0);
}

struct ufs_dev *
ufs_dev_create(struct pci_ufshci_softc *sc, nvlist_t *nvl)
{
	const struct pci_devinst *pi = ufshci_devinst(sc);
	struct ufs_dev *dev;
	int error;

	dev = calloc(1, sizeof(*dev));
	if (dev == NULL)
		return (NULL);
	dev->sc = sc;
	if (strlcpy(dev->serial, get_config_value_node(nvl, "ser"),
	    sizeof(dev->serial)) >= sizeof(dev->serial)) {
		EPRINTLN("ufshci: pci.%d.%d.%d.ser is longer than %d "
		    "characters", pi->pi_bus, pi->pi_slot, pi->pi_func,
		    UFS_SERIAL_LEN);
		free(dev);
		errno = EINVAL;
		return (NULL);
	}
	pthread_mutex_init(&dev->mtx, NULL);
	ufs_scsi_init(dev);
	error = ufs_dev_add_lus(dev, nvl);
	if (error != 0) {
		/* bhyve exits, which also closes the disks. */
		free(dev);
		errno = error;
		return (NULL);
	}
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

/*
 * The answer to an invalid Transaction Type, UFS 2.2 section 10.7.10.  resp has
 * the type and the task tag already.
 */
static void
ufs_dev_reject(const struct ufshci_upiu_header *req,
    struct ufshci_upiu_header *resp)
{

	resp->lun = req->lun;
	resp->iid = req->iid;
	resp->response = UFSHCI_RESPONSE_CODE_TARGET_FAILURE;
	((uint8_t *)resp)[UFS_REJECT_STATUS_OFFSET] = UFS_REJECT_INVALID_TYPE;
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
		ufs_dev_reject(req, ufs_dev_response(t,
		    UFSHCI_UPIU_TRANSACTION_CODE_REJECT_UPIU));
		ufshci_task_done(dev->sc, t);
		break;
	}
}

void
ufs_dev_cancel(struct ufs_dev *dev)
{

	ufs_scsi_cancel_dropped(dev);
}

void
ufs_dev_reset(struct ufs_dev *dev, enum ufs_reset kind)
{

	ufs_scsi_reset(dev);
	ufs_query_reset(dev, kind);
}

static void *
ufs_dev_tm_response(struct ufs_tm *tm, uint8_t type)
{
	const struct ufshci_upiu_header *req = (const void *)tm->req;
	struct ufshci_upiu_header *resp = (void *)tm->resp;

	memset(tm->resp, 0, sizeof(tm->resp));
	resp->trans_type = type;
	resp->lun = req->lun;
	resp->task_tag = req->task_tag;
	resp->iid = req->iid;
	return (resp);
}

/* UFS 2.2 section 10.7.7 */
void
ufs_dev_tm_done(struct ufs_dev *dev, struct ufs_tm *tm, uint8_t service)
{
	struct ufshci_task_mgmt_response_upiu *resp;

	resp = ufs_dev_tm_response(tm,
	    UFSHCI_UPIU_TRANSACTION_CODE_TASK_MANAGEMENT_RESPONSE);
	if (service != UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_COMPLETE &&
	    service != UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_SUCCEEDED)
		resp->header.response = UFSHCI_RESPONSE_CODE_TARGET_FAILURE;
	resp->output_param1 = htobe32(service);
	ufshci_tm_done(dev->sc, tm);
}

void
ufs_dev_task_mgmt(struct ufs_dev *dev, struct ufs_tm *tm)
{
	const struct ufshci_upiu_header *req = (const void *)tm->req;
	uint8_t mode;

	/* As in ufs_dev_submit(), all bits of the type count. */
	if (req->trans_type !=
	    UFSHCI_UPIU_TRANSACTION_CODE_TASK_MANAGEMENT_REQUEST) {
		ufs_dev_reject(req, ufs_dev_tm_response(tm,
		    UFSHCI_UPIU_TRANSACTION_CODE_REJECT_UPIU));
		ufshci_tm_done(dev->sc, tm);
		return;
	}
	/* UFS 2.2 table 7-4 */
	mode = ufs_dev_power_mode(dev);
	if (mode == UFS_POWER_SLEEP || mode == UFS_POWER_POWERDOWN) {
		ufs_dev_tm_done(dev, tm,
		    UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_FAILED);
		return;
	}
	/* Completes the request itself, maybe later in another thread. */
	ufs_scsi_task_mgmt(dev, tm);
}
