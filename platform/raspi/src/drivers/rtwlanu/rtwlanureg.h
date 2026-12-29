//
// rtwlanureg.h
//
// Realtek RTL8188EU / RTL8188FTV (RTL8188FU) registers used by the USB Wi-Fi
// driver (rtwlanu.dll). Names and values come from OpenBSD r92creg.h (ISC
// licence, notice below); the eFuse map offsets from the r88e_rom / r88f_rom
// layouts there and in FreeBSD r88e_rom_image.h (BSD licence).
//
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2015 Stefan Sperling <stsp@openbsd.org>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
//
#ifndef __RTWLANUREG_H__
#define __RTWLANUREG_H__

// USB IDs
#define RTWN_VID_REALTEK        0x0BDA
#define RTWN_PID_RTL8188EU      0x8179
#define RTWN_PID_RTL8188FTV     0xF179

// Vendor control request for register access: wValue = register address,
// wIndex = 0, wLength = 1..254 bytes (little endian).
#define RTWN_REQ_REGS           0x05

//
// MAC registers (W1-W2 subset)
//
#define R92C_SYS_ISO_CTRL       0x000   // 16 bit
#define R92C_SYS_FUNC_EN        0x002   // 16 bit
#define R92C_APS_FSMCO          0x004
#define R92C_SYS_CLKR           0x008   // 16 bit
#define R92C_LPLDO_CTRL         0x023   // 8 bit
#define R92C_AFE_XTAL_CTRL      0x024
#define R92C_EFUSE_CTRL         0x030
#define R92C_EFUSE_TEST         0x034
#define R92C_MCUFWDL            0x080
#define R92C_EFUSE_ACCESS       0x0CF   // 8 bit
#define R92C_SYS_CFG            0x0F0
#define R92C_CR                 0x100   // 16 bit

// R92C_SYS_ISO_CTRL
#define R92C_SYS_ISO_CTRL_PWC_EV12V     0x8000

// R92C_SYS_FUNC_EN
#define R92C_SYS_FUNC_EN_BBRSTB         0x0001
#define R92C_SYS_FUNC_EN_BB_GLB_RST     0x0002
#define R92C_SYS_FUNC_EN_CPUEN          0x0400
#define R92C_SYS_FUNC_EN_ELDR           0x1000

// R92C_APS_FSMCO
#define R92C_APS_FSMCO_APFM_ONMAC       0x00000100
#define R92C_APS_FSMCO_AFSM_HSUS        0x00000800
#define R92C_APS_FSMCO_AFSM_PCIE        0x00001000
#define R92C_APS_FSMCO_APDM_HPDN        0x00008000
#define R92C_APS_FSMCO_SUS_HOST         0x00020000

// R92C_LPLDO_CTRL
#define R92C_LPLDO_CTRL_SLEEP           0x10

// R92C_MCUFWDL
#define R92C_MCUFWDL_EN                 0x00000001
#define R92C_MCUFWDL_RDY                0x00000002
#define R92C_MCUFWDL_CHKSUM_RPT         0x00000004
#define R92C_MCUFWDL_WINTINI_RDY        0x00000040
#define R92C_MCUFWDL_RAM_DL_SEL         0x00000080  // 1: RAM, 0: ROM
#define R92C_MCUFWDL_PAGE_M             0x00070000
#define R92C_MCUFWDL_PAGE_S             16
#define R92C_MCUFWDL_ROM_DLEN           0x00080000

// R92C_CR
#define R92C_CR_HCI_TXDMA_EN            0x0001
#define R92C_CR_HCI_RXDMA_EN            0x0002
#define R92C_CR_TXDMA_EN                0x0004
#define R92C_CR_RXDMA_EN                0x0008
#define R92C_CR_PROTOCOL_EN             0x0010
#define R92C_CR_SCHEDULE_EN             0x0020
#define R92C_CR_ENSEC                   0x0200
#define R92C_CR_CALTMR_EN               0x0400

