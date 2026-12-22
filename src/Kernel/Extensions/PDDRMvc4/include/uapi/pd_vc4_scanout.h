// pd_vc4_scanout.h - PureDarwin's addition to the vc4 uapi: the screen as a buffer the V3D can draw into
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT

#ifndef PD_VC4_SCANOUT_H
#define PD_VC4_SCANOUT_H

// a number the vc4 uapi leaves free
#define DRM_VC4_PD_SCANOUT	0x0f

struct drm_vc4_pd_scanout {
	__u32 handle;		// linear XRGB8888, top row first
	__u32 width, height, pitch;
};

#define DRM_IOCTL_VC4_PD_SCANOUT	DRM_IOR(DRM_COMMAND_BASE + DRM_VC4_PD_SCANOUT, struct drm_vc4_pd_scanout)

#endif
