/*
 * Copyright (c) 2026, Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/domainset.h>
#include <sys/module.h>
#include <sys/smp.h>

#include "ufshci_private.h"
#include "ufshci_reg.h"

/*
 * Each hardware queue pairs a submission queue ring with a completion
 * queue ring. Both rings share one two-page DMA allocation. The SQ
 * ring starts at the first page and the CQ ring at the second page.
 */
int
ufshci_req_mcq_construct(struct ufshci_controller *ctrlr,
    struct ufshci_req_queue *req_queue, uint32_t num_entries,
    bool is_task_mgmt)
{
	struct ufshci_hw_queue *hwq;
	struct ufshci_tracker *tr;
	uint64_t queuemem_phys;
	uint8_t *queuemem;
	size_t alloc_size;
	uint32_t num_q, qid, i;
	uint8_t qcfgptr;
	int cpu, error, n;

	KASSERT(!is_task_mgmt,
	    ("Task management requests support only the single doorbell"));
	KASSERT(num_entries * sizeof(struct ufshci_utp_xfer_req_desc) <=
		ctrlr->page_size,
	    ("The submission queue ring must fit in one page"));

	req_queue->ctrlr = ctrlr;
	req_queue->is_task_mgmt = is_task_mgmt;
	req_queue->num_entries = num_entries;
	/*
	 * A ring reads as empty when its head equals its tail, so one entry
	 * stays unused. Each request makes one completion.
	 */
	req_queue->num_trackers = num_entries - 1;
	/* Queue 0 is the admin queue. The I/O queues follow it. */
	num_q = ctrlr->num_io_queues + 1;

	/* CPU ids can have gaps, so share the queues out by position. */
	n = 0;
	CPU_FOREACH(cpu)
		ctrlr->cpu_ioq[cpu] = n++ * ctrlr->num_io_queues / mp_ncpus;

	req_queue->hwq = malloc(sizeof(struct ufshci_hw_queue) * num_q,
	    M_UFSHCI, M_ZERO | M_NOWAIT);
	if (req_queue->hwq == NULL)
		return (ENOMEM);

	/* Destroy walks every queue and skips the ones not reached. */
	req_queue->num_q = num_q;

	/* The admin queue owns the low tags, so keep them out of the pool. */
	mtx_init(&req_queue->tag_lock, "ufshci mcq tag lock", NULL, MTX_DEF);
	bit_nset(req_queue->tag_map, 0, UFSHCI_MCQ_ENTRIES - 1);

	qcfgptr = UFSHCIV(UFSHCI_MCQCAP_REG_QCFGPTR, ctrlr->mcqcap);
	for (qid = 0; qid < req_queue->num_q; qid++) {
		hwq = &req_queue->hwq[qid];

		hwq->id = qid;
		hwq->qcfg = UFSHCI_MCQ_QCFG(qcfgptr, qid);
		hwq->num_entries = req_queue->num_entries;
		hwq->num_trackers = req_queue->num_trackers;
		hwq->ctrlr = ctrlr;
		hwq->req_queue = req_queue;
		hwq->domain = req_queue->domain;
		/*
		 * Run the watchdog on a CPU that submits to this queue.
		 * The callout needs a present CPU, and CPU ids can be
		 * sparse, so walk the present ones. The admin queue
		 * stays on the first CPU.
		 */
		hwq->cpu = CPU_FIRST();
		if (qid != UFSHCI_MCQ_ADMIN_Q) {
			CPU_FOREACH(cpu) {
				if (ctrlr->cpu_ioq[cpu] == qid - 1) {
					hwq->cpu = cpu;
					break;
				}
			}
		}

		mtx_init(&hwq->qlock, "ufshci mcq lock", NULL, MTX_DEF);
		mtx_init(&hwq->recovery_lock, "ufshci mcq recovery lock",
		    NULL, MTX_DEF);

		callout_init_mtx(&hwq->timer, &hwq->recovery_lock, 0);
		hwq->timer_armed = false;
		hwq->recovery_state = RECOVERY_WAITING;

		/*
		 * Allocate physical memory for the SQ and CQ rings.
		 * Note: The ring base addresses are restricted to
		 * 1024-byte alignment. Page alignment keeps the CQ ring
		 * page-aligned as well.
		 */
		alloc_size = 2 * ctrlr->page_size;
		error = bus_dma_tag_create(bus_get_dma_tag(ctrlr->dev),
		    ctrlr->page_size, 0, BUS_SPACE_MAXADDR,
		    BUS_SPACE_MAXADDR, NULL, NULL, alloc_size, 1, alloc_size,
		    0, NULL, NULL, &hwq->dma_tag_queue);
		if (error != 0) {
			ufshci_printf(ctrlr,
			    "queue ring tag create failed %d\n", error);
			goto out;
		}

		error = bus_dmamem_alloc(hwq->dma_tag_queue,
		    (void **)&queuemem, BUS_DMA_COHERENT | BUS_DMA_NOWAIT,
		    &hwq->queuemem_map);
		if (error != 0) {
			ufshci_printf(ctrlr,
			    "failed to allocate queue ring memory\n");
			goto out;
		}

		error = bus_dmamap_load(hwq->dma_tag_queue,
		    hwq->queuemem_map, queuemem, alloc_size,
		    ufshci_single_map, &queuemem_phys, 0);
		if (error != 0) {
			ufshci_printf(ctrlr,
			    "failed to load queue ring memory\n");
			bus_dmamem_free(hwq->dma_tag_queue, queuemem,
			    hwq->queuemem_map);
			goto out;
		}

		hwq->utrd = (struct ufshci_utp_xfer_req_desc *)queuemem;
		hwq->cqe = (struct ufshci_completion_queue_entry *)(queuemem +
		    ctrlr->page_size);
		hwq->req_queue_addr = queuemem_phys;
		hwq->cq_queue_addr = queuemem_phys + ctrlr->page_size;

		hwq->num_cmds = 0;
		hwq->num_intr_handler_calls = 0;
		hwq->num_retries = 0;
		hwq->num_failures = 0;

		hwq->sq_head = 0;
		hwq->sq_tail = 0;
		hwq->cq_head = 0;

		/* Allocate trackers */
		hwq->act_tr = malloc_domainset(
		    sizeof(struct ufshci_tracker *) * hwq->num_trackers,
		    M_UFSHCI, DOMAINSET_PREF(hwq->domain), M_ZERO | M_WAITOK);

		TAILQ_INIT(&hwq->free_tr);
		TAILQ_INIT(&hwq->outstanding_tr);
		STAILQ_INIT(&hwq->queued_req);

		for (i = 0; i < hwq->num_trackers; i++) {
			tr = malloc_domainset(sizeof(struct ufshci_tracker),
			    M_UFSHCI, DOMAINSET_PREF(hwq->domain),
			    M_ZERO | M_WAITOK);

			tr->req_queue = req_queue;
			tr->hwq = hwq;
			tr->slot_num = i;
			tr->slot_state = UFSHCI_SLOT_STATE_FREE;
			TAILQ_INSERT_HEAD(&hwq->free_tr, tr, tailq);

			hwq->act_tr[i] = tr;
		}

		error = ufshci_req_queue_cmd_desc_construct(hwq);
		if (error != 0) {
			ufshci_printf(ctrlr,
			    "failed to construct cmd descriptor memory\n");
			goto out;
		}
	}

	/*
	 * No queue register is programmed here. A host controller
	 * reset may clear the queue registers, so the enable path
	 * programs the ones the driver uses on each enable.
	 */
	return (0);
out:
	ufshci_req_mcq_destroy(ctrlr, req_queue);
	return (error);
}

