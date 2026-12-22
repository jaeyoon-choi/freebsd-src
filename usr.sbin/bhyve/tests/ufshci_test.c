/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Tests of the ufshci device model.  They use the register offsets and bits of
 * the standard as numbers, without the names in ufshci_reg.h.  The model uses
 * this header, so the tests can also find a mistake in it.  The structures and
 * codes in ufshci.h are shared with the model, so a wrong value there can stay
 * hidden.
 */

#include <sys/param.h>
#include <sys/endian.h>

#include <atf-c.h>
#include <pthread.h>
#include <pthread_np.h>
#include <string.h>
#include <time.h>

#include "ufshci_test_env.h"

ATF_TC_WITHOUT_HEAD(pci_identity);
ATF_TC_BODY(pci_identity, tc)
{
	struct pci_devinst *pi;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	pi = t->pi;

	ATF_CHECK_EQ(0xFB5D, pci_get_cfgdata16(pi, PCIR_VENDOR));
	ATF_CHECK_EQ(0x0F50, pci_get_cfgdata16(pi, PCIR_DEVICE));
	ATF_CHECK_EQ(0x01, pci_get_cfgdata8(pi, PCIR_CLASS));
	ATF_CHECK_EQ(0x09, pci_get_cfgdata8(pi, PCIR_SUBCLASS));
	ATF_CHECK_EQ(0x01, pci_get_cfgdata8(pi, PCIR_PROGIF));
	ATF_CHECK_EQ(65536, t_bar_size(t, 0));
	ATF_CHECK_EQ(PCIBAR_MEM64, pi->pi_bar[0].type);
	ATF_CHECK_EQ(4, pci_msix_table_bar(pi));
	ATF_CHECK_EQ(1, pi->pi_msix.table_count);
	ATF_CHECK_EQ(1, pi->pi_msi.maxmsgnum);
	ATF_CHECK_EQ(1, pci_get_cfgdata8(pi, PCIR_INTPIN));
}

ATF_TC_WITHOUT_HEAD(reg_reset_values);
ATF_TC_BODY(reg_reset_values, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);

	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));	/* CAP */
	ATF_CHECK_EQ(0, t_rd(t, 0x04));			/* MCQCAP */
	ATF_CHECK_EQ(0x00000410, t_rd(t, 0x08));	/* VER 4.1 */
	ATF_CHECK_EQ(0, t_rd(t, 0x20));			/* IS */
	ATF_CHECK_EQ(0, t_rd(t, 0x30));			/* HCS */
	ATF_CHECK_EQ(0, t_rd(t, 0x34));			/* HCE */
}

/* The model supports only 4-byte aligned accesses. */
ATF_TC_WITHOUT_HEAD(reg_access_size);
ATF_TC_BODY(reg_access_size, tc)
{
	struct pci_devinst *pi;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	pi = t->pi;

	pi->pi_d->pe_barwrite(pi, 0, 0x18, 2, 0xffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x18));			/* AHIT unchanged */
	ATF_CHECK_EQ(0, pi->pi_d->pe_barread(pi, 0, 0x08, 2));
	ATF_CHECK_EQ(0, pi->pi_d->pe_barread(pi, 0, 0x02, 4));	/* in CAP */
	/* 1Ah is in the same dword slot as AHIT. */
	pi->pi_d->pe_barwrite(pi, 0, 0x1a, 4, 0xffffffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x18));

	t_wr(t, 0x18, 0x1c01);
	ATF_CHECK_EQ(0x1c01, t_rd(t, 0x18));
}

ATF_TC_WITHOUT_HEAD(reg_read_only);
ATF_TC_BODY(reg_read_only, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);

	t_wr(t, 0x00, 0);
	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));
	t_wr(t, 0x300, 0xffffffff);
	ATF_CHECK_EQ(0x4, t_rd(t, 0x300));		/* 2DWPRDTEN */
	t_wr(t, 0x18, 0xffffffff);
	ATF_CHECK_EQ(0x1fff, t_rd(t, 0x18));		/* AHIT */
}

ATF_TC_WITHOUT_HEAD(pcireg_override);
ATF_TC_BODY(pcireg_override, tc)
{
	struct tctx *t;

	t = t_new("pcireg.vendor=0x144d,pcireg.device=0xc00c");
	ATF_REQUIRE(t != NULL);

	ATF_CHECK_EQ(0x144d, pci_get_cfgdata16(t->pi, PCIR_VENDOR));
	ATF_CHECK_EQ(0xc00c, pci_get_cfgdata16(t->pi, PCIR_DEVICE));
}

/* UFSHCI 5.3.4, 5.3.5 and 7.1.1 */
ATF_TC_WITHOUT_HEAD(hce_enable);
ATF_TC_BODY(hce_enable, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);

	/* No UIC command is taken while the controller is disabled. */
	t_wr(t, 0x90, 0x16);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x30));

	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	ATF_CHECK_EQ(0x8, t_rd(t, 0x30));		/* UCRDY */

	t_wr(t, 0x24, 0xffffffff);
	ATF_CHECK_EQ(0x003f1fff, t_rd(t, 0x24));	/* reserved bits */
	t_wr(t, 0x24, 1u << 10);
	t_wr(t, 0x18, 0x1c01);
	t_wr(t, 0x90, 0x16);
	/* Writing 1 again has no effect. */
	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x24));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	ATF_CHECK_EQ(0, t_rd(t, 0x30));
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x24));
	ATF_CHECK_EQ(0, t_rd(t, 0x18));
	ATF_CHECK_EQ(0, t_rd(t, 0x90));
	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));
	ATF_CHECK_EQ(0x00000410, t_rd(t, 0x08));
}

