/* SPDX-License-Identifier: GPL-2.0 */
/*
 * bcm63xx-xdsl-regs.h — hardware/interface definitions for the Broadcom
 * BCM63168/BCM63268 VDSL2/ADSL "DSL core" (DHIF mailbox + shared-SDRAM PHY).
 *
 * CLEAN-ROOM PROVENANCE: every constant here was recovered by our own
 * disassembly of the (non-stripped) stock `adsldd.ko` on the device we own
 * (Technicolor TG789vac v2, BCM63168) — see repo + Values
 * are corroborated by, but NOT copied from, the Broadcom-proprietary headers
 * that leaked into GPL firmware drops; those are reference-for-understanding
 * only. The DUAL/GPL ioctl layer (adsldrv.h) and the GPL bcmxtmrt bridge are
 * used directly and credited in-tree.
 *
 * The DSL PHY is a separate MIPS core that runs the `adsl_phy.bin` blob from a
 * reserved SDRAM window; this driver loads it verbatim and speaks to it over a
 * two-ring shared-memory mailbox plus one doorbell MMIO register. We never
 * disassemble or modify the DSP firmware itself.
 */
#ifndef _BCM63XX_XDSL_REGS_H
#define _BCM63XX_XDSL_REGS_H

#include <linux/types.h>	/* u32 */

/* ---- DHIF: the host-side mailbox register block (MMIO) -------------------
 * disasm: AdslCoreCommandWrite writes 1 to 0xB0756038 as the doorbell;
 *         AdslCoreMap-corroborated XDSL_ENUM_BASE = 0xB0756000.
 * KSEG1 (uncached) addresses as the stock driver uses them; in a DT driver
 * these become ioremap() offsets from the DT 'reg' base (phys 0x10756000).
 */
#define XDSL_DHIF_PHYS_BASE     0x10756000u   /* physical; DT reg base        */
#define XDSL_DHIF_KSEG1_BASE    0xB0756000u   /* as seen in stock disasm      */

/* register offsets within the DHIF block (host view) */
#define DHIF_CORE2HOST_MSG      0x34u         /* PHY -> host message  (0xB0756034) */
#define DHIF_HOST_MSG           0x38u         /* host -> PHY doorbell (0xB0756038) */
/* AdslCoreIntHandler: ONE register for status+mask. bit 0x100 = mailbox IRQ
 * pending (write-1-to-clear: stock reads it and writes the value back),
 * bit 0x1 = enable. */
#define DHIF_INTMASK            0x3Cu
#define DHIF_INTSTATUS          DHIF_INTMASK

#define DHIF_MSGINT_BIT         0x00000100u   /* mailbox interrupt (status/mask)   */
#define DHIF_MSGINT_MASK_BIT    0x00000001u   /* stock sets INTMASK |= 1 after the start commands */
#define DHIF_HOST_MSG_KICK      0x00000001u   /* value written to ring the doorbell */

/* host local memory window used for ring address fixups (disasm: lui 0xb078) */
#define XDSL_HOST_LMEM_BASE     0xB0780000u

/* ---- DSL core control register (the PHY "run" latch) --------------------
 * disasm: AdslCoreRunPhyMipsInSDRAM, via pXdslControlReg.
 *   *ctrl &= 0xF000FFFF;                       clear image-addr field [27:16]
 *   *ctrl |= (imageAddr >> 20) << 16;          program SDRAM image addr
 *   ctrl[0]=0x42000020; ctrl[4]=0x08040000; ctrl[8]=0;   clock/run config
 *   *ctrl |= 7;                                release reset -> RUN PHY MIPS
 */
#define XDSL_CTRL_IMAGEADDR_CLRMASK  0xF000FFFFu
#define XDSL_CTRL_IMAGEADDR_SHIFT_IN 20          /* imageAddr >> 20 ...        */
#define XDSL_CTRL_IMAGEADDR_SHIFT_TO 16          /* ... << 16 into ctrl        */
/* CORRECTED by live data: these are NOT register values. RunPhyMipsInSDRAM
 * stores them into MEMORY at the image pointer as a MIPS trampoline:
 * 0x42000020 = `wait`, 0x08040000 = `j 0x...100000`, 0 = `nop`.
 * Live LMEM[0] = 0x42000020 and the SDRAM segment also starts with `wait`. */
#define XDSL_TRAMP_WAIT              0x42000020u
#define XDSL_TRAMP_J                 0x08040000u
#define XDSL_CTRL_RUN                0x00000007u /* OR into ctrl to start PHY  */