void
ufshci_req_mcq_destroy(struct ufshci_controller *ctrlr,
    struct ufshci_req_queue *req_queue)
{
	struct ufshci_hw_queue *hwq;
	uint32_t qid, i;

	if (req_queue->hwq == NULL)
		return;

	for (qid = 0; qid < req_queue->num_q; qid++) {
		hwq = &req_queue->hwq[qid];

		/* Skip the queues a failed construct never reached. */
		if (!mtx_initialized(&hwq->recovery_lock))
			continue;

		/* Stop the watchdog before freeing what it reads. */
		mtx_lock(&hwq->recovery_lock);
		hwq->timer_armed = false;
		mtx_unlock(&hwq->recovery_lock);
		callout_drain(&hwq->timer);

		if (hwq->act_tr != NULL) {
			ufshci_req_queue_cmd_desc_destroy(hwq);

			for (i = 0; i < hwq->num_trackers; i++)
				free(hwq->act_tr[i], M_UFSHCI);

			free(hwq->act_tr, M_UFSHCI);
			hwq->act_tr = NULL;
		}

		if (hwq->utrd != NULL) {
			bus_dmamap_unload(hwq->dma_tag_queue,
			    hwq->queuemem_map);
			bus_dmamem_free(hwq->dma_tag_queue, hwq->utrd,
			    hwq->queuemem_map);
			hwq->utrd = NULL;
			hwq->cqe = NULL;
		}

		if (hwq->dma_tag_queue) {
			bus_dma_tag_destroy(hwq->dma_tag_queue);
			hwq->dma_tag_queue = NULL;
		}

		mtx_destroy(&hwq->recovery_lock);
		mtx_destroy(&hwq->qlock);
	}

	mtx_destroy(&req_queue->tag_lock);

	free(req_queue->hwq, M_UFSHCI);
	req_queue->hwq = NULL;
	req_queue->num_q = 0;
}

/* Take a task tag for an I/O request. */
int
ufshci_req_mcq_alloc_tag(struct ufshci_req_queue *req_queue, uint8_t *tag)
{
	int bit;

	mtx_lock(&req_queue->tag_lock);
	bit_ffc(req_queue->tag_map, UFSHCI_MCQ_TAGS, &bit);
	if (bit >= 0)
		bit_set(req_queue->tag_map, bit);
	mtx_unlock(&req_queue->tag_lock);

	if (bit < 0)
		return (EBUSY);
	*tag = bit;

	return (0);
}

void
ufshci_req_mcq_free_tag(struct ufshci_req_queue *req_queue, uint8_t tag)
{
	KASSERT(tag >= UFSHCI_MCQ_ENTRIES,
	    ("task tag %u belongs to the admin queue", tag));

	mtx_lock(&req_queue->tag_lock);
	KASSERT(bit_test(req_queue->tag_map, tag),
	    ("task tag %u is already free", tag));
	bit_clear(req_queue->tag_map, tag);
	mtx_unlock(&req_queue->tag_lock);
}

