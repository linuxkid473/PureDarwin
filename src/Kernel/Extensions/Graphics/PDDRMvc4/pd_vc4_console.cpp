// pd_vc4_console.cpp - where the firmware's framebuffer is, from the platform expert
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>

extern "C" int
pd_vc4_console_info(uint64_t *phys, uint32_t *width, uint32_t *height, uint32_t *pitch)
{
	IOPlatformExpert *pe = OSDynamicCast(IOPlatformExpert, IOService::getPlatform());
	PE_Video video;

	bzero(&video, sizeof(video));
	if (pe == NULL || pe->getConsoleInfo(&video) != kIOReturnSuccess || video.v_baseAddr == 0 || video.v_depth != 32)
		return -1;
	*phys = video.v_baseAddr & ~3UL;
	*width = (uint32_t)video.v_width;
	*height = (uint32_t)video.v_height;
	*pitch = (uint32_t)video.v_rowBytes;
	return 0;
}