//
// 8051 firmware: an optional 32-byte header (signature >> 4 = chip, e.g.
// 0x88E), then the code, downloaded in 4 KB pages through a window at
// 0x1000 (page selected in MCUFWDL), at most 196 bytes per vendor request.
//
#define RTWN_FW_START_ADDR      0x1000
#define RTWN_FW_PAGE_SIZE       4096
#define RTWN_FW_MAX_BLOCK_SIZE  196
#define RTWN_FW_MAX_SIZE        0x8000  // including the header (8188F: 21020 bytes)
#define RTWN_FW_HDR_SIZE        32
#define R88E_FW_SIGNATURE       0x88E

// R92C_SYS_CLKR
#define R92C_SYS_CLKR_ANA8M             0x0002
#define R92C_SYS_CLKR_LOADER_EN         0x0020

// R92C_EFUSE_CTRL
#define R92C_EFUSE_CTRL_DATA_M          0x000000FF
#define R92C_EFUSE_CTRL_ADDR_M          0x0003FF00
#define R92C_EFUSE_CTRL_ADDR_S          8
#define R92C_EFUSE_CTRL_VALID           0x80000000

// R92C_EFUSE_TEST
#define R92C_EFUSE_TEST_SEL_M           0x00000300

// R92C_EFUSE_ACCESS
#define R92C_EFUSE_ACCESS_OFF           0x00
#define R92C_EFUSE_ACCESS_ON            0x69

// R92C_SYS_CFG
#define R92C_SYS_CFG_CHIP_VER_RTL_M     0x0000F000
#define R92C_SYS_CFG_CHIP_VER_RTL_S     12
#define R92C_SYS_CFG_VENDOR_UMC         0x00080000
#define R92C_SYS_CFG_TRP_VAUX_EN        0x00800000  // set on test chips

//
// eFuse
//
// The physical eFuse is a list of packets: a header byte (or two with the
// extended header: low 5 bits of the first byte 0x0F) giving a section
// offset (8 bytes each) and a word-enable mask (bit set = word absent),
// followed by the present words. 0xFF ends the list. The packets build the
// 512-byte logical map below.
//
#define R88E_EFUSE_PHYS_LEN     256     // RTL8188EU physical eFuse
#define R88F_EFUSE_PHYS_LEN     512     // RTL8188FU physical eFuse
#define RTWN_EFUSE_MAP_LEN      512     // logical map, both chips

// Logical map offsets, the same on RTL8188EU and RTL8188FU (USB layout)
#define RTWN_ROM_ID             0x000   // 16 bit, 0x8129 when programmed
#define RTWN_ROM_CHANNEL_PLAN   0x0B8
#define RTWN_ROM_XTAL           0x0B9   // crystal cap
#define RTWN_ROM_THERMAL        0x0BA
#define RTWN_ROM_RF_BOARD_OPT   0x0C1
#define RTWN_ROM_VERSION        0x0C4
#define RTWN_ROM_CUSTOMER_ID    0x0C5
#define RTWN_ROM_VID            0x0D0   // 16 bit
#define RTWN_ROM_PID            0x0D2   // 16 bit
#define RTWN_ROM_MACADDR        0x0D7   // 6 bytes

#define RTWN_ROM_ID_VALUE       0x8129

//
// W3: MAC, DMA, baseband (BB) and RF setup, receive path
//
#define R92C_SYS_FUNC_EN_USBA           0x0004
#define R92C_SYS_FUNC_EN_USBD           0x0010
#define R92C_SYS_FUNC_EN_DIO_RF         0x2000

#define R92C_CR_MACTXEN                 0x0040
#define R92C_CR_MACRXEN                 0x0080

#define R92C_RF_CTRL            0x01F   // 8 bit
#define R92C_RF_CTRL_EN                 0x01
#define R92C_RF_CTRL_RSTB               0x02
#define R92C_RF_CTRL_SDMRSTB            0x04
#define R92C_AFE_XTAL_CTRL_ADDR_M       0x007FF800
#define R92C_AFE_XTAL_CTRL_ADDR_S       11
#define R92C_GPIO_MUXCFG        0x040
#define R92C_GPIO_MUXCFG_ENBT           0x0020