struct ufshci_hw_queue *
ufshci_req_mcq_get_hw_queue(struct ufshci_req_queue *req_queue, uint32_t qid)
{
	KASSERT(qid < req_queue->num_q, ("Invalid queue id"));
	return (&req_queue->hwq[qid]);
}

/*
 * Read the offset of a runtime register bank from the qcfg register at
 * 'reg'. Return 0 unless the bank is dword aligned, starts past the
 * standard registers, and fits in the register window.
 */
static uint32_t
ufshci_req_mcq_read_runtime_offset(struct ufshci_controller *ctrlr,
    uint32_t reg, uint32_t size)
{
	uint32_t off;

	off = ufshci_mmio_read_4_off(ctrlr, reg);
	if ((off & 3) != 0 || off < sizeof(struct ufshci_registers) ||
	    off > rman_get_size(ctrlr->resource) - size)
		return (0);
	return (off);
}

/* Read and check the offset of the runtime bank 'bank'. */
#define UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, qcfg, bank)             \
	ufshci_req_mcq_read_runtime_offset((ctrlr),              \
	    (qcfg) + offsetof(struct ufshci_mcq_qcfg_regs, bank), \
	    sizeof(struct ufshci_mcq_##bank##_regs))

/*
 * Program the runtime offsets on a controller that leaves them to the
 * host. Each queue takes 100h bytes and each bank 40h. Snapdragon X2
 * answers only with the banks in this order.
 */
static void
ufshci_req_mcq_set_runtime_offsets(struct ufshci_controller *ctrlr,
    uint8_t qcfgptr, uint32_t num_q)
{
	uint32_t base, qcfg, qid;

	for (qid = 0; qid < num_q; qid++) {
		qcfg = UFSHCI_MCQ_QCFG(qcfgptr, qid);
		base = ctrlr->mcq_runtime_base + qid * 0x100;

		ufshci_mmio_write_4_off(ctrlr,
		    qcfg + offsetof(struct ufshci_mcq_qcfg_regs, sqdao), base);
		ufshci_mmio_write_4_off(ctrlr,
		    qcfg + offsetof(struct ufshci_mcq_qcfg_regs, sqisao),
		    base + 0x40);
		ufshci_mmio_write_4_off(ctrlr,
		    qcfg + offsetof(struct ufshci_mcq_qcfg_regs, cqdao),
		    base + 0x80);
		ufshci_mmio_write_4_off(ctrlr,
		    qcfg + offsetof(struct ufshci_mcq_qcfg_regs, cqisao),
		    base + 0xc0);
	}
}

/*
 * Set up and check where the queue registers are. The runtime offsets come
 * from the controller or from the device table. Select MCQ in CONFIG.QT
 * first, as the offsets need not be valid before.
 */
int
ufshci_req_mcq_setup_layout(struct ufshci_controller *ctrlr, uint32_t num_q)
{
	uint32_t qcfg, qid;
	uint8_t qcfgptr;

	qcfgptr = UFSHCIV(UFSHCI_MCQCAP_REG_QCFGPTR, ctrlr->mcqcap);

	/*
	 * QCFGPTR counts in units of 200h. A value of 0 or 1 puts the bank
	 * of queue 0 at 0h or 200h, inside the standard registers.
	 */
	if (UFSHCI_MCQ_QCFG(qcfgptr, 0) < sizeof(struct ufshci_registers)) {
		ufshci_printf(ctrlr,
		    "MCQ queue config pointer %u overlaps the standard "
		    "registers\n", qcfgptr);
		return (ENXIO);
	}
	/* The bank of the last queue must end inside the register window. */
	if (UFSHCI_MCQ_QCFG(qcfgptr, num_q - 1) + UFSHCI_MCQ_QCFG_SIZE >
	    rman_get_size(ctrlr->resource)) {
		ufshci_printf(ctrlr,
		    "MCQ queue config pointer %u does not fit the register "
		    "window\n", qcfgptr);
		return (ENXIO);
	}

	/* The queue config registers fit the window, so write the offsets. */
	if (ctrlr->mcq_runtime_base != 0)
		ufshci_req_mcq_set_runtime_offsets(ctrlr, qcfgptr, num_q);

	for (qid = 0; qid < num_q; qid++) {
		qcfg = UFSHCI_MCQ_QCFG(qcfgptr, qid);
		if (UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, qcfg, sqdao) == 0 ||
		    UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, qcfg, sqisao) == 0 ||
		    UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, qcfg, cqdao) == 0 ||
		    UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, qcfg, cqisao) == 0) {
			ufshci_printf(ctrlr,
			    "MCQ queue %u reports bad runtime register "
			    "offsets\n", qid);
			return (ENXIO);
		}
	}

	return (0);
}

/*
 * The SQ and CQ pointer registers hold byte offsets into their ring.
 * A value read from the controller is reduced to a slot in the ring.
 */
static inline uint32_t
ufshci_req_mcq_sq_slot(struct ufshci_hw_queue *hwq, uint32_t off)
{
	return ((off / sizeof(struct ufshci_utp_xfer_req_desc)) %
	    hwq->num_entries);
}