/* UFSHCI 5.6.1 to 5.6.4 and 7.1.1 */
ATF_TC_WITHOUT_HEAD(link_startup);
ATF_TC_BODY(link_startup, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_wr(t, 0x98, 0xff);
	t_wr(t, 0x90, 0x16);
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));		/* UCCS */
	ATF_CHECK_EQ(0, t_rd(t, 0x98) & 0xff);
	/* DP, UTRLRDY, UTMRLRDY, UCRDY */
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	/* IS bits are cleared by writing 1. */
	t_wr(t, 0x20, 0);
	t_wr(t, 0x20, ~(1u << 10));
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));
	t_wr(t, 0x20, 1u << 10);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
}

ATF_TC_WITHOUT_HEAD(dme_get);
ATF_TC_BODY(dme_get, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_wr(t, 0x9c, 0);
	t_wr(t, 0x94, 0x1587u << 16);		/* PA_MaxRxHSGear */
	t_wr(t, 0x98, 0xff);
	t_wr(t, 0x90, 0x01);
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_rd(t, 0x98) & 0xff);

	t_wr(t, 0x9c, 0);
	t_wr(t, 0x94, 0x1520u << 16);		/* PA_AvailTxDataLanes */
	t_wr(t, 0x90, 0x01);
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1540u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));

	/* The peer's PA_TActivate is apart from the local one. */
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x04, 0x15a8u << 16, 9));
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(9, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));

	/* A controller reset restores the values. */
	t_wr(t, 0x34, 0);
	t_up(t);
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
}

/* UFSHCI 5.6.3: PEER_COMMUNICATION_FAILURE while HCS.DP is 0 */
ATF_TC_WITHOUT_HEAD(dme_peer_link);
ATF_TC_BODY(dme_peer_link, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	ATF_CHECK_EQ(8, t_uic(t, 0x03, 0x15a8u << 16, 5));
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));
	ATF_CHECK_EQ(8, t_uic(t, 0x04, 0x15a8u << 16, 9));
	/* Nothing reaches the peer, so the attribute does not matter. */
	ATF_CHECK_EQ(8, t_uic(t, 0x03, 0xffffu << 16, 0));
	ATF_CHECK_EQ(8, t_uic(t, 0x04, 0x1587u << 16, 1));

	/* The local attributes need no link. */
	ATF_CHECK_EQ(0, t_uic(t, 0x02, 0x15a8u << 16, 7));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(7, t_rd(t, 0x9c));

	ATF_CHECK_EQ(0, t_uic(t, 0x16, 0, 0));
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(1, t_uic(t, 0x03, 0xffffu << 16, 0));
}

ATF_TC_WITHOUT_HEAD(dme_errors);
ATF_TC_BODY(dme_errors, tc)
{
	/* The first three are optional, 5.6.1.  05h is reserved. */
	static const uint8_t bad_ops[] = {
		UFSHCI_DME_POWER_ON, UFSHCI_DME_POWER_OFF,
		UFSHCI_DME_TEST_MODE, 0x05
	};
	/* Lanes, gear, versions and PA_Granularity */
	static const uint16_t read_only[] = {
		0x1520, 0x1540, 0x1561, 0x1581, 0x1587, 0x15a0, 0x15a9, 0x15aa
	};
	uint32_t hcs;
	struct tctx *t;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	/* INVALID_MIB_ATTRIBUTE */
	ATF_CHECK_EQ(1, t_uic(t, 0x01, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x02, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x03, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x04, 0xffffu << 16, 0));

	/* READ_ONLY_MIB_ATTRIBUTE, and the value stays */
	for (i = 0; i < nitems(read_only); i++) {
		ATF_CHECK_EQ_MSG(3, t_uic(t, 0x02,
		    (uint32_t)read_only[i] << 16, 9),
		    "attribute %#x", read_only[i]);
	}
	ATF_CHECK_EQ(3, t_uic(t, 0x04, 0x1587u << 16, 1));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1587u << 16, 0));
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));

	/* These give FAILURE and change nothing. */
	hcs = t_rd(t, 0x30);
	for (i = 0; i < nitems(bad_ops); i++)
		ATF_CHECK_EQ_MSG(1, t_uic(t, bad_ops[i], 0, 0),
		    "opcode %#x", bad_ops[i]);
	ATF_CHECK_EQ(0, t_uic(t, UFSHCI_DME_ENABLE, 0, 0));
	ATF_CHECK_EQ(hcs, t_rd(t, 0x30));
}