#define R88E_HIMR               0x0B0
#define R88E_HISR               0x0B4
#define R88E_HIMRE              0x0B8
#define R88E_HISRE              0x0BC
#define R88E_HIMR_CPWM                  0x00000100
#define R88E_HIMR_CPWM2                 0x00000200
#define R88E_HIMR_TBDER                 0x04000000
#define R88E_HIMR_PSTIMEOUT             0x20000000
#define R88E_HIMRE_RXFOVW               0x00000100
#define R88E_HIMRE_TXFOVW               0x00000200
#define R88E_HIMRE_RXERR                0x00000400
#define R88E_HIMRE_TXERR                0x00000800

#define R92C_MSR                0x102   // 8 bit
#define R92C_MSR_NETTYPE_MASK           0x03
#define R92C_MSR_NETTYPE_NOLINK         0x00
#define R92C_MSR_NETTYPE_INFRA          0x02
#define R92C_PBP                0x104   // 8 bit
#define R92C_PBP_128                    1
#define R92C_PBP_PSRX_S                 0
#define R92C_PBP_PSTX_S                 4
#define R92C_TRXDMA_CTRL        0x10C   // 16 bit
#define R92C_TRXDMA_CTRL_RXDMA_AGG_EN   0x0004
#define R92C_TRXDMA_CTRL_QMAP_M         0xFFF0
#define R92C_TRXDMA_CTRL_QMAP_HQ        0xFFF0
#define R92C_TRXDMA_CTRL_QMAP_HQ_NQ     0xFAF0
#define R92C_TRXDMA_CTRL_QMAP_3EP       0xF5B0
#define R92C_TRXFF_BNDY         0x114
#define R92C_LLT_INIT           0x1E0
#define R92C_LLT_INIT_DATA_M            0x000000FF
#define R92C_LLT_INIT_ADDR_S            8
#define R92C_LLT_INIT_ADDR_M            0x0000FF00
#define R92C_LLT_INIT_OP_S              30
#define R92C_LLT_INIT_OP_M              0xC0000000
#define R92C_LLT_INIT_OP_NO_ACTIVE      0
#define R92C_LLT_INIT_OP_WRITE          1
#define R92C_RQPN               0x200
#define R92C_RQPN_HPQ_S                 0
#define R92C_RQPN_LPQ_S                 8
#define R92C_RQPN_PUBQ_S                16
#define R92C_RQPN_LD                    0x80000000
#define R92C_TDECTRL            0x208
#define R92C_TDECTRL_BLK_DESC_NUM_M     0x000000F0
#define R92C_TDECTRL_BLK_DESC_NUM_S     4
#define R92C_TXDMA_OFFSET_CHK   0x20C
#define R92C_TXDMA_OFFSET_CHK_DROP_DATA_EN 0x00000200
#define R92C_RQPN_NPQ           0x214   // 8 bit
#define R92C_RXDMA_AGG_PG_TH    0x280
#define R92C_FWHW_TXQ_CTRL      0x420
#define R92C_FWHW_TXQ_CTRL_AMPDU_RTY_NEW 0x80
#define R92C_HWSEQ_CTRL         0x423
#define R92C_TXPKTBUF_BCNQ_BDNY 0x424
#define R92C_TXPKTBUF_MGQ_BDNY  0x425
#define R92C_RL                 0x42A   // 16 bit
#define R92C_RL_SRL_S                   8
#define R92C_RL_LRL_S                   0
#define R92C_RRSR               0x440
#define R92C_RRSR_RATE_BITMAP_M         0x000FFFFF
#define R92C_RRSR_RATE_CCK_ONLY_1M      0x000FFFF1
#define R92C_TXPKTBUF_WMAC_LBK_BF_HD 0x45D
#define R92C_MAX_AGGR_NUM       0x4CA
#define R88E_TX_RPT_CTRL        0x4EC
#define R88E_TX_RPT_CTRL_EN             0x01
#define R92C_BCNTCFG            0x510
#define R92C_SLOT               0x51B   // 8 bit, slot time in us
#define R92C_TXPAUSE            0x522
#define R92C_TXPAUSE_ALL                0xFF
#define R92C_TXPAUSE_AC                 0x0F
#define R92C_TXPAUSE_MGT                0x10
#define R92C_TXPAUSE_HIGH               0x20
#define R92C_TBTT_PROHIBIT      0x540
#define R92C_BCN_CTRL           0x550
#define R92C_BCN_CTRL_EN_BCN            0x08
#define R92C_BCN_CTRL_DIS_TSF_UDT0      0x10
#define R92C_BCN_INTERVAL       0x554   // 16 bit, TU
#define R92C_DRVERLYINT         0x558
#define R92C_DRVERLYINT_INIT_TIME       0x05
#define R92C_BCNDMATIM          0x559
#define R92C_BCNDMATIM_INIT_TIME        0x02
#define R92C_BWOPMODE           0x603
#define R92C_BWOPMODE_20MHZ             0x04
#define R92C_RCR                0x608
#define R92C_RCR_AAP                    0x00000001
#define R92C_RCR_APM                    0x00000002
#define R92C_RCR_AM                     0x00000004
#define R92C_RCR_AB                     0x00000008
#define R92C_RCR_CBSSID_DATA            0x00000040
#define R92C_RCR_ACRC32                 0x00000100
#define R92C_RCR_AMF                    0x00002000
#define R92C_RCR_HTC_LOC_CTRL           0x00004000
#define R92C_RCR_APP_PHYSTS             0x10000000
#define R92C_RCR_APP_ICV                0x20000000
#define R92C_RCR_APP_MIC                0x40000000
#define R92C_RX_DRVINFO_SZ      0x60F
#define R92C_MACID              0x610
#define R92C_BSSID              0x618
#define R92C_MAR                0x620
#define R92C_ACKTO              0x640
#define R92C_CAMCMD             0x670
#define R92C_CAMCMD_ADDR_M              0x0000FFFF
#define R92C_CAMCMD_WRITE               0x00010000
#define R92C_CAMCMD_CLR                 0x40000000
#define R92C_CAMCMD_POLLING             0x80000000
#define R92C_CAMWRITE           0x674
#define R92C_SECCFG             0x680
#define R92C_SECCFG_TXUCKEY_DEF         0x0001
#define R92C_SECCFG_RXUCKEY_DEF         0x0002
#define R92C_SECCFG_TXENC_ENA           0x0004
#define R92C_SECCFG_RXENC_ENA           0x0008
#define R92C_SECCFG_TXBCKEY_DEF         0x0040
#define R92C_SECCFG_RXBCKEY_DEF         0x0080
// Key table (CAM), written through CAMWRITE + CAMCMD: 8 dwords per entry
// (CTL0, CTL1 = MAC address bytes 2-5, 4 key dwords, 2 more). Entries 0-3
// hold the group keys by key index, entry 4 the pairwise key (OpenBSD).
#define R92C_CAM_CTL0(e)        ((e) * 8 + 0)
#define R92C_CAM_CTL1(e)        ((e) * 8 + 1)
#define R92C_CAM_KEY(e, i)      ((e) * 8 + 2 + (i))
#define R92C_CAM_CTL6(e)        ((e) * 8 + 6)
#define R92C_CAM_CTL7(e)        ((e) * 8 + 7)
#define R92C_CAM_KEYID_S                0
#define R92C_CAM_ALGO_S                 2
#define R92C_CAM_ALGO_AES               4
#define R92C_CAM_VALID                  0x00008000
#define R92C_CAM_MACLO_S                16
#define R92C_RXFLTMAP0          0x6A0
#define R92C_RXFLTMAP1          0x6A2
#define R92C_RXFLTMAP1_BAR              0x0100  // control subtype 8: block ack request
#define R92C_RXFLTMAP2          0x6A4
#define R92C_USB_SPECIAL_OPTION 0xFE55
#define R92C_USB_SPECIAL_OPTION_INT_BULK_SEL 0x10

