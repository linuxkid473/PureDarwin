// pd_vchiq.h - the /dev/pdvchiq interface: one VCHIQ service of the VideoCore firmware per open file
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
#ifndef PD_VCHIQ_H
#define PD_VCHIQ_H

#include <stdint.h>
#include <sys/ioccom.h>

#define PDVCHIQ_DEVICE		"/dev/pdvchiq"
#define PDVCHIQ_FOURCC(a, b, c, d) \
	((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define PDVCHIQ_MAX_BULK	(4u * 1024 * 1024)

// open the firmware's service of this name, speaking this version of its protocol
struct pdvchiq_open {
	uint32_t fourcc;
	uint16_t version, version_min;
};

// one message, or one bulk transfer. len is the buffer's size on the way into a receive, the message's on the way out
struct pdvchiq_io {
	uint64_t buf;
	uint32_t len;
	uint32_t timeout_ms;
};

// a message that announces a bulk transfer, and the transfer, with nothing from any other open in between. The display
// service serves one command at a time: a second command queued between the two halves would leave both waiting
struct pdvchiq_bulk_cmd {
	struct pdvchiq_io msg, data;
};

#define PDVCHIQ_CMD_BULK_TX	_IOW('V', 6, struct pdvchiq_bulk_cmd)
#define PDVCHIQ_CMD_BULK_RX	_IOW('V', 7, struct pdvchiq_bulk_cmd)
#define PDVCHIQ_OPEN	_IOW('V', 1, struct pdvchiq_open)
#define PDVCHIQ_SEND	_IOW('V', 2, struct pdvchiq_io)
#define PDVCHIQ_RECV	_IOWR('V', 3, struct pdvchiq_io)
#define PDVCHIQ_BULK_TX	_IOW('V', 4, struct pdvchiq_io)	// to the VideoCore
#define PDVCHIQ_BULK_RX	_IOW('V', 5, struct pdvchiq_io)	// from the VideoCore

#endif