static inline uint32_t
ufshci_req_mcq_sq_off(uint32_t slot)
{
	return (slot * sizeof(struct ufshci_utp_xfer_req_desc));
}

static inline uint32_t
ufshci_req_mcq_cq_slot(struct ufshci_hw_queue *hwq, uint32_t off)
{
	return ((off / sizeof(struct ufshci_completion_queue_entry)) %
	    hwq->num_entries);
}

static inline uint32_t
ufshci_req_mcq_cq_off(uint32_t slot)
{
	return (slot * sizeof(struct ufshci_completion_queue_entry));
}

/*
 * The spec sets no limit on how long a ring takes to stop. Give up
 * after 10 ms, so a stuck controller cannot hold the enable path.
 */
#define UFSHCI_MCQ_RING_OFF_TIMEOUT_US 10000

/*
 * How long an abort waits for each step of the controller. The UFSHCI
 * specification gives no limit. Under heavy writes, the SQ of a Snapdragon
 * X2 took up to about 100 ms to stop.
 */
#define UFSHCI_MCQ_ABORT_TIMEOUT_US    100000

/* How long an abort waits for a late response before the cleanup. */
#define UFSHCI_MCQ_ABORT_SETTLE_US     1000

/*
 * The SQ event the driver enables. The other events report a fetch, a stop
 * or a cleanup, and the driver needs no interrupt for those.
 */
#define UFSHCI_MCQ_SQ_EVENTS UFSHCIM(UFSHCI_SQIS_REG_CDS)

/*
 * Turn off the SQ, then the CQ it points at. A ring may take the
 * controller a while to stop, so the host must poll each enable bit
 * until it reads 0 (UFSHCI 4.1, sections 5.9.4.1 and 5.9.5.1).
 */
static bool
ufshci_req_mcq_disable_rings(struct ufshci_hw_queue *hwq)
{
	int timeout;

	/* Clear SQEN to turn the SQ off. */
	ufshci_hwq_write_4(hwq, qcfg, sqattr, 0);
	for (timeout = UFSHCI_MCQ_RING_OFF_TIMEOUT_US / 10;
	    ufshci_hwq_read_4(hwq, qcfg, sqattr) &
	    UFSHCIM(UFSHCI_SQATTR_REG_SQEN); timeout--) {
		if (timeout == 0)
			return (false);
		DELAY(10);
	}

	/* Clear CQEN to turn the CQ off. */
	ufshci_hwq_write_4(hwq, qcfg, cqattr, 0);
	for (timeout = UFSHCI_MCQ_RING_OFF_TIMEOUT_US / 10;
	    ufshci_hwq_read_4(hwq, qcfg, cqattr) &
	    UFSHCIM(UFSHCI_CQATTR_REG_CQEN); timeout--) {
		if (timeout == 0)
			return (false);
		DELAY(10);
	}

	return (true);
}

static int
ufshci_req_mcq_enable_hwq(struct ufshci_controller *ctrlr,
    struct ufshci_hw_queue *hwq)
{
	uint32_t qid = hwq->id;
	uint32_t sqattr, cqattr, size;
	uint32_t sqdao, sqisao, cqdao, cqisao;
	uint32_t sqtp, cqtp, sq_off, cq_off;
	int error = 0;

	mtx_lock(&hwq->recovery_lock);
	mtx_lock(&hwq->qlock);

	/*
	 * Disable the queues first. The controller registers a queue
	 * when its enable bit rises from zero to one, so a re-enable
	 * must pass through zero to pick up the ring addresses again.
	 */
	if (!ufshci_req_mcq_disable_rings(hwq)) {
		ufshci_printf(ctrlr, "queue %u did not turn off\n", qid);
		error = ENXIO;
		goto out;
	}

	/*
	 * Program the ring addresses and sizes with the rings still off,
	 * so the pointers below are set on rings of their final size.
	 * SIZE is a 0's based value in dword units.
	 */
	ufshci_hwq_write_4(hwq, qcfg, cqlba, hwq->cq_queue_addr & 0xffffffff);
	ufshci_hwq_write_4(hwq, qcfg, cquba, hwq->cq_queue_addr >> 32);
	ufshci_hwq_write_4(hwq, qcfg, sqlba, hwq->req_queue_addr & 0xffffffff);
	ufshci_hwq_write_4(hwq, qcfg, squba, hwq->req_queue_addr >> 32);

	/* Write the CQ size while CQEN stays clear. */
	size = (hwq->num_entries *
	    sizeof(struct ufshci_completion_queue_entry) /
	    sizeof(uint32_t)) - 1;
	cqattr = UFSHCIF(UFSHCI_CQATTR_REG_SIZE, size);
	ufshci_hwq_write_4(hwq, qcfg, cqattr, cqattr);

	/* Write the SQ size and its CQ while SQEN stays clear. */
	size = (hwq->num_entries * sizeof(struct ufshci_utp_xfer_req_desc) /
	    sizeof(uint32_t)) - 1;
	sqattr = UFSHCIF(UFSHCI_SQATTR_REG_CQID, qid) |
	    UFSHCIF(UFSHCI_SQATTR_REG_SIZE, size);
	ufshci_hwq_write_4(hwq, qcfg, sqattr, sqattr);