// RTL8188EU TX packet buffer layout (OpenBSD if_urtwn.c)
#define R88E_HQ_NPAGES          0
#define R88E_LQ_NPAGES          9
#define R88E_NQ_NPAGES          0
#define R88E_TXPKTBUF_COUNT     177
#define R88E_TX_PAGE_COUNT      168
#define R88E_MAX_RX_DMA_SIZE    0x2400

// Baseband registers (32 bit, same vendor request)
#define R92C_FPGA0_RFMOD        0x800
#define R92C_RFMOD_40MHZ                0x00000001
#define R92C_RFMOD_CCK_EN               0x01000000
#define R92C_RFMOD_OFDM_EN              0x02000000
#define R92C_HSSI_PARAM1(c)     (0x820 + (c) * 8)
#define R92C_HSSI_PARAM1_PI             0x00000100
#define R92C_HSSI_PARAM2(c)     (0x824 + (c) * 8)
#define R92C_HSSI_PARAM2_CCK_HIPWR      0x00000200
#define R92C_HSSI_PARAM2_ADDR_LENGTH    0x00000400
#define R92C_HSSI_PARAM2_DATA_LENGTH    0x00000800
#define R92C_HSSI_PARAM2_READ_ADDR_M    0x7F800000
#define R92C_HSSI_PARAM2_READ_ADDR_S    23
#define R92C_HSSI_PARAM2_READ_EDGE      0x80000000
#define R92C_LSSI_PARAM(c)      (0x840 + (c) * 4)
#define R88E_LSSI_PARAM_ADDR_M          0x0FF00000
#define R88E_LSSI_PARAM_ADDR_S          20
#define R92C_LSSI_PARAM_DATA_M          0x000FFFFF
#define R92C_FPGA0_RFIFACEOE(c) (0x860 + (c) * 4)
#define R92C_FPGA0_RFIFACESW(i) (0x870 + (i) * 4)
#define R92C_LSSI_READBACK(c)   (0x8A0 + (c) * 4)
#define R92C_HSPI_READBACK(c)   (0x8B8 + (c) * 4)
#define R92C_LSSI_READBACK_DATA_M       0x000FFFFF
#define R92C_FPGA1_RFMOD        0x900
#define R92C_CCK0_AFESETTING    0xA04
#define R92C_CCK0_FAREPORT      0xA2C       // CCK false alarm counter hold/reset
#define R92C_CCK0_FACNT_UPPER   0xA58       // bits 31:24 = count bits 15:8
#define R92C_CCK0_FACNT_LOWER   0xA5C       // bits 7:0 = count bits 7:0
#define R92C_CONFIG_ANT(c)      (0xB68 + (c) * 4)
#define R92C_OFDM0_LSTF         0xC00       // bit 31: hold OFDM FA counters
#define R92C_OFDM0_TRXPATHENA   0xC04
#define R92C_OFDM0_TRMUXPAR     0xC08
#define R92C_OFDM0_TRSWISOLATION 0xC0C      // bit 31: reset OFDM FA counters
#define R92C_OFDM0_RXIQIMBALANCE(c) (0xC14 + (c) * 8)
#define R92C_OFDM0_ECCATHRESHOLD 0xC4C
#define R92C_OFDM0_AGCCORE1(c)  (0xC50 + (c) * 8)
#define R92C_OFDM0_AGCCORE1_IGI_M       0x0000007F  // initial gain index
#define R92C_OFDM0_AGCRSSITABLE 0xC78
#define R92C_OFDM0_TXIQIMBALANCE(c) (0xC80 + (c) * 8)
#define R92C_OFDM0_TXAFE(c)     (0xC94 + (c) * 8)
#define R92C_OFDM0_RXIQEXTANTA  0xCA0
#define R92C_OFDM0_FRAMESYNC    0xCF0       // FA: fast fsync 15:0, SB search 31:16
#define R92C_OFDM1_LSTF         0xD00       // bit 31 hold, bit 27 reset FA counters
#define R92C_OFDM_PHYCNT1       0xDA0       // FA: parity fail 31:16
#define R92C_OFDM_PHYCNT2       0xDA4       // FA: rate illegal 15:0, CRC8 31:16
#define R92C_OFDM_PHYCNT3       0xDA8       // FA: MCS fail 15:0

