/* SPDX-License-Identifier: GPL-2.0 */
/* vant6-sar-snapshot.h — XTM/SAR register values READ LIVE from Achilles in
 * Showtime (VDSL2 17a PTM, vectoring) on 2026-11-15,
 * in first-write order of the stock init path (XTM_PROCESSOR::Initialize ->
 * SetInterfaceLinkInfo -> ReconfigureSAR).
 * Data only. Basis for the W1 SAR bring-up (replay), refined as the register
 * semantics are decoded. Physical addresses. */
#ifndef _VANT6_SAR_SNAPSHOT_H
#define _VANT6_SAR_SNAPSHOT_H

struct xdsl_reg_val { u32 pa; u32 val; };

static const struct xdsl_reg_val vant6_sar_snapshot[] = {
	{ 0x10008000, 0x000426cf },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007860, 0x00003ef1 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x1000800c, 0xfffffff0 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007b04, 0x007f0009 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007b30, 0xffffffff },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007b34, 0xffffffff },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10008014, 0x00400816 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x1000787c, 0x000000b1 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007864, 0x07000781 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x1000789c, 0x00200f00 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x100078a4, 0x0000ffff },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007e7c, 0x00000001 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007b54, 0x00000002 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007b50, 0x00000000 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007854, 0xffffffff },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x10007850, 0x00010800 },	/* first written in XTM_PROCESSOR10Initialize */
	{ 0x100079bc, 0x00000000 },	/* first written in SetInterfaceLinkInfo */
	{ 0x100079b8, 0x00000000 },	/* first written in SetInterfaceLinkInfo */
	{ 0x1000801c, 0x000000ee },	/* first written in SetInterfaceLinkInfo */
	{ 0x10007a28, 0x000000fa },	/* first written in SetInterfaceLinkInfo */
	{ 0x10007a2c, 0x00001f40 },	/* first written in SetInterfaceLinkInfo */
	{ 0x10007890, 0x810000f1 },	/* first written in SetInterfaceLinkInfo */
	{ 0x10008134, 0x05050505 },	/* first written in ReconfigureSAR */
	{ 0x10008138, 0x05050505 },	/* first written in ReconfigureSAR */
	{ 0x10008160, 0x04440444 },	/* first written in ReconfigureSAR */
	{ 0x10008168, 0x04440444 },	/* first written in ReconfigureSAR */
	{ 0x10008010, 0x0040ffff },	/* first written in ReconfigureSAR */
	{ 0x10007878, 0x00000010 },	/* first written in ReconfigureSAR */
	{ 0x1000813c, 0x00000000 },	/* first written in ReconfigureSAR */
	{ 0x10008028, 0x00000000 },	/* first written in ReconfigureSAR */
	{ 0x10007a20, 0x00000000 },	/* first written in ReconfigureSAR */
	{ 0x10008100, 0x0001ff40 },	/* first written in ReconfigureSAR */
};
/* not readable from user space (bus error): 0x1000f800, 0x1000f060 */
#endif
