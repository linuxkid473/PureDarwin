// Command words as the Arasan CMDTM register wants them; the SDHOST backend reads the same fields.
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#ifndef PDBCM2835SD_REGS_H
#define PDBCM2835SD_REGS_H

/* CMDTM */
#define kCMD_INDEX_SHIFT        24
#define kCMD_ISDATA             (1u << 21)
#define kCMD_IXCHK_EN           (1u << 20)
#define kCMD_CRCCHK_EN          (1u << 19)
#define kCMD_RSPNS_NONE         (0u << 16)
#define kCMD_RSPNS_136          (1u << 16)
#define kCMD_RSPNS_48           (2u << 16)
#define kCMD_RSPNS_48B          (3u << 16)
#define kTM_MULTI_BLOCK         (1u << 5)
#define kTM_DAT_DIR_CARD_TO_HOST (1u << 4)
#define kTM_AUTO_CMD12          (1u << 2)
#define kTM_BLKCNT_EN           (1u << 1)

/*
 * Command encodings. The response-type flags are part of the command word
 * because the controller needs to be told what to expect; getting them wrong
 * makes the block behave erratically rather than reporting an error.
 */
#define CMD(idx, flags)         (((uint32_t)(idx) << kCMD_INDEX_SHIFT) | (flags))
#define kCMD_GO_IDLE            CMD(0,  kCMD_RSPNS_NONE)
#define kCMD_ALL_SEND_CID       CMD(2,  kCMD_RSPNS_136 | kCMD_CRCCHK_EN)
#define kCMD_SEND_REL_ADDR      CMD(3,  kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN)
#define kCMD_SELECT_CARD        CMD(7,  kCMD_RSPNS_48B | kCMD_CRCCHK_EN | kCMD_IXCHK_EN)
#define kCMD_SEND_IF_COND       CMD(8,  kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN)
#define kCMD_SEND_CSD           CMD(9,  kCMD_RSPNS_136 | kCMD_CRCCHK_EN)
#define kCMD_SET_BLOCKLEN       CMD(16, kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN)
#define kCMD_READ_SINGLE        CMD(17, kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN | kCMD_ISDATA | kTM_DAT_DIR_CARD_TO_HOST)
#define kCMD_READ_MULTI         CMD(18, kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN | kCMD_ISDATA | kTM_DAT_DIR_CARD_TO_HOST | kTM_MULTI_BLOCK | kTM_BLKCNT_EN | kTM_AUTO_CMD12)
#define kCMD_WRITE_SINGLE       CMD(24, kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN | kCMD_ISDATA)
#define kCMD_WRITE_MULTI        CMD(25, kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN | kCMD_ISDATA | kTM_MULTI_BLOCK | kTM_BLKCNT_EN | kTM_AUTO_CMD12)
#define kCMD_APP_CMD            CMD(55, kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN)
#define kACMD_SET_BUS_WIDTH     CMD(6,  kCMD_RSPNS_48  | kCMD_CRCCHK_EN | kCMD_IXCHK_EN)
#define kACMD_SD_SEND_OP_COND   CMD(41, kCMD_RSPNS_48)

#endif