// Transmit power per rate (baseband, chain A), 6-bit values
#define R92C_TXAGC_RATE18_06    0xE00       // OFDM 6, 9, 12, 18: bytes 0..3
#define R92C_TXAGC_RATE54_24    0xE04       // OFDM 24, 36, 48, 54
#define R92C_TXAGC_A_CCK1_MCS32 0xE08       // CCK 1M: bits 15:8
#define R92C_TXAGC_MCS03_MCS00  0xE10
#define R92C_TXAGC_MCS07_MCS04  0xE14
#define R92C_TXAGC_B_CCK11_A_CCK2_11 0x86C  // CCK 2M 15:8, 5.5M 23:16, 11M 31:24
#define R92C_MAX_TX_PWR                 0x3F

// IQ calibration (chain 0)
#define R92C_FPGA0_IQK          0xE28
#define R92C_TX_IQK_TONE(c)     (0xE30 + (c) * 32)
#define R92C_RX_IQK_TONE(c)     (0xE34 + (c) * 32)
#define R92C_TX_IQK_PI(c)       (0xE38 + (c) * 32)
#define R92C_RX_IQK_PI(c)       (0xE3C + (c) * 32)
#define R92C_TX_IQK             0xE40
#define R92C_RX_IQK             0xE44
#define R92C_IQK_AGC_PTS        0xE48
#define R92C_IQK_AGC_RSP        0xE4C
#define R92C_TX_POWER_IQK_BEFORE(c) (0xE94 + (c) * 32)
#define R92C_TX_POWER_IQK_AFTER(c)  (0xE9C + (c) * 32)
#define R92C_RX_POWER_IQK_BEFORE(c) (0xEA4 + (c) * 32)
#define R92C_RX_POWER_IQK_AFTER(c)  (0xEAC + (c) * 32)
#define R92C_POWER_IQK_RESULT_M         0x03FF0000
#define R92C_POWER_IQK_RESULT_S         16