/* The DME_SET sequence of ufshci(4), UFSHCI 7.4 */
ATF_TC_WITHOUT_HEAD(power_mode_change);
ATF_TC_BODY(power_mode_change, tc)
{
	static const struct {
		uint16_t	attr;
		uint32_t	value;
	} sets[] = {
		{ PA_ActiveTxDataLanes, 2 },
		{ PA_ActiveRxDataLanes, 2 },
		{ PA_TxGear, 5 },
		{ PA_RxGear, 5 },
		{ PA_TxTermination, 1 },
		{ PA_RxTermination, 1 },
		{ PA_HSSeries, UFSHCI_HS_SERIES_B },
		{ PA_TxHsAdaptType, PA_INITIAL_ADAPT },
		{ PA_PWRModeUserData0, DL_FC0ProtectionTimeOutVal_Default },
		{ PA_PWRModeUserData1, DL_TC0ReplayTimeOutVal_Default },
		{ PA_PWRModeUserData2, DL_AFC0ReqTimeOutVal_Default },
		{ PA_PWRModeUserData3, DL_FC0ProtectionTimeOutVal_Default },
		{ PA_PWRModeUserData4, DL_TC0ReplayTimeOutVal_Default },
		{ PA_PWRModeUserData5, DL_AFC0ReqTimeOutVal_Default },
		{ DME_LocalFC0ProtectionTimeOutVal,
		    DL_FC0ProtectionTimeOutVal_Default },
		{ DME_LocalTC0ReplayTimeOutVal,
		    DL_TC0ReplayTimeOutVal_Default },
		{ DME_LocalAFC0ReqTimeOutVal,
		    DL_AFC0ReqTimeOutVal_Default },
	};
	struct tctx *t;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(sets); i++) {
		ATF_CHECK_EQ_MSG(0, t_uic(t, 0x02,
		    (uint32_t)sets[i].attr << 16, sets[i].value),
		    "attribute %#x", sets[i].attr);
	}
	/* Setting PA_PWRMode of the peer changes no power mode. */
	ATF_CHECK_EQ(0, t_uic(t, 0x04, 0x1571u << 16, 0x22));
	ATF_CHECK_EQ(0, t_rd(t, 0x20) & (1u << 4));
	ATF_CHECK_EQ(0, (t_rd(t, 0x30) >> 8) & 7);

	ATF_CHECK_EQ(0, t_uic(t, 0x02, 0x1571u << 16, 0x11));
	ATF_CHECK((t_rd(t, 0x20) & (1u << 4)) != 0);	/* UPMS */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);	/* PWR_LOCAL */
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1571u << 16, 0));
	ATF_CHECK_EQ(0x11, t_rd(t, 0x9c));

	/* After a reset the link is in SlowAuto_Mode in both directions. */
	t_wr(t, 0x34, 0);
	t_up(t);
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1571u << 16, 0));
	ATF_CHECK_EQ(0x55, t_rd(t, 0x9c));
}

ATF_TC_WITHOUT_HEAD(hibern8);
ATF_TC_BODY(hibern8, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	ATF_CHECK_EQ(0, t_uic(t, 0x17, 0, 0));
	ATF_CHECK_EQ((1u << 10) | (1u << 6), t_rd(t, 0x20));	/* UHES */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);
	t_wr(t, 0x20, 0xffffffff);

	ATF_CHECK_EQ(0, t_uic(t, 0x18, 0, 0));
	ATF_CHECK_EQ((1u << 10) | (1u << 5), t_rd(t, 0x20));	/* UHXS */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);
}

/* Every cause sends a message even when the IS bit is already 1. */
ATF_TC_WITHOUT_HEAD(irq_msix);
ATF_TC_BODY(irq_msix, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(0, t_irqs(t));		/* not enabled */
	t_wr(t, 0x20, 1u << 10);

	t_wr(t, 0x24, 1u << 10);
	t_uic(t, 0x16, 0, 0);
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(2, t_irqs(t));
	ATF_CHECK(!t_lintr(t));

	/* The same with MSI. */
	t->pi->pi_msix.enabled = 0;
	t->pi->pi_msi.enabled = 1;
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK(!t_lintr(t));
}

ATF_TC_WITHOUT_HEAD(irq_enable_late);
ATF_TC_BODY(irq_enable_late, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(0, t_irqs(t));

	t_wr(t, 0x24, 1u << 4);			/* not pending */
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK_EQ(1, t_irqs(t));
	/* The same value enables nothing new. */
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK_EQ(0, t_irqs(t));

	/* UHES is pending but disabled, next to the enabled UCCS. */
	t_uic(t, 0x17, 0, 0);
	ATF_CHECK_EQ((1u << 10) | (1u << 6), t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x24, (1u << 10) | (1u << 6));
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x24, (1u << 10) | (1u << 6));
	ATF_CHECK_EQ(0, t_irqs(t));
	/* Disabling one cause sends nothing for the other. */
	t_wr(t, 0x24, 1u << 6);
	ATF_CHECK_EQ(0, t_irqs(t));
}

ATF_TC_WITHOUT_HEAD(irq_lintr);
ATF_TC_BODY(irq_lintr, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t->pi->pi_msix.enabled = 0;
	t_wr(t, 0x34, 1);
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK(!t_lintr(t));

	t_uic(t, 0x16, 0, 0);
	ATF_CHECK(t_lintr(t));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x20, 1u << 10);
	ATF_CHECK(!t_lintr(t));

	/* The level follows IE as well. */
	t_uic(t, 0x16, 0, 0);
	t_wr(t, 0x24, 0);
	ATF_CHECK(!t_lintr(t));
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK(t_lintr(t));

	t_wr(t, 0x34, 0);
	ATF_CHECK(!t_lintr(t));
}

