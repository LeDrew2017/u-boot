/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef __EXYNOS_DECON_FB_H
#define __EXYNOS_DECON_FB_H

#include <linux/errno.h>
#include <linux/types.h>

#if CONFIG_IS_ENABLED(VIDEO_EXYNOS_DECON_FB)
int exynos_decon_fb_hand_over(void);
#else
static inline int exynos_decon_fb_hand_over(void)
{
	return -ENODEV;
}
#endif

#endif