// RF registers (20 bit, through LSSI)
#define R92C_RF_CHNLBW          0x18
#define R92C_RF_CHNLBW_LCSTART          0x08000
#define R88E_RF_CHNLBW_BW20             0x00C00
#define R92C_RF_RCK_OS          0x30
#define R92C_RF_TXPA_G(i)       (0x31 + (i))
#define R88E_RF_WE_LUT          0xEF
#define R88F_RF_TXM_IDAC        0x08    // LO leakage calibration result
#define R88F_RF_PAD_TXG         0x56
#define R88F_RF_PATH            0xB0
#define R88F_RF_GAIN_CCA        0xDF

//
// USB receive descriptor (24 bytes) in front of every frame, followed by
// INFOSZ * 8 bytes of PHY status, then the 802.11 frame. Several frames
// may share one bulk transfer (PKTCNT in the first descriptor); each
// descriptor + PHY status + frame is padded to 128 bytes on the RTL8188EU.
//
#define RTWN_RX_DESC_SIZE       24
#define R92C_RXDW0_PKTLEN_M             0x00003FFF
#define R92C_RXDW0_CRCERR               0x00004000
#define R92C_RXDW0_ICVERR               0x00008000
#define R92C_RXDW0_INFOSZ_M             0x000F0000
#define R92C_RXDW0_INFOSZ_S             16
#define R92C_RXDW0_CIPHER_M             0x00700000  // security type of the frame
#define R92C_RXDW0_CIPHER_S             20
#define R92C_RXDW0_PHYST                0x04000000
#define R92C_RXDW0_SWDEC                0x08000000  // not decrypted by the chip (verified)
#define R92C_RXDW2_PKTCNT_M             0x00FF0000
#define R92C_RXDW2_PKTCNT_S             16
#define R92C_RXDW3_RATE_M               0x0000003F  // 0-3 CCK, 4-11 OFDM
#define R92C_RXDW3_HT                   0x00000040  // RATE is an HT MCS
#define R88E_RXDW3_RPT_M                0x0000C000
#define R88E_RXDW3_RPT_S                14
#define R88E_RXDW3_RPT_RX               0
#define R88E_RXDW3_RPT_TX1              1           // TX report (r88e_tx_rpt_ccx)

