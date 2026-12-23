/*-
 * Copyright (c) 2025, Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/proc.h>
#include <sys/smp.h>

#include <vm/vm.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "ufshci_private.h"

static int ufshci_pci_probe(device_t);
static int ufshci_pci_attach(device_t);
static int ufshci_pci_detach(device_t);
static int ufshci_pci_suspend(device_t);
static int ufshci_pci_resume(device_t);

static int ufshci_pci_setup_interrupts(struct ufshci_controller *ctrlr,
    bool force_intx);

static device_method_t ufshci_pci_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe, ufshci_pci_probe),
	DEVMETHOD(device_attach, ufshci_pci_attach),
	DEVMETHOD(device_detach, ufshci_pci_detach),
	DEVMETHOD(device_suspend, ufshci_pci_suspend),
	DEVMETHOD(device_resume, ufshci_pci_resume), DEVMETHOD_END
};

static driver_t ufshci_pci_driver = {
	"ufshci",
	ufshci_pci_methods,
	sizeof(struct ufshci_controller),
};

DRIVER_MODULE(ufshci, pci, ufshci_pci_driver, 0, 0);

static struct _pcsid {
	uint32_t devid;
	const char *desc;
	uint32_t ref_clk;
	uint32_t hs_series;
	uint32_t quirks;
} pci_ids[] = { { 0x131b36, "QEMU UFS Host Controller", UFSHCI_REF_CLK_19_2MHz,
		    UFSHCI_HS_SERIES_B,
		    UFSHCI_QUIRK_IGNORE_UIC_POWER_MODE |
			UFSHCI_QUIRK_NOT_SUPPORT_ABORT_TASK |
			UFSHCI_QUIRK_SKIP_WELL_KNOWN_LUNS },
	{ 0x98fa8086, "Intel Lakefield UFS Host Controller",
	    UFSHCI_REF_CLK_19_2MHz, UFSHCI_HS_SERIES_B,
	    UFSHCI_QUIRK_LONG_PEER_PA_TACTIVATE |
		UFSHCI_QUIRK_WAIT_AFTER_POWER_MODE_CHANGE |
		UFSHCI_QUIRK_CHANGE_LANE_AND_GEAR_SEPARATELY |
		UFSHCI_QUIRK_BROKEN_AUTO_HIBERNATE },
	{ 0x54ff8086, "Intel Alder Lake-N UFS Host Controller",
	    UFSHCI_REF_CLK_19_2MHz, UFSHCI_HS_SERIES_B,
	    UFSHCI_QUIRK_BROKEN_AUTO_HIBERNATE },
	{ 0x00000000, NULL, 0, 0, 0 } };

static int
ufshci_pci_probe(device_t device)
{
	struct ufshci_controller *ctrlr = device_get_softc(device);
	uint32_t devid = pci_get_devid(device);
	struct _pcsid *ep = pci_ids;

	while (ep->devid && ep->devid != devid)
		++ep;

	if (ep->devid) {
		ctrlr->quirks = ep->quirks;
		ctrlr->ref_clk = ep->ref_clk;
		ctrlr->hs_series = ep->hs_series;
	}

	if (ep->desc) {
		device_set_desc(device, ep->desc);
		return (BUS_PROBE_DEFAULT);
	}

	return (ENXIO);
}

/*
 * Allocate the BARs of the MSI-X table and PBA that are not BAR 0. The
 * caller releases them on failure.
 */
static int
ufshci_pci_allocate_msix_bars(struct ufshci_controller *ctrlr)
{
	device_t dev = ctrlr->dev;

	ctrlr->msix_table_resource_id = pci_msix_table_bar(dev);
	ctrlr->msix_pba_resource_id = pci_msix_pba_bar(dev);

	if (ctrlr->msix_table_resource_id != ctrlr->resource_id) {
		ctrlr->msix_table_resource = bus_alloc_resource_any(dev,
		    SYS_RES_MEMORY, &ctrlr->msix_table_resource_id, 0);
		if (ctrlr->msix_table_resource == NULL)
			return (ENOMEM);
	}

	if (ctrlr->msix_pba_resource_id != ctrlr->resource_id &&
	    ctrlr->msix_pba_resource_id != ctrlr->msix_table_resource_id) {
		ctrlr->msix_pba_resource = bus_alloc_resource_any(dev,
		    SYS_RES_MEMORY, &ctrlr->msix_pba_resource_id, 0);
		if (ctrlr->msix_pba_resource == NULL)
			return (ENOMEM);
	}

	return (0);
}