/*
 * Checks that slot was completed with ocs and is free again, and clears its
 * completion notification.
 */
static void
check_completed(struct tctx *t, int slot, uint8_t ocs)
{

	ATF_CHECK_EQ(ocs, t_utrd(t, slot)->overall_command_status);
	ATF_CHECK_EQ(0, t_rd(t, 0x58) & (1u << slot));		/* UTRLDBR */
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x64) & (1u << slot));	/* UTRLCNR */
	t_wr(t, 0x64, 1u << slot);
}

/* Checks that slot has no answer: OCS is untouched and the slot is not free. */
static void
check_unanswered(struct tctx *t, int slot)
{

	ATF_CHECK_EQ(0x0f, t_utrd(t, slot)->overall_command_status);
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x58) & (1u << slot));
	ATF_CHECK_EQ(0, t_rd(t, 0x64) & (1u << slot));
}

/* UFSHCI 5.4.1, 5.4.2, 5.4.5, 5.4.6 and 5.5.5 */
ATF_TC_WITHOUT_HEAD(list_registers);
ATF_TC_BODY(list_registers, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_wr(t, 0x50, 0xffffffff);
	ATF_CHECK_EQ(0xfffffc00, t_rd(t, 0x50));	/* 1 KB aligned */
	t_wr(t, 0x54, 0x12345678);
	ATF_CHECK_EQ(0x12345678, t_rd(t, 0x54));

	/* The lists cannot run before HCS says that they are ready. */
	t_wr(t, 0x60, 1);
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));

	t_up(t);
	t_wr(t, 0x60, 0xffffffff);
	t_wr(t, 0x80, 0xffffffff);
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));

	/* UTRLCNR is cleared by writing 1 and by starting the list. */
	t_nop(t, 0);
	t_nop(t, 4);
	t_ring(t, 0x11);
	ATF_CHECK_EQ(0x11, t_rd(t, 0x64));
	t_wr(t, 0x64, 0x01);
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 1);				/* runs already */
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x64));

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x50));
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
}

/* UFSHCI 5.4.3, 5.4.6 and 7.2.3, UFS 2.2 10.7.12 */
ATF_TC_WITHOUT_HEAD(nop);
ATF_TC_BODY(nop, tc)
{
	static const uint8_t nop_in[32] = { 0x20, 0, 0, 0xa5 };
	struct ufshci_upiu_header *header;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);

	t_nop(t, 3);
	/* The task tag need not be the slot number. */
	header = t_mem(t, t_utrd(t, 3)->utp_command_descriptor_base_address);
	header->task_tag = 0xa5;
	t_ring(t, 1u << 3);
	ATF_CHECK_EQ(0x20, t_resp(t, 3)[0] & 0x3f);	/* NOP IN */
	ATF_CHECK_EQ(0, memcmp(nop_in, t_resp(t, 3), sizeof(nop_in)));
	ATF_CHECK_EQ(0, t_utrd(t, 3)->overall_command_status);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));			/* UTRLDBR */
	ATF_CHECK_EQ(1u << 3, t_rd(t, 0x64));		/* UTRLCNR, W1C */
	ATF_CHECK((t_rd(t, 0x20) & 1) != 0);		/* UTRCS */
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x64, 1u << 3);
	ATF_CHECK_EQ(0, t_rd(t, 0x64));

	/* I = 0 and success: no UTRCS. */
	t_wr(t, 0x20, 1);
	t_nop(t, 3);
	t_utrd(t, 3)->interrupt = 0;
	t_ring(t, 1u << 3);
	check_completed(t, 3, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));
}

ATF_TC_WITHOUT_HEAD(ocs_command_type);
ATF_TC_BODY(ocs_command_type, tc)
{
	/* Reserved ones, and the nullified UTRD, which is valid only in MCQ. */
	static const uint8_t types[] = { 0x0, 0x2, 0xf };
	struct tctx *t;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(types); i++) {
		t_wr(t, 0x20, 1);
		(void)t_irqs(t);
		t_nop(t, 0);
		t_utrd(t, 0)->command_type = types[i];
		t_utrd(t, 0)->interrupt = 0;
		/* The other fields of such a UTRD mean nothing. */
		t_utrd(t, 0)->utp_command_descriptor_base_address_upper = 2;
		t_ring(t, 1);
		check_completed(t, 0, 0x01);
		ATF_CHECK_EQ(1, t_rd(t, 0x20));
		ATF_CHECK_EQ(1, t_irqs(t));
		ATF_CHECK_EQ(0, t_resp(t, 0)[0]);
	}
}

