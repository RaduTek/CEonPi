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
#define RTWN_FW_MAX_SIZE        0x4000  // including the header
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

#endif // __RTWLANUREG_H__