	/* Look up the runtime registers of this queue. */
	sqdao = UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, hwq->qcfg, sqdao);
	sqisao = UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, hwq->qcfg, sqisao);
	cqdao = UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, hwq->qcfg, cqdao);
	cqisao = UFSHCI_MCQ_RUNTIME_OFFSET(ctrlr, hwq->qcfg, cqisao);
	if (sqdao == 0 || sqisao == 0 || cqdao == 0 || cqisao == 0) {
		/* Zero offsets mark a queue that has no registers to touch. */
		hwq->sqdao = hwq->sqisao = hwq->cqdao = hwq->cqisao = 0;
		ufshci_printf(ctrlr,
		    "queue %u reports bad runtime register offsets\n", qid);
		error = ENXIO;
		goto out;
	}
	hwq->sqdao = sqdao;
	hwq->sqisao = sqisao;
	hwq->cqdao = cqdao;
	hwq->cqisao = cqisao;

	/* Clear stale SQ events and enable them. */
	ufshci_hwq_write_4(hwq, sqisao, sqis, UFSHCI_MCQ_SQ_EVENTS);
	ufshci_hwq_write_4(hwq, sqisao, sqie, UFSHCI_MCQ_SQ_EVENTS);

	/* Clear a stale completion interrupt and enable it. */
	ufshci_hwq_write_4(hwq, cqisao, cqis, UFSHCIM(UFSHCI_CQIS_REG_TEPS));
	ufshci_hwq_write_4(hwq, cqisao, cqie, UFSHCIM(UFSHCI_CQIE_REG_TEPE));

	/*
	 * The ring pointers have implementation specific values after a
	 * reset, and a ring that comes up with head != tail holds entries.
	 * SQHP is writable only while the SQ is off, so move each head onto
	 * its tail now. A tail is written only to align it, because QEMU
	 * cannot take an SQ tail write while the SQ is off.
	 */
	cqtp = ufshci_hwq_read_4(hwq, cqdao, cqtp);
	cq_off = ufshci_req_mcq_cq_off(ufshci_req_mcq_cq_slot(hwq, cqtp));
	if (cq_off != cqtp)
		ufshci_hwq_write_4(hwq, cqdao, cqtp, cq_off);
	ufshci_hwq_write_4(hwq, cqdao, cqhp, cq_off);

	sqtp = ufshci_hwq_read_4(hwq, sqdao, sqtp);
	sq_off = ufshci_req_mcq_sq_off(ufshci_req_mcq_sq_slot(hwq, sqtp));
	if (sq_off != sqtp)
		ufshci_hwq_write_4(hwq, sqdao, sqtp, sq_off);
	ufshci_hwq_write_4(hwq, sqdao, sqhp, sq_off);

	/*
	 * Enable the queues. The CQ must exist before the SQ that
	 * points at it.
	 */
	ufshci_hwq_write_4(hwq, qcfg, cqattr,
	    cqattr | UFSHCIM(UFSHCI_CQATTR_REG_CQEN));
	ufshci_hwq_write_4(hwq, qcfg, sqattr,
	    sqattr | UFSHCIM(UFSHCI_SQATTR_REG_SQEN));

	/* The queues must report themselves as enabled. */
	if (!(ufshci_hwq_read_4(hwq, qcfg, cqattr) &
		UFSHCIM(UFSHCI_CQATTR_REG_CQEN)) ||
	    !(ufshci_hwq_read_4(hwq, qcfg, sqattr) &
		UFSHCIM(UFSHCI_SQATTR_REG_SQEN))) {
		ufshci_printf(ctrlr, "queue %u did not come up\n", qid);
		error = ENXIO;
		goto out;
	}

	/*
	 * QEMU ignores SQHP writes and takes SQTP only once the SQ is on, so
	 * move the tail onto the head here. Skip a write that changes nothing,
	 * because it resets a Snapdragon X2 machine.
	 */
	hwq->sq_head = hwq->sq_tail =
	    ufshci_req_mcq_sq_slot(hwq, ufshci_hwq_read_4(hwq, sqdao, sqhp));
	sq_off = ufshci_req_mcq_sq_off(hwq->sq_tail);
	if (ufshci_hwq_read_4(hwq, sqdao, sqtp) != sq_off)
		ufshci_hwq_write_4(hwq, sqdao, sqtp, sq_off);

	/* Move CQHP onto CQTP so the CQ starts empty. */
	hwq->cq_head =
	    ufshci_req_mcq_cq_slot(hwq, ufshci_hwq_read_4(hwq, cqdao, cqtp));
	ufshci_hwq_write_4(hwq, cqdao, cqhp,
	    ufshci_req_mcq_cq_off(hwq->cq_head));

	KASSERT(!ctrlr->is_failed, ("Enabling a failed hwq\n"));

	/* The queue is up and takes requests again. */
	hwq->num_aborts = 0;
	hwq->recovery_state = RECOVERY_NONE;

out:
	mtx_unlock(&hwq->qlock);
	mtx_unlock(&hwq->recovery_lock);
	return (error);
}

int
ufshci_req_mcq_enable(struct ufshci_controller *ctrlr,
    struct ufshci_req_queue *req_queue)
{
	uint32_t config, mcqconfig;
	uint32_t max_active_cmds, qid;
	int error;