static int
ufshci_pci_activate_msix_bars(struct ufshci_controller *ctrlr)
{
	int error;

	if (ctrlr->msix_table_resource != NULL) {
		error = bus_activate_resource(ctrlr->dev,
		    ctrlr->msix_table_resource);
		if (error != 0)
			return (error);
	}

	if (ctrlr->msix_pba_resource != NULL) {
		error = bus_activate_resource(ctrlr->dev,
		    ctrlr->msix_pba_resource);
		if (error != 0)
			return (error);
	}

	return (0);
}

static void
ufshci_pci_release_msix_bars(struct ufshci_controller *ctrlr)
{
	if (ctrlr->msix_pba_resource != NULL) {
		bus_release_resource(ctrlr->dev, SYS_RES_MEMORY,
		    ctrlr->msix_pba_resource_id, ctrlr->msix_pba_resource);
		ctrlr->msix_pba_resource = NULL;
	}

	if (ctrlr->msix_table_resource != NULL) {
		bus_release_resource(ctrlr->dev, SYS_RES_MEMORY,
		    ctrlr->msix_table_resource_id, ctrlr->msix_table_resource);
		ctrlr->msix_table_resource = NULL;
	}
}

static int
ufshci_pci_allocate_bars(struct ufshci_controller *ctrlr, bool force_intx)
{
	int error, msix_error = 0;

	/*
	 * Activating one BAR enables memory decoding for all of them. Give
	 * each BAR its address first, so RF_ACTIVE is not used here.
	 */
	ctrlr->resource_id = PCIR_BAR(0);
	ctrlr->resource = bus_alloc_resource_any(ctrlr->dev, SYS_RES_MEMORY,
	    &ctrlr->resource_id, 0);

	if (ctrlr->resource == NULL) {
		ufshci_printf(ctrlr, "unable to allocate pci resource\n");
		return (ENOMEM);
	}

	if (!force_intx && pci_msix_count(ctrlr->dev) > 0)
		msix_error = ufshci_pci_allocate_msix_bars(ctrlr);

	error = bus_activate_resource(ctrlr->dev, ctrlr->resource);
	if (error != 0) {
		ufshci_printf(ctrlr, "unable to activate pci resource\n");
		return (error);
	}

	if (msix_error == 0)
		msix_error = ufshci_pci_activate_msix_bars(ctrlr);
	if (msix_error != 0) {
		/* pci_alloc_msix() now fails, and the driver tries MSI. */
		ufshci_printf(ctrlr, "unable to map the MSI-X BARs\n");
		ufshci_pci_release_msix_bars(ctrlr);
	}

	ctrlr->bus_tag = rman_get_bustag(ctrlr->resource);
	ctrlr->bus_handle = rman_get_bushandle(ctrlr->resource);
	ctrlr->regs = (struct ufshci_registers *)ctrlr->bus_handle;

	return (0);
}

static void
ufshci_pci_release_msi(struct ufshci_controller *ctrlr)
{
	if (ctrlr->msi_count > 0) {
		pci_release_msi(ctrlr->dev);
		ctrlr->msi_count = 0;
	}

	/* pci(4) can access the MSI-X table until the vector is gone. */
	ufshci_pci_release_msix_bars(ctrlr);
}

static int
ufshci_pci_attach(device_t dev)
{
	struct ufshci_controller *ctrlr = device_get_softc(dev);
	int force_intx = 0;
	int status;

	TUNABLE_INT_FETCH("hw.ufshci.force_intx", &force_intx);

	ctrlr->dev = dev;
	status = ufshci_pci_allocate_bars(ctrlr, force_intx != 0);
	if (status != 0)
		goto bad;
	pci_enable_busmaster(dev);
	status = ufshci_pci_setup_interrupts(ctrlr, force_intx != 0);
	if (status != 0)
		goto bad;

	/* When this fails, it has released the interrupt and BAR 0. */
	status = ufshci_attach(dev);
	if (status != 0)
		ufshci_pci_release_msi(ctrlr);

	return (status);
bad:
	if (ctrlr->tag)
		bus_teardown_intr(dev, ctrlr->res, ctrlr->tag);

	if (ctrlr->res)
		bus_release_resource(dev, SYS_RES_IRQ, rman_get_rid(ctrlr->res),
		    ctrlr->res);

	ufshci_pci_release_msi(ctrlr);

	if (ctrlr->resource != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, ctrlr->resource_id,
		    ctrlr->resource);
	}

	return (status);
}