/* PHY-side (firmware's own view) window — informational; host does not use.
 * disasm of adsl_phy.bin entry @0x40: spins on *(0xB900001C) until go, then
 * jumps 0xB900018C; stack at ~0x100D08B0 inside the reserved SDRAM.
 */
#define XDSL_PHY_WINDOW_BASE    0xB9000000u
#define XDSL_PHY_GO_REG         0xB900001Cu

/* ---- PHY image format (, verified on 3 blobs) -----------------------
 * adsl_phy.bin = [32-byte header][LMEM segment][SDRAM segment]:
 *   +0x00 magic/version (0x41200000)  +0x04 lmem_off (0x20)
 *   +0x08 lmem_len                    +0x0c sdram_off  +0x10 sdram_len
 * lmem_off+lmem_len == sdram_off and sdram_off+sdram_len == file size.
 */
struct xdsl_fw_hdr {
	__be32 magic;
	__be32 lmem_off;
	__be32 lmem_len;
	__be32 sdram_off;
	__be32 sdram_len;
	__be32 rsvd[3];
};
#define XDSL_FW_MAGIC           0x41200000u

/* ---- Host LMEM (on-chip local memory shared with the PHY) ----------------
 * The LMEM segment is copied here; the PHY starts executing at
 * LMEM + 0x5B0 (__BcmAdslCoreStart sets gPhyPCAddr = 0xB07805B0), and the
 * host<->PHY interface struct lives HERE, not in SDRAM:
 * pAdslXface = 0xB0780000 | ADSL_PHY_XFACE_OFFSET (FlattenBufferCommandWrite).
 */
#define XDSL_LMEM_PHYS_BASE     0x10780000u   /* KSEG1 0xB0780000            */
#define XDSL_PHY_ENTRY_OFFSET   0x000005B0u   /* gPhyPCAddr - LMEM base       */
/* LIVE (Achilles, adslPhyXfaceOffset via /dev/kmem): 0x5FF90 on BCM63168 ->
 * xface @ 0xB07DFF90. (0x21F90 is the header default for other chips.) */
#define ADSL_PHY_XFACE_OFFSET   0x0005FF90u   /* within LMEM                  */

/* PHY-view -> host address translation (FlattenBufferCommandWrite fixups,
 * confirmed by live ring pointers 0x1904xxxx and sdram 0x100CE000):
 *   0x19xxxxxx -> host LMEM   + (a & 0x00FFFFFF)
 *   0x1xxxxxxx -> SDRAM window + (a & 0x0FFFFFFF)   (window 1MB-aligned)  */
#define XDSL_PHY_LMEM_VIEW_TAG  0x19u         /* a >> 24                    */
#define XDSL_PHY_LMEM_MASK      0x00FFFFFFu
#define XDSL_PHY_SDRAM_MASK     0x0FFFFFFFu

/* PHY run/reset control register — LIVE pXdslControlReg = 0xB0001800,
 * separate from DHIF. Low 3 bits read 7 on a running PHY. */
#define XDSL_CTRL_PHYS          0x10001800u

/* ---- SDRAM window for the SDRAM segment ----------------------------------
 * PHY addresses SDRAM as 0x10000000 + (phys - window_base), with the 1MB-
 * aligned window base programmed into the control reg. The PHY image refers
 * to 0x100CE000 (LMEM data +0x08) and its stack is 0x100D08B0, matching stock
 * "Reserving DSL memory 010CE000-011FFFFF" with window base 0x01000000.
 * Hypothesis to confirm on HW: SDRAM segment goes at window_base + 0xCE000.
 */
#define XDSL_PHY_SDRAM_VIEW     0x10000000u
#define XDSL_PHY_SDRAM_LINK_OFF 0x000CE000u
#define ADSL_PHY_SDRAM_BIAS     0x001A0000u
#define ADSL_PHY_SDRAM_PAGE     0x00200000u   /* page size                     */
#define XDSL_RING_SENTINEL      0x55AA1234u   /* end-of-record magic in sbCmd  */

/*
 * stretchBufferStruct — the circular command/status ring.
 * Field offsets recovered from FlattenBufferCommandWrite:
 *   +0x00 base, +0x04 limit, +0x08 readPtr(head), +0x0c commit,
 *   +0x10 fillEnd, +0x14 writePtr(tail).
 * (Named generically; do not copy the proprietary struct verbatim.)
 */