/* The response area is counted in Dwords, UFSHCI 6.1.1. */
ATF_TC_WITHOUT_HEAD(ocs_response_size);
ATF_TC_BODY(ocs_response_size, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_utrd(t, 0)->response_upiu_length = 4;
	t_utrd(t, 0)->interrupt = 0;
	t_ring(t, 1);
	check_completed(t, 0, 0x04);
	ATF_CHECK((t_rd(t, 0x20) & 1) != 0);
	ATF_CHECK_EQ(0, t_resp(t, 0)[0]);

	t_nop(t, 1);
	t_utrd(t, 1)->response_upiu_length = 7;
	t_nop(t, 2);
	t_utrd(t, 2)->response_upiu_length = 8;
	t_ring(t, 0x6);
	check_completed(t, 1, 0x04);
	check_completed(t, 2, 0);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(0x20, t_resp(t, 2)[0]);
}

ATF_TC_WITHOUT_HEAD(stopped_list);
ATF_TC_BODY(stopped_list, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_wr(t, 0x60, 0);
	t_ring(t, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);

	/* The ignored doorbell write has no effect later. */
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	t_ring(t, 1);
	check_completed(t, 0, 0);
}

/* UFSHCI 8.2.1 */
ATF_TC_WITHOUT_HEAD(bus_error);
ATF_TC_BODY(bus_error, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);

	t_nop(t, 0);
	t_wr(t, 0x50, 0x40000000);			/* UTRLBA */
	t_ring(t, 1);
	ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);	/* SBFES */
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));		/* lists not ready */
	check_unanswered(t, 0);

	/* The lists stay stopped until a reset, whatever the guest does. */
	t_wr(t, 0x50, 0x1000);
	t_wr(t, 0x20, 0xffffffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0, t_uic(t, 0x16, 0, 0));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	t_nop(t, 2);
	t_ring(t, 1u << 2);
	ATF_CHECK_EQ(1, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 2)->overall_command_status);

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	t_up(t);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	t_ring(t, 1);
	check_completed(t, 0, 0);
}

/* Rings slot 0, whose addresses are bad, and slot 1, which is fine. */
static void
check_bad_address(struct tctx *t)
{

	t_nop(t, 1);
	t_ring(t, 0x3);
	ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);
	check_unanswered(t, 0);
	/* An accepted request is still completed, UFSHCI 5.4.5. */
	check_completed(t, 1, 0);
	t_wr(t, 0x34, 0);
	t_up(t);
}

/* Puts a NOP OUT into slot 0 whose command descriptor is at ucd. */
static struct ufshci_utp_xfer_req_desc *
nop_at(struct tctx *t, uint64_t ucd)
{
	struct ufshci_utp_xfer_req_desc *utrd;

	t_nop(t, 0);
	utrd = t_utrd(t, 0);
	utrd->utp_command_descriptor_base_address = ucd;
	utrd->utp_command_descriptor_base_address_upper = ucd >> 32;
	/* A 32-byte request UPIU, then the response. */
	utrd->response_upiu_offset = 32 / 4;
	utrd->response_upiu_length = 32 / 4;
	return (utrd);
}

ATF_TC_WITHOUT_HEAD(request_addresses);
ATF_TC_BODY(request_addresses, tc)
{
	const uint64_t last = T_MEM_SIZE - 128;
	struct ufshci_upiu_header *header;
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;
	uint8_t *low;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	/* The last command descriptor in guest memory, no byte is spare. */
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = (128 - 32) / 4;
	t_ring(t, 1);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x20, *(uint8_t *)t_mem(t, T_MEM_SIZE - 32));

	/* Bits 6:0 of the command descriptor address are reserved. */
	(void)nop_at(t, T_DATA + 0x7f);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x20, *(uint8_t *)t_mem(t, T_DATA + 32));

	/* The first address after guest memory, and one that needs 64 bits */
	(void)nop_at(t, T_MEM_SIZE);
	check_bad_address(t);
	(void)nop_at(t, 2 * T_HIGH + T_DATA);
	check_bad_address(t);

	/* Address + response offset wraps around to guest memory. */
	low = t_mem(t, 0);
	memset(low, 0xee, 128);
	utrd = nop_at(t, ~0ull);
	utrd->response_upiu_offset = 128 / 4;
	check_bad_address(t);
	ATF_CHECK_EQ(0xee, low[0]);

	/* The response ends 4 bytes after guest memory. */
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = (128 - 28) / 4;
	memset(t_mem(t, T_MEM_SIZE - 28), 0xee, 28);
	check_bad_address(t);
	ATF_CHECK_EQ(0xee, *(uint8_t *)t_mem(t, T_MEM_SIZE - 28));
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = 0xffff;
	utrd->response_upiu_length = 0xffff;
	check_bad_address(t);

	/* The data segment of the request ends after guest memory. */
	header = t_mem(t, last);
	header->data_segment_length = htobe16(96);
	(void)nop_at(t, last);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	header->data_segment_length = htobe16(97);
	(void)nop_at(t, last);
	check_bad_address(t);
}

/* The list and the command descriptors above 4 GiB */
ATF_TC_WITHOUT_HEAD(high_memory);
ATF_TC_BODY(high_memory, tc)
{
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t->base = T_HIGH;
	t_up(t);
	t_nop(t, 0);
	t_nop(t, 31);
	t_ring(t, 0x80000001);
	check_completed(t, 0, 0);
	check_completed(t, 31, 0);
	ATF_CHECK_EQ(0x20, t_resp(t, 0)[0]);
	ATF_CHECK_EQ(0x20, t_resp(t, 31)[0]);
}

