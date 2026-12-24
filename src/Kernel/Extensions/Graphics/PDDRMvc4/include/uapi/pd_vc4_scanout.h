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

// The firmware's cursor plane: up to 64x64 premultiplied ARGB, shown by the display hardware over the screen
#define DRM_VC4_PD_CURSOR	0x10

// drm_vc4_create_bo.flags: only if plenty of the pool stays free afterwards, for a buffer its client can do without.
// The compositor must never be refused one (vc4 Mesa crashes), and it takes a copy of each picture shown to it
#define VC4_PD_CREATE_SPARE	0x80000000u
// the low 16 bits of such flags are the MB to leave free, 0 for this many
#define VC4_PD_SPARE_KEEP_MB	96u

#define VC4_PD_CURSOR_IMAGE	1	// pixels (width * height words), width, height, hot_x, hot_y are set
#define VC4_PD_CURSOR_STATE	2	// visible, x, y (where the hot spot goes, in screen pixels) are set

struct drm_vc4_pd_cursor {
	__u32 flags;
	__u32 width, height;
	__u32 hot_x, hot_y;
	__u32 visible;
	__u32 x, y;
	__u64 pixels;
};

#define DRM_IOCTL_VC4_PD_CURSOR	DRM_IOW(DRM_COMMAND_BASE + DRM_VC4_PD_CURSOR, struct drm_vc4_pd_cursor)

#endif