	/* Select the MCQ queue type. */
	config = ufshci_mmio_read_4(ctrlr, config);
	config |= UFSHCIM(UFSHCI_CONFIG_REG_QT);
	ufshci_mmio_write_4(ctrlr, config, config);

	/*
	 * Let the device hold as many active commands as the
	 * controller supports. Both fields are 0's based values.
	 */
	max_active_cmds = UFSHCIV(UFSHCI_CAP_REG_NUTRS, ctrlr->cap) + 1;
	mcqconfig = ufshci_mmio_read_4(ctrlr, mcqconfig);
	mcqconfig &= ~UFSHCIM(UFSHCI_MCQCONFIG_REG_MAC);
	mcqconfig |= UFSHCIF(UFSHCI_MCQCONFIG_REG_MAC, max_active_cmds - 1);
	ufshci_mmio_write_4(ctrlr, mcqconfig, mcqconfig);

	/* A bad layout would send the bank writes to other registers. */
	error = ufshci_req_mcq_setup_layout(ctrlr, req_queue->num_q);
	if (error != 0)
		goto fail;

	for (qid = 0; qid < req_queue->num_q; qid++) {
		error = ufshci_req_mcq_enable_hwq(ctrlr, &req_queue->hwq[qid]);
		if (error != 0) {
			/*
			 * Put the queues that already came up back into
			 * recovery. Every reader of recovery_state, such as
			 * the watchdog, then treats them as down.
			 */
			while (qid-- > 0) {
				mtx_lock(&req_queue->hwq[qid].recovery_lock);
				req_queue->hwq[qid].recovery_state =
				    RECOVERY_WAITING;
				mtx_unlock(&req_queue->hwq[qid].recovery_lock);
			}
			goto fail;
		}
	}

	/*
	 * Every queue is back, so return the requests that the disable path
	 * claimed. After a failed enable, the failure path has them.
	 */
	for (qid = 0; qid < req_queue->num_q; qid++)
		ufshci_req_queue_complete_aborted_hwq(&req_queue->hwq[qid]);

	return (0);

fail:
	/* Without the single doorbell, the tunable cannot help. */
	if (ctrlr->is_single_db_supported)
		ufshci_printf(ctrlr, "MCQ setup failed, set "
		    "hw.ufshci.use_mcq=0 to use the single doorbell mode\n");
	else
		ufshci_printf(ctrlr, "MCQ setup failed\n");
	return (error);
}

int
ufshci_req_mcq_reserve_slot(struct ufshci_hw_queue *hwq,
    struct ufshci_tracker **tr, bool admin __unused)
{
	mtx_assert(&hwq->qlock, MA_OWNED);

	/* There are fewer trackers than SQ entries, so the SQ never fills. */
	*tr = TAILQ_FIRST(&hwq->free_tr);
	if (*tr == NULL)
		return (EBUSY);
	(*tr)->hwq = hwq;

	return (0);
}

void
ufshci_req_mcq_ring_doorbell(struct ufshci_controller *ctrlr,
    struct ufshci_tracker *tr)
{
	struct ufshci_hw_queue *hwq = tr->hwq;

	mtx_assert(&hwq->qlock, MA_OWNED);

	/* Moving SQTP past the new entry tells the controller to fetch it. */
	hwq->sq_tail = (hwq->sq_tail + 1) % hwq->num_entries;
	ufshci_hwq_write_4(hwq, sqdao, sqtp,
	    ufshci_req_mcq_sq_off(hwq->sq_tail));

	hwq->num_cmds++;
}

/*
 * Map a completion queue entry back to its tracker through the
 * physical address of the UTP command descriptor.
 */
static struct ufshci_tracker *
ufshci_req_mcq_cqe_to_tracker(struct ufshci_hw_queue *hwq,
    struct ufshci_completion_queue_entry *cqe)
{
	bus_addr_t ucd_addr;
	uint32_t i;

	ucd_addr = cqe->utp_cmd_desc_base_addr &
	    UFSHCI_CQE_UCD_BASE_ADDR_MASK;

	for (i = 0; i < hwq->num_trackers; i++) {
		if (hwq->ucd_bus_addr[i] == ucd_addr)
			return (hwq->act_tr[i]);
	}

	return (NULL);
}

/*
 * Read the CQ tail slot. A controller that dropped off the bus reads as
 * all ones. Taking that as a slot would complete live requests from old
 * entries, so report an empty ring and leave them to the watchdog.
 */
static uint32_t
ufshci_req_mcq_read_cq_tail(struct ufshci_hw_queue *hwq)
{
	uint32_t cqtp;

	cqtp = ufshci_hwq_read_4(hwq, cqdao, cqtp);
	if (cqtp >= ufshci_req_mcq_cq_off(hwq->num_entries)) {
		ufshci_printf(hwq->ctrlr,
		    "queue %u reports a bad CQ tail 0x%x\n", hwq->id, cqtp);
		return (hwq->cq_head);
	}

	/*
	 * Sync after the read, so the entries up to the tail and the
	 * responses of their requests are visible.
	 */
	bus_dmamap_sync(hwq->dma_tag_queue, hwq->queuemem_map,
	    BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE);
	bus_dmamap_sync(hwq->dma_tag_ucd, hwq->ucdmem_map,
	    BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE);

	return (ufshci_req_mcq_cq_slot(hwq, cqtp));
}