static int
ufshci_pci_detach(device_t dev)
{
	struct ufshci_controller *ctrlr = device_get_softc(dev);
	int error;

	error = ufshci_detach(dev);
	ufshci_pci_release_msi(ctrlr);
	pci_disable_busmaster(dev);
	return (error);
}

static int
ufshci_pci_setup_shared(struct ufshci_controller *ctrlr, int rid)
{
	int error;

	ctrlr->rid = rid;
	ctrlr->res = bus_alloc_resource_any(ctrlr->dev, SYS_RES_IRQ,
	    &ctrlr->rid, RF_SHAREABLE | RF_ACTIVE);
	if (ctrlr->res == NULL) {
		ufshci_printf(ctrlr, "unable to allocate shared interrupt\n");
		return (ENOMEM);
	}

	error = bus_setup_intr(ctrlr->dev, ctrlr->res,
	    INTR_TYPE_MISC | INTR_MPSAFE, NULL, ufshci_ctrlr_shared_handler,
	    ctrlr, &ctrlr->tag);
	if (error) {
		ufshci_printf(ctrlr, "unable to setup shared interrupt\n");
		return (error);
	}

	return (0);
}

static int
ufshci_pci_setup_interrupts(struct ufshci_controller *ctrlr, bool force_intx)
{
	device_t dev = ctrlr->dev;
	int num_io_queues, per_cpu_io_queues, min_cpus_per_ioq;

	/*
	 * Compute the I/O queue count this machine wants from the CPU
	 * topology. The controller construct code bounds it by what
	 * the controller and the queue mode support.
	 */
	num_io_queues = mp_ncpus;

	TUNABLE_INT_FETCH("hw.ufshci.num_io_queues", &num_io_queues);
	if (num_io_queues < 1 || num_io_queues > mp_ncpus)
		num_io_queues = mp_ncpus;

	per_cpu_io_queues = 1;
	TUNABLE_INT_FETCH("hw.ufshci.per_cpu_io_queues", &per_cpu_io_queues);
	if (per_cpu_io_queues == 0)
		num_io_queues = 1;

	min_cpus_per_ioq = smp_threads_per_core;
	TUNABLE_INT_FETCH("hw.ufshci.min_cpus_per_ioq", &min_cpus_per_ioq);
	if (min_cpus_per_ioq > 1) {
		num_io_queues = min(num_io_queues,
		    max(1, mp_ncpus / min_cpus_per_ioq));
	}

	if (num_io_queues > vm_ndomains)
		num_io_queues -= num_io_queues % vm_ndomains;
	ctrlr->num_io_queues = num_io_queues;

	if (force_intx)
		goto intx;

	if (pci_msix_count(dev) == 0)
		goto msi;

	/*
	 * The driver has a single interrupt handler that serves every
	 * queue. Allocate one MSI-X vector and route it there. Ask for
	 * more vectors once per-queue handlers exist.
	 */
	ctrlr->msi_count = 1;
	if (pci_alloc_msix(dev, &ctrlr->msi_count) != 0) {
		ufshci_printf(ctrlr, "unable to allocate MSI-X\n");
		ctrlr->msi_count = 0;
		ufshci_pci_release_msix_bars(ctrlr);
		goto msi;
	}
	return (ufshci_pci_setup_shared(ctrlr, 1));

msi:
	/* Try a single MSI. Fall back to INTx if that fails. */
	ctrlr->msi_count = min(pci_msi_count(dev), 1);
	if (ctrlr->msi_count > 0) {
		if (pci_alloc_msi(dev, &ctrlr->msi_count) != 0) {
			ufshci_printf(ctrlr, "unable to allocate MSI\n");
			ctrlr->msi_count = 0;
		}
	}

intx:
	return (ufshci_pci_setup_shared(ctrlr, ctrlr->msi_count > 0 ? 1 : 0));
}

static int
ufshci_pci_suspend(device_t dev)
{
	struct ufshci_controller *ctrlr = device_get_softc(dev);

	/* Currently, PCI-based ufshci only supports POWER_STYPE_STANDBY */
	return (ufshci_ctrlr_suspend(ctrlr, POWER_STYPE_STANDBY));
}

static int
ufshci_pci_resume(device_t dev)
{
	struct ufshci_controller *ctrlr = device_get_softc(dev);

	return (ufshci_ctrlr_resume(ctrlr, POWER_STYPE_AWAKE));
}