// TX reports (OpenBSD r92creg.h): RTL8188E r88e_tx_rpt_ccx after the RX
// descriptor; RTL8188F C2H event (id, sequence) + r92e_c2h_tx_rpt.
#define R88E_RPTB1_PKT_OK               0x40
#define R88E_RPTB2_RETRY_CNT_M          0x3F
#define R92C_C2HEVT_TX_REPORT           3
#define R92E_RPTB0_LIFE_EXPIRE          0x40
#define R92E_RPTB0_RETRY_OVER           0x80
#define R92E_RPTB2_RETRY_CNT_M          0x3F
#define R88E_RX_ALIGN           128

// PHY status (r88e_rx_phystat) byte offsets used for the RSSI
#define R88E_PHYST_SQ_RPT       4
#define R88E_PHYST_AGC_RPT      5

// eFuse map: transmit power (r88e_rom). CCK index per channel group
// (1-2, 3-5, 6-8, 9-11, 12-13, 14), HT40 index per group (1-5), then the
// HT20 (high nibble) and OFDM (low nibble) differences, signed 4 bit.
#define R88E_ROM_CCK_TX_PWR     0x010   // 6 bytes
#define R88E_ROM_HT40_TX_PWR    0x016   // 5 bytes
#define R88E_ROM_TX_PWR_DIFF    0x01B

//
// USB transmit descriptor (32 bytes) in front of every frame (struct
// r92c_tx_desc_usb, the layout the RTL8188EU uses). The checksum is the XOR
// of the first 16 little-endian 16-bit words, stored at byte 28.
//
#define RTWN_TX_DESC_SIZE       32
#define RTWN_TXDESC_SUM_WORDS   16
#define RTWN_TXDESC_SUM_OFFSET  28
#define R92C_TXDW0_PKTLEN_M             0x0000FFFF
#define R92C_TXDW0_OFFSET_S             16
#define R92C_TXDW0_BMCAST               0x01000000
#define R92C_TXDW0_LSG                  0x04000000
#define R92C_TXDW0_FSG                  0x08000000
#define R92C_TXDW0_OWN                  0x80000000
#define R88E_TXDW1_MACID_M              0x0000003F
#define R92C_TXDW1_QSEL_S               8
#define R92C_TXDW1_QSEL_BE              0x00
#define R92C_TXDW1_QSEL_MGNT            0x12
#define R92C_TXDW1_RAID_S               16
#define R92C_TXDW1_CIPHER_AES           0x00C00000  // CIPHER field (bits 22-23) = 3
#define R92C_RAID_11BGN                 0
#define R92C_RAID_11GN                  1
#define R92C_RAID_11BG                  4
#define R92C_RAID_11B                   6
#define R88E_TXDW2_AGGEN                0x00001000  // A-MPDU aggregation (FreeBSD r88e_tx_desc.h)
#define R88E_TXDW2_AGGBK                0x00010000  // no A-MPDU aggregation
#define R92C_TXDW2_AMPDU_DEN_S          20          // minimum MPDU spacing
#define R92C_TXDW2_CCX_RPT              0x00080000  // ask for a TX report
#define R92C_TXDW3_SEQ_S                16          // sequence number (12 bits)
#define R92C_TXDW3_HWSEQEN              0x80000000  // in the dword at byte 12
#define R92C_TXDW4_RTSRATE_S            0
#define R92C_TXDW4_QOS                  0x00000040
#define R92C_TXDW4_HWSEQ                0x00000080
#define R92C_TXDW4_DRVRATE              0x00000100
#define R92C_TXDW4_RTSEN                0x00001000
#define R92C_TXDW4_HWRTSEN              0x00002000
#define R92C_TXDW5_DATARATE_M           0x0000003F  // 0-3 CCK 1-11M, 4-11 OFDM 6-54M
// Data frames: the rate fallback limits OpenBSD urtwn_tx_fill_desc sets
// (0x0001ff00: data rate fallback limit 0x1F, RTS rate fallback limit 0xF)
#define R92C_TXDW5_FB_LIMITS            0x0001FF00
#define R92C_TXDW5_SGI                  0x00000040  // short guard interval
#define R92C_TXDW6_MAX_AGG_S            11          // frames per A-MPDU / 2 (5 bits)