bool
ufshci_req_mcq_process_cpl(struct ufshci_hw_queue *hwq)
{
	struct ufshci_controller *ctrlr = hwq->ctrlr;
	struct ufshci_completion_queue_entry *cqe;
	struct ufshci_tracker *tr;
	struct ufshci_tracker *done_tr[UFSHCI_MCQ_ENTRIES];
	uint32_t cq_tail, ndone, i;
	bool completed;

	mtx_assert(&hwq->recovery_lock, MA_OWNED);

	hwq->num_intr_handler_calls++;

	/*
	 * A queue that never came up has no register offsets. Offset
	 * zero names the capability register, so touching it here
	 * would write to a read-only register.
	 */
	if (hwq->cqisao == 0)
		return (false);

	/*
	 * Clear the interrupt status first, so a completion that arrives
	 * during the scan raises it again. A queue in recovery needs this
	 * too, or its status would raise the interrupt again at once.
	 */
	ufshci_hwq_write_4(hwq, cqisao, cqis, UFSHCIM(UFSHCI_CQIS_REG_TEPS));

	/* The ring pointers are meaningless while the queue is down. */
	if (hwq->recovery_state != RECOVERY_NONE)
		return (false);

	cq_tail = ufshci_req_mcq_read_cq_tail(hwq);

	/*
	 * Claim the slots first, and complete them after the entries went
	 * back to the controller. A freed tracker can complete again at once,
	 * and the ring must have room for that entry.
	 */
	ndone = 0;
	while (hwq->cq_head != cq_tail) {
		cqe = &hwq->cqe[hwq->cq_head];
		tr = ufshci_req_mcq_cqe_to_tracker(hwq, cqe);
		hwq->cq_head = (hwq->cq_head + 1) % hwq->num_entries;

		if (tr == NULL) {
			ufshci_printf(ctrlr,
			    "queue %u completed an unknown descriptor "
			    "address\n", hwq->id);
			continue;
		}

		/*
		 * Claim the slot under the lock. The failure and reset
		 * paths complete scheduled slots too.
		 */
		mtx_lock(&hwq->qlock);
		completed = tr->slot_state == UFSHCI_SLOT_STATE_SCHEDULED;
		/* Without an abort, the device still runs the request. */
		if (cqe->overall_command_status == UFSHCI_DESC_ABORTED &&
		    !tr->abort_pending)
			completed = false;
		if (completed)
			tr->slot_state = UFSHCI_SLOT_STATE_COMPLETING;
		mtx_unlock(&hwq->qlock);

		if (completed) {
			/* The entry goes back below, so read it now. */
			tr->ocs = cqe->overall_command_status;
			/* The SIM requeues ABORTED for free. Take a retry. */
			if (tr->ocs == UFSHCI_DESC_ABORTED) {
				tr->ocs = UFSHCI_DESC_INVALID;
				ufshci_printf(ctrlr, "aborted task %u\n",
				    tr->task_tag);
			}
			KASSERT(ndone < nitems(done_tr),
			    ("more completions than trackers"));
			done_tr[ndone++] = tr;
		}
	}

	/* Hand the consumed entries back to the controller. */
	ufshci_hwq_write_4(hwq, cqdao, cqhp,
	    ufshci_req_mcq_cq_off(hwq->cq_head));

	for (i = 0; i < ndone; i++)
		ufshci_req_queue_complete_tracker(done_tr[i],
		    /*print_error*/ true);

	return (ndone != 0);
}

/* Report the SQ events and clear them. They complete no request. */
void
ufshci_req_mcq_clear_sq_events(struct ufshci_req_queue *req_queue)
{
	struct ufshci_hw_queue *hwq;
	uint32_t qid, sqis;

	for (qid = 0; qid < req_queue->num_q; qid++) {
		hwq = &req_queue->hwq[qid];

		/* A queue that never came up has no register offsets. */
		if (hwq->sqisao == 0)
			continue;

		/* SQIS also shows the events that are not enabled. */
		sqis = ufshci_hwq_read_4(hwq, sqisao, sqis) &
		    UFSHCI_MCQ_SQ_EVENTS;
		if (sqis == 0)
			continue;

		ufshci_printf(hwq->ctrlr,
		    "queue %u submission queue event 0x%x\n", hwq->id, sqis);
		ufshci_hwq_write_4(hwq, sqisao, sqis, sqis);
	}
}

/* Send a run time command to the SQ, and wait for the status it sets. */
static bool
ufshci_req_mcq_sq_cmd(struct ufshci_hw_queue *hwq, uint32_t cmd,
    uint32_t mask, uint32_t status)
{
	int timeout;

	ufshci_hwq_write_4(hwq, sqdao, sqrtc, cmd);
	for (timeout = UFSHCI_MCQ_ABORT_TIMEOUT_US / 10; timeout > 0;
	    timeout--) {
		if ((ufshci_hwq_read_4(hwq, sqdao, sqrts) & mask) == status)
			return (true);
		DELAY(10);
	}

	return (false);
}