/* UFSHCI 7.5.1 */
ATF_TC_WITHOUT_HEAD(doorbell_order);
ATF_TC_BODY(doorbell_order, tc)
{
	struct tctx *t;
	int order[4];

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 9);
	t_nop(t, 1);
	t_nop(t, 5);
	t_ring(t, 0x222);
	ATF_REQUIRE_EQ(3, t_map_order(t, order, 4));
	ATF_CHECK(order[0] == 1 && order[1] == 5 && order[2] == 9);
	ATF_CHECK_EQ(0x222, t_rd(t, 0x64));

	/* Writing 0 changes nothing. */
	t_ring(t, 0);
	ATF_CHECK_EQ(0, t_map_order(t, order, 4));

	/* The first and the last slot */
	t_nop(t, 0);
	t_nop(t, 31);
	t_ring(t, 0x80000001);
	ATF_REQUIRE_EQ(2, t_map_order(t, order, 4));
	ATF_CHECK(order[0] == 0 && order[1] == 31);
	check_completed(t, 0, 0);
	check_completed(t, 31, 0);
}

/* UFS 2.2 10.7.9.3: FFh is General failure. */
ATF_TC_WITHOUT_HEAD(query_unsupported);
ATF_TC_BODY(query_unsupported, tc)
{
	const struct ufshci_query_response_upiu *resp;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_FLAG, 1, 0, 0, 0);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	resp = (const void *)t_resp(t, 0);
	ATF_CHECK_EQ(0x36, resp->header.trans_type);
	ATF_CHECK_EQ(0, resp->header.task_tag);
	ATF_CHECK_EQ(0x01, resp->header.ext_iid_or_function);
	ATF_CHECK_EQ(0xff, resp->header.response);
	ATF_CHECK_EQ(0, resp->header.data_segment_length);
	ATF_CHECK_EQ(UFSHCI_QUERY_OPCODE_READ_FLAG, resp->opcode);
}

/* UFS 2.2 10.7.2: LUN 0 does not exist, so the sense is 5/25/00. */
ATF_TC_WITHOUT_HEAD(command_unsupported);
ATF_TC_BODY(command_unsupported, tc)
{
	static const uint8_t test_unit_ready[16];
	const struct ufshci_cmd_response_upiu *resp;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_cdb(t, 7, 2, test_unit_ready, UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER,
	    0, 0);
	/* 32 bytes and 20 of sense data, the smallest area that is enough */
	t_utrd(t, 7)->response_upiu_length = 52 / 4;
	t_ring(t, 1u << 7);
	check_completed(t, 7, 0);
	resp = (const void *)t_resp(t, 7);
	ATF_CHECK_EQ(0x21, resp->header.trans_type);
	ATF_CHECK_EQ(2, resp->header.lun);
	ATF_CHECK_EQ(7, resp->header.task_tag);
	ATF_CHECK_EQ(0, resp->header.response);
	ATF_CHECK_EQ(0x02, resp->header.ext_iid_or_status);
	ATF_CHECK_EQ(20, be16toh(resp->header.data_segment_length));
	ATF_CHECK_EQ(18, be16toh(resp->sense_data_len));
	ATF_CHECK_EQ(0x70, resp->sense_data[0]);
	ATF_CHECK_EQ(0x05, resp->sense_data[2]);
	ATF_CHECK_EQ(10, resp->sense_data[7]);
	ATF_CHECK_EQ(0x25, resp->sense_data[12]);
	ATF_CHECK_EQ(0, resp->sense_data[13]);
}

/* UFS 2.2 10.7.10 */
ATF_TC_WITHOUT_HEAD(reject_upiu);
ATF_TC_BODY(reject_upiu, tc)
{
	/* A reserved code, and NOP OUT with the DD and with the HD bit */
	static const uint8_t types[] = { 0x1f, 0x40, 0x80 };
	struct ufshci_upiu_header *header;
	struct tctx *t;
	const uint8_t *resp;
	size_t i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(types); i++) {
		t_nop(t, 0);
		header = t_mem(t,
		    t_utrd(t, 0)->utp_command_descriptor_base_address);
		header->trans_type = types[i];
		header->lun = 5;
		header->task_tag = 0x21;
		header->iid = 3;
		t_ring(t, 1);
		check_completed(t, 0, 0);
		resp = t_resp(t, 0);
		ATF_CHECK_EQ(0x3f, resp[0]);
		ATF_CHECK_EQ(5, resp[2]);
		ATF_CHECK_EQ(0x21, resp[3]);
		ATF_CHECK_EQ(0x30, resp[4]);
		ATF_CHECK_EQ(1, resp[6]);		/* Target Failure */
		ATF_CHECK_EQ(1, resp[12]);	/* Invalid Transaction Type */
	}
}

/* Ends a held task the way the device layer does. */
static void
finish(struct tctx *t, struct ufs_task *task, enum ufs_outcome outcome,
    uint8_t ocs)
{

	task->outcome = outcome;
	task->ocs = ocs;
	if (outcome == UFS_OUT_RESPONSE) {
		memset(task->resp, 0x77, UFS_UPIU_SIZE);
		task->resp_len = UFS_UPIU_SIZE;
	}
	ufshci_task_done(t->pi->pi_arg, task);
}