/* Field meaning corrected from LIVE ring contents:
 * all pointers are PHY-view (0x1904xxxx = LMEM). Free space for a writer =
 * read - write if > 0, else end - write (FlattenBufferCommandWrite). */
/* NB (GPL cross-check, docs/README.md#dsl-data-path-ip-over-ptm P1): GPL stretchBufferStruct
 * (CircBuf.h) names these +0x04 pEnd, +0x08 pExtraEnd, +0x0c pStretchEnd. Our
 * names below describe their ROLE, not the GPL names; the runtime logic
 * (free = read-write if >0 else end-write) matches CircBuf.h exactly. If you
 * ever rewrite the ring math, trust the offsets + GPL semantics, not the names. */
struct xdsl_ring {
	u32 start;        /* +0x00 buffer start                              */
	u32 stretch_end;  /* +0x04 GPL pEnd: wrap threshold ('stretch' buf)  */
	u32 end;          /* +0x08 GPL pExtraEnd: buffer end                 */
	u32 stretch_ptr;  /* +0x0c GPL pStretchEnd: stretch bookkeeping      */
	u32 read_ptr;     /* +0x10 consumer position                         */
	u32 write_ptr;    /* +0x14 producer position                         */
};

/*
 * AdslXfaceData — the host<->PHY shared interface block at SDRAM+0x21F90.
 * Layout from the stock headers (AdslXfaceData.h) + our pAdslOemData disasm.
 */
struct xdsl_xface {
	struct xdsl_ring sb_sta;   /* status ring: PHY -> host           */
	struct xdsl_ring sb_cmd;   /* command ring: host -> PHY          */
	u32  gfc_table[15];
	u32  sdram_base;           /* PHY's base-addr handshake slot      */
};

/* ---- dslCommandCode: host->PHY command opcodes --------------------------
 * disasm: AdslCoreCommandHandler dispatches cmd-0x100 over a 38-wide table.
 * Base + named members from the stock headers (SoftDsl.h, reference only; opcode base
 * 0x100 independently confirmed by our disasm: `cmd-0x100; sltiu <0x26`).
 */
#define DSL_CMD_BASE                 0x100
#define DSL_CMD_IDLE                 (DSL_CMD_BASE + 0)
#define DSL_CMD_START_PHYSICAL_LAYER (DSL_CMD_BASE + 3)
#define DSL_CMD_START_RETRAIN        (DSL_CMD_BASE + 4)
#define DSL_CMD_SEND_EOC             (DSL_CMD_BASE + 6)
#define DSL_CMD_SET_G997             (DSL_CMD_BASE + 14)
#define DSL_CMD_DIAG_SETUP           (DSL_CMD_BASE + 16)
#define DSL_CMD_SET_STATUS_BUFFER    (DSL_CMD_BASE + 30)
#define DSL_CMD_AFE_TEST             (DSL_CMD_BASE + 31)
#define DSL_CMD_I432_RESET           (DSL_CMD_BASE + 32) /* link-layer reset   */
#define DSL_CMD_WRITE_AFE_REG        (DSL_CMD_BASE + 35)
#define DSL_CMD_READ_AFE_REG         (DSL_CMD_BASE + 36)
#define DSL_CMD_PWR_MGR              (DSL_CMD_BASE + 40)
#define DSL_CMD_SHUTDOWN_6306        (DSL_CMD_BASE + 68)
/* Host-side handler table is 38 wide (0x100..0x125), but the flattener
 * (FlattenCommand) serializes opcodes 0x103..0x138. Of those 54,
 * 42 use the plain 8-byte record {u32 opcode, u32 param.value}; only 11 have
 * custom packing: 0x103 0x106 0x110 0x117 0x11e 0x11f 0x125 0x128 0x12d
 * 0x136/0x138 0x137. */
#define DSL_CMD_FLATTEN_FIRST        0x103
#define DSL_CMD_FLATTEN_LAST         0x138

/* START_PHYSICAL_LAYER (0x103) wire layout, words. F = PHY
 * feature word (adslCorePhyDesc+0x1c) learned from the OEM-data handshake:
 *  w0 op | w1 p+0x04 | w2 p+0x08 (mode bitmap) | w3 u8 p+0x56 | w4 u16 p+0x54
 *  [F&0x001] 5w | [F&0x00a] 5w | [F&0x020] 5w  (u16 x4 + u32 band blocks)
 *  4w: p+0x10, p+0x0c, p+0x14, u16 p+0x1c
 *  [F&0x020] p+0x5c | [F&0x400 && w2&0x02000000] p+0x60 */