/* Process completions until the request is done or the time is up. */
static bool
ufshci_req_mcq_wait_done(struct ufshci_tracker *tr, int timeout_us)
{
	struct ufshci_hw_queue *hwq = tr->hwq;
	bool scheduled;

	for (; timeout_us > 0; timeout_us -= 100) {
		ufshci_req_mcq_process_cpl(hwq);

		mtx_lock(&hwq->qlock);
		scheduled = tr->slot_state == UFSHCI_SLOT_STATE_SCHEDULED;
		mtx_unlock(&hwq->qlock);
		if (!scheduled)
			return (true);
		DELAY(100);
	}

	return (false);
}

/*
 * Stop the SQ before the abort of a request goes to the device, as the
 * UFSHCI specification asks. Return false if the request cannot be aborted.
 * The caller then resets the controller.
 */
bool
ufshci_req_mcq_start_abort(struct ufshci_tracker *tr)
{
	struct ufshci_hw_queue *hwq = tr->hwq;
	const uint32_t stop = UFSHCIM(UFSHCI_SQRTC_REG_STOP);
	const uint32_t stopped = UFSHCIM(UFSHCI_SQRTS_REG_STS);

	mtx_assert(&hwq->recovery_lock, MA_OWNED);

	/* Abort Task works on SCSI commands only. */
	if (hwq->id == UFSHCI_MCQ_ADMIN_Q)
		return (false);

	/* Another abort may have stopped the SQ already. */
	if (hwq->num_aborts == 0 &&
	    !ufshci_req_mcq_sq_cmd(hwq, stop, stopped, stopped))
		return (false);

	hwq->num_aborts++;
	return (true);
}

/*
 * The device answered the abort. Make the controller drop the request too.
 * It then posts a CQ entry, and only that entry completes the request. If
 * none comes, the caller resets the controller.
 */
void
ufshci_req_mcq_finish_abort(struct ufshci_tracker *tr, bool aborted)
{
	struct ufshci_hw_queue *hwq = tr->hwq;
	const struct ufshci_upiu_header *header =
	    (const struct ufshci_upiu_header *)tr->ucd->command_upiu;
	const uint32_t stop = UFSHCIM(UFSHCI_SQRTC_REG_STOP);
	const uint32_t cleanup = UFSHCIM(UFSHCI_SQRTC_REG_ICU);
	const uint32_t stopped = UFSHCIM(UFSHCI_SQRTS_REG_STS);
	const uint32_t cleaned = UFSHCIM(UFSHCI_SQRTS_REG_CUS);

	mtx_lock(&hwq->recovery_lock);

	/* A reset takes the request, and starts the SQ again. */
	if (hwq->recovery_state != RECOVERY_NONE)
		goto out;

	/*
	 * The response may still be on its way. A cleanup at that moment made
	 * a Snapdragon X2 drop another request, so wait for it first.
	 */
	if (aborted &&
	    !ufshci_req_mcq_wait_done(tr, UFSHCI_MCQ_ABORT_SETTLE_US)) {
		ufshci_hwq_write_4(hwq, sqdao, sqcti,
		    UFSHCIF(UFSHCI_SQCTI_REG_LUN, header->lun) |
		    UFSHCIF(UFSHCI_SQCTI_REG_TASKTAG, tr->task_tag));
		ufshci_req_mcq_sq_cmd(hwq, stop | cleanup, cleaned, cleaned);
	}

	/* The last abort starts the SQ again. A reset clears the count. */
	if (hwq->num_aborts != 0 && --hwq->num_aborts == 0)
		ufshci_req_mcq_sq_cmd(hwq, 0, stopped, 0);

	/* Wait for the CQ entry. */
	ufshci_req_mcq_wait_done(tr, UFSHCI_MCQ_ABORT_TIMEOUT_US);

out:
	mtx_unlock(&hwq->recovery_lock);
}

void
ufshci_req_mcq_clear_cpl_ntf(struct ufshci_controller *ctrlr,
    struct ufshci_tracker *tr)
{
	/*
	 * NOP
	 * MCQ has no completion notification register. The CQ head
	 * pointer update in the completion scan takes its place.
	 */
}

void
ufshci_req_mcq_disable(struct ufshci_controller *ctrlr,
    struct ufshci_req_queue *req_queue)
{
	struct ufshci_hw_queue *hwq;
	struct ufshci_tracker *tr, *tr_temp;
	uint32_t qid;

	for (qid = 0; qid < req_queue->num_q; qid++) {
		hwq = &req_queue->hwq[qid];

		mtx_lock(&hwq->recovery_lock);
		mtx_lock(&hwq->qlock);

		/*
		 * Mark the queue down, and keep the watchdog from timing out
		 * its requests during the reset.
		 */
		hwq->recovery_state = RECOVERY_WAITING;
		TAILQ_FOREACH_SAFE(tr, &hwq->outstanding_tr, tailq, tr_temp) {
			tr->deadline = SBT_MAX;

			/*
			 * A failed controller never enables the queues
			 * again, so the failure path owns the requests.
			 */
			if (ctrlr->is_failed)
				continue;

			/*
			 * The rings restart from a clean state, so this
			 * request's completion never comes.
			 */
			if (tr->slot_state == UFSHCI_SLOT_STATE_SCHEDULED)
				tr->slot_state =
				    UFSHCI_SLOT_STATE_NEED_ERROR_HANDLING;
		}

		mtx_unlock(&hwq->qlock);
		mtx_unlock(&hwq->recovery_lock);
	}
}