/* A slot belongs to the controller until its UTRLDBR bit is cleared. */
ATF_TC_WITHOUT_HEAD(slot_ownership);
ATF_TC_BODY(slot_ownership, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);
	t_hold(NULL, NULL);

	t_nop(t, 0);
	t_ring(t, 1);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);
	check_unanswered(t, 0);

	/* A second write of the bit starts nothing. */
	t_ring(t, 1);
	ATF_CHECK_EQ(NULL, t_held(1));
	t_nop(t, 1);
	t_ring(t, 0x3);
	ATF_REQUIRE(t_held(1) != NULL);
	ATF_CHECK(t_held(1) != task);
	ATF_CHECK_EQ(NULL, t_held(2));
	ATF_CHECK_EQ(0x3, t_rd(t, 0x58));

	/* Completions may come in any order. */
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
	check_unanswered(t, 0);
	finish(t, task, UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(2, t_irqs(t));

	t_nop(t, 0);
	t_ring(t, 1);
	ATF_CHECK_EQ(task, t_held(2));
}

ATF_TC_WITHOUT_HEAD(task_outcomes);
ATF_TC_BODY(task_outcomes, tc)
{
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	/* The UTRD is not read again after the slot was accepted. */
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(0) != NULL);
	utrd = t_utrd(t, 0);
	utrd->interrupt = 0;
	utrd->utp_command_descriptor_base_address = T_MEM_SIZE;
	utrd->response_upiu_offset = 0xffff;
	utrd->response_upiu_length = 0;
	finish(t, t_held(0), UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x77, t_resp(t, 0)[0]);
	ATF_CHECK_EQ(0x77, t_resp(t, 0)[31]);
	ATF_CHECK_EQ(0, t_resp(t, 0)[32]);
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	t_wr(t, 0x20, 1);

	/* An OCS without a response UPIU, and UTRCS although I = 0 */
	t_nop(t, 1);
	t_utrd(t, 1)->interrupt = 0;
	t_ring(t, 1u << 1);
	ATF_REQUIRE(t_held(1) != NULL);
	finish(t, t_held(1), UFS_OUT_OCS, 0x03);
	check_completed(t, 1, 0x03);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	t_wr(t, 0x20, 1);

	/* An aborted task leaves no trace but the doorbell bit. */
	(void)t_irqs(t);
	t_nop(t, 2);
	t_ring(t, 1u << 2);
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(2), UFS_OUT_ABORTED, 0);
	check_unanswered(t, 2);
	ATF_CHECK_EQ(0, t_resp(t, 2)[0]);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_ring(t, 1u << 2);
	ATF_CHECK_EQ(NULL, t_held(3));
}

/* The data segment is copied as far as the task can hold it. */
ATF_TC_WITHOUT_HEAD(request_copy);
ATF_TC_BODY(request_copy, tc)
{
	struct ufshci_query_request_upiu *upiu;
	struct ufs_task *task;
	struct tctx *t;
	int i;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, 1, 0, 0, 0xffff);
	upiu = t_mem(t, t_utrd(t, 0)->utp_command_descriptor_base_address);
	memset(upiu->command_data, 0x5a, 480);
	t_ring(t, 1);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);
	ATF_CHECK_EQ(0, memcmp(upiu, task->req, sizeof(task->req)));
	finish(t, task, UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);

	/* What the request does not have is 0, also after a longer one. */
	t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, 1, 0, 0, 3);
	memset(upiu->command_data, 0x5a, 480);
	t_ring(t, 1);
	ATF_REQUIRE_EQ(task, t_held(1));
	ATF_CHECK_EQ(0, memcmp(upiu, task->req, 32 + 3));
	for (i = 32 + 3; i < UFSHCI_UTP_XFER_REQ_SIZE; i++)
		ATF_REQUIRE_EQ_MSG(0, task->req[i], "byte %d", i);
}

/* Any thread can raise it, also when the lists are stopped already. */
ATF_TC_WITHOUT_HEAD(bus_error_late);
ATF_TC_BODY(bus_error_late, tc)
{
	struct tctx *t;
	int slot;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	for (slot = 0; slot < 3; slot++) {
		t_nop(t, slot);
		if (slot != 1)
			t_utrd(t, slot)->response_upiu_offset = 0xffff;
		t_utrd(t, slot)->utp_command_descriptor_base_address =
		    T_MEM_SIZE - 128;
	}
	t_utrd(t, 1)->response_upiu_offset = 32 / 4;
	t_ring(t, 0x7);
	ATF_REQUIRE(t_held(2) != NULL);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	(void)t_irqs(t);

	for (slot = 0; slot < 3; slot += 2) {
		finish(t, t_held(slot), UFS_OUT_RESPONSE, 0);
		ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20));
		ATF_CHECK_EQ(1, t_irqs(t));
		ATF_CHECK_EQ(0, t_rd(t, 0x60));
		check_unanswered(t, slot);
		t_wr(t, 0x20, 1u << 17);
	}
	/* The one that was running still completes, UFSHCI 5.4.5. */
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
}

