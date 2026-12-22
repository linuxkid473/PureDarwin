// assert.h - mesa's vc4 checks assert, the kernel only warns
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
#ifndef PD_VC4_SHIM_ASSERT_H
#define PD_VC4_SHIM_ASSERT_H
#include <linux/kernel.h>
#define assert(x) WARN_ON(!(x))
#endif