//
// W7: RTL8188FTV (RTL8188FU). Values from OpenBSD r92creg.h / if_urtwn.c.
//
#define R88F_FW_SIGNATURE       0x88F
#define R92C_RSV_CTRL           0x01C   // 16 bit
#define R92C_RSV_CTRL_R_DIS_PRST_0      0x0020
#define R92C_RSV_CTRL_R_DIS_PRST_1      0x0040
#define R88E_RSV_CTRL_MIO_EN            0x0100  // MCU IO wrapper
#define R92C_AFE_LDO_CTRL       0x027   // 8 bit
#define R88F_USB_APHY_LDO       0x0C4   // 8 bit, bit 4: USB APHY LDO in suspend
#define R92C_APS_FSMCO_APFM_RSM         0x00000400
#define R92C_HMETFR             0x1CC
#define R92E_AUTO_LLT           0x224
#define R92E_AUTO_LLT_EN                0x00010000
#define R92E_DWBCN1_CTRL        0x228
#define R92E_RXDMA_PRO          0x290
#define R92E_RXDMA_PRO_DMA_MODE         0x02
#define R88F_AMPDU_MAX_TIME     0x456
#define R92C_AGGLEN_LMT         0x458
#define R92C_FAST_EDCA_CTRL     0x460
#define R88F_HT_SINGLE_AMPDU    0x4C7
#define R88F_HT_SINGLE_AMPDU_EN         0x80
#define R92C_PIFS               0x512
#define R92C_USTIME_TSF         0x55C
#define R88F_RX_PKT_LIMIT       0x60C
#define R88F_USTIME_EDCA        0x638
#define R92C_RESP_SIFS_CCK      0x63C
#define R92C_RESP_SIFS_OFDM     0x63E
#define R92C_OFDM0_RXAFE        0xC10
#define R92C_OFDM0_TX_PSDO_NOISE_WEIGHT 0xCE4
#define R88F_RX_DFIR            0x954
#define R88F_PATH_SWITCH        0x948
#define R92C_PBP_256            2

// TX/RX queue pages (if_urtwn.c R88F_*)
#define R88F_HQ_NPAGES          12
#define R88F_LQ_NPAGES          2
#define R88F_NQ_NPAGES          2
#define R88F_TX_PAGE_COUNT      247
#define R88F_MAX_RX_DMA_SIZE    0x3F80

// RX: frames are padded to 8 bytes; rate is 7 bits (0-3 CCK, 4-11 OFDM,
// 12+ MCS); C2H reports (TX reports) are flagged in dword 2.
#define R88F_RX_ALIGN           8
#define R92E_RXDW2_RPT_C2H              0x10000000
#define R92E_RXDW3_RATE_M               0x0000007F

// TX: the 40-byte "gen2" descriptor (struct r92e_tx_desc_usb): dwords 0-6,
// the 16-bit checksum at byte 28 (same XOR over the first 32 bytes), dword 7
// (HWSEQEN in bit 15), the 16-bit sequence word at byte 36.
#define RTWN_TX_DESC_SIZE_GEN2  40
#define R92E_RAID_11BGN                 3           // one stream, 20 MHz (FreeBSD r12a_tx_desc.h)
#define R92E_RAID_11GN                  5
#define R92E_RAID_11BG                  6
#define R92E_RAID_11B                   8
#define R92E_TXDW3_DRVRATE              0x00000100
#define R92E_TXDW3_RTSEN                0x00001000
#define R92E_TXDW3_HWRTSEN              0x00002000
#define R92E_TXDW3_MAX_AGG_S            17          // frames per A-MPDU / 2 (5 bits)
#define R92E_TXDW4_DATARATE_M           0x0000007F
#define R92E_TXDW4_DATARATEFB_S         8
#define R92E_TXDW4_RTSRATE_S            24
#define R92E_TXDW5_SGI                  0x00000010
#define R92E_TXSEQ_S                    12          // in the dword at byte 36
#define R92E_TXDW7_HWSEQEN              0x00008000

#endif // __RTWLANUREG_H__