#define XDSL_PHYFEAT_BLK_A           0x001
#define XDSL_PHYFEAT_BLK_B           0x00a
#define XDSL_PHYFEAT_BLK_C           0x020
#define XDSL_PHYFEAT_EXTRA_GAP       0x010
#define XDSL_PHYFEAT_TAIL            0x400
#define XDSL_PHYFEAT_ALT_LAYOUT      0x100 /* inserts 4 words at w5..w8: u16 p+0x4c,
					    * +0x4e,+0x50,+0x52; gated blocks follow at w9 */
/* LIVE feature word on Achilles' PHY (A2pv6F039x6): F = 0x0001B7B1
 * -> ALT_LAYOUT, TAIL(0x400), BLK_C(0x20), EXTRA_GAP(0x10), BLK_A(0x1) set. */

/* ---- dslStatusCode: PHY->host status records (UnflattenStatus) ----
 * word0 = code; low 28 bits are the code, top 4 bits flags (line id?).
 * 31 of 48 codes (0x101..0x130) are plain {code, value} (8 B). Layouts we
 * decoded for the ones bring-up needs:
 *   0x102 TRAINING      {code, state, value}                         12 B
 *   0x110 PRINTF        {code, fmt_ptr(PHY view), n, args[n]}        12+4n
 *   0x112 EXCEPTION     {code, regs[31] .. , n @+0x80, words[n] @+0x84}
 *   0x116 OEM_DATA_ADDR {code, phy_addr}; host translates via xface->sdram_base
 * Other custom-layout codes (not yet decoded): 0x101 0x103 0x106 0x10c
 * 0x10f 0x114 0x117 0x11e 0x120 0x121 0x128 0x12f 0x130.
 * Names from SoftDsl.h (reference only); layouts from our disasm.
 */
#define DSL_STATUS_CODE_MASK         0x0FFFFFFFu
#define DSL_ST_ATM                   0x101
#define DSL_ST_TRAINING              0x102
#define DSL_ST_CONNECT_INFO          0x103
#define DSL_ST_DSP_CONTROL           0x10c  /* carries AFE ExtLD6303 requests */
#define DSL_ST_G997                  0x10f
#define DSL_ST_PRINTF                0x110
#define DSL_ST_EXCEPTION             0x112
#define DSL_ST_OEM_DATA_ADDR         0x116  /* the handshake (milestone M3)   */
#define DSL_TRAIN_STARTED_G994P1     0      /* kDslStartedG994p1 (training state) */
#define DSL_ST_VECT_ERR_SAMPLES      0x196  /* 406 kDslVectoringErrorSamples */
#define DSL_ST_VECT_MAC              0x19d  /* 413 kVectoringMacAddress      */
#define DSL_ST_STATUS_BUF_CHANGE     0x12f

/* G.993.5 backchannel framing (Lantiq ltq-vectoring erb_head, GPL) */
#define XDSL_ERB_HDR_LEN             13     /* LLC/SNAP(8) + line,sync,seg(5) */
#define XDSL_ERB_MAX_SEG             1019   /* 1024 - 5                       */
#define XDSL_ERB_MAX_BYTES           0x4000
#define XDSL_PTM_IFNAME              "ptm0"
#define DSL_ST_CMD_BUF_CHANGE        0x130

/* AFE (external BCM6303/6306 line driver) config handshake sub-codes.
 * disasm: XdslCoreConfigExtAFELD6303 / spiTo6306Write; sub-codes from
 */
#define DSL_DRVCFG_EXT_LD6303        8   /* PHY asks host to config 6303 AFE   */
#define DSL_DRVCFG_SET_LD6303_DATA   12  /* host->PHY: param1/2 = hi/lo config */
#define DSL_DRVCFG_RESET_6306        7

/* PHY feature bitmap (AdslXfaceData.h, reference) */
#define XDSL_FEAT_ANNEX_A            0
#define XDSL_FEAT_VDSL_G993P2        10
#define XDSL_FEAT_BONDING            11
#define XDSL_FEAT_VDSL_30A           12
#define XDSL_FEAT_6306               13

/* traffic type (bcmxdsl.h, DUAL/GPL) */
enum xdsl_traffic_type { XDSL_TRAFFIC_INACTIVE = 0, XDSL_TRAFFIC_ATM, XDSL_TRAFFIC_PTM };

#endif /* _BCM63XX_XDSL_REGS_H */