static void *
reset_and_enable(void *arg)
{
	struct tctx *t = arg;

	t_wr(t, 0x34, 0);
	t_up(t);
	return (NULL);
}

/* Ends only if the controller lock is free. */
static void
reset_on_other_vcpu(void *arg)
{
	struct timespec deadline;
	pthread_t vcpu;

	ATF_REQUIRE_EQ(0, pthread_create(&vcpu, NULL, reset_and_enable, arg));
	ATF_REQUIRE_EQ(0, clock_gettime(CLOCK_REALTIME, &deadline));
	deadline.tv_sec += 10;
	ATF_REQUIRE_EQ_MSG(0, pthread_timedjoin_np(vcpu, NULL, &deadline),
	    "the reset does not end");
}

/* A reset while slot 1 is given to the device layer */
ATF_TC_WITHOUT_HEAD(reset_outstanding);
ATF_TC_BODY(reset_outstanding, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_hold(reset_on_other_vcpu, t);
	t_nop(t, 1);
	t_nop(t, 5);
	t_ring(t, 0x22);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);

	/* The reset dropped slot 5, which was accepted but not started. */
	ATF_CHECK_EQ(NULL, t_held(1));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 5)->overall_command_status);

	/* A task that still runs is not used for a new request. */
	t_hold(NULL, NULL);
	t_ring(t, 1u << 1);
	ATF_CHECK_EQ(NULL, t_held(1));

	/* The old request ends without a trace, whatever its outcome is. */
	(void)t_irqs(t);
	finish(t, task, UFS_OUT_RESPONSE, 0);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(0, t_irqs(t));

	/* Both slots work again. */
	t_ring(t, 0x22);
	ATF_REQUIRE_EQ(task, t_held(1));
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	finish(t, t_held(2), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
	check_completed(t, 5, 0);
}

/*
 * Checks that the lists run and show nothing of a request from before the
 * reset, then resets again for the next case.
 */
static void
check_after_reset(struct tctx *t)
{

	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x34, 0);
	t_up(t);
}

/* A reset while the controller reads a request or writes an answer */
ATF_TC_WITHOUT_HEAD(reset_during_access);
ATF_TC_BODY(reset_during_access, tc)
{
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;

	t = t_new("");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	check_after_reset(t);

	/* A bad address from before the reset is not a new bus error. */
	t_wr(t, 0x50, 0x40000000);			/* UTRLBA */
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	check_after_reset(t);

	(void)nop_at(t, T_MEM_SIZE);
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	check_after_reset(t);

	t_hold(NULL, NULL);
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(0) != NULL);
	t_on_map(reset_on_other_vcpu, t);
	finish(t, t_held(0), UFS_OUT_RESPONSE, 0);
	check_after_reset(t);

	utrd = nop_at(t, T_MEM_SIZE - 128);
	utrd->response_upiu_offset = 128 / 4;
	t_ring(t, 1);
	ATF_REQUIRE(t_held(1) != NULL);
	t_on_map(reset_on_other_vcpu, t);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_after_reset(t);

	/* The slot is not blocked. */
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(2), UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
}

ATF_TP_ADD_TCS(tp)
{
	ATF_TP_ADD_TC(tp, pci_identity);
	ATF_TP_ADD_TC(tp, reg_reset_values);
	ATF_TP_ADD_TC(tp, reg_access_size);
	ATF_TP_ADD_TC(tp, reg_read_only);
	ATF_TP_ADD_TC(tp, pcireg_override);
	ATF_TP_ADD_TC(tp, hce_enable);
	ATF_TP_ADD_TC(tp, link_startup);
	ATF_TP_ADD_TC(tp, dme_get);
	ATF_TP_ADD_TC(tp, dme_peer_link);
	ATF_TP_ADD_TC(tp, dme_errors);
	ATF_TP_ADD_TC(tp, power_mode_change);
	ATF_TP_ADD_TC(tp, hibern8);
	ATF_TP_ADD_TC(tp, irq_msix);
	ATF_TP_ADD_TC(tp, irq_enable_late);
	ATF_TP_ADD_TC(tp, irq_lintr);
	ATF_TP_ADD_TC(tp, list_registers);
	ATF_TP_ADD_TC(tp, nop);
	ATF_TP_ADD_TC(tp, ocs_command_type);
	ATF_TP_ADD_TC(tp, ocs_response_size);
	ATF_TP_ADD_TC(tp, stopped_list);
	ATF_TP_ADD_TC(tp, bus_error);
	ATF_TP_ADD_TC(tp, request_addresses);
	ATF_TP_ADD_TC(tp, high_memory);
	ATF_TP_ADD_TC(tp, doorbell_order);
	ATF_TP_ADD_TC(tp, query_unsupported);
	ATF_TP_ADD_TC(tp, command_unsupported);
	ATF_TP_ADD_TC(tp, reject_upiu);
	ATF_TP_ADD_TC(tp, slot_ownership);
	ATF_TP_ADD_TC(tp, task_outcomes);
	ATF_TP_ADD_TC(tp, request_copy);
	ATF_TP_ADD_TC(tp, bus_error_late);
	ATF_TP_ADD_TC(tp, reset_outstanding);
	ATF_TP_ADD_TC(tp, reset_during_access);

	return (atf_no_error());
}
