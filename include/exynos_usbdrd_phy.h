/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef __EXYNOS_USBDRD_PHY_H
#define __EXYNOS_USBDRD_PHY_H

#if CONFIG_IS_ENABLED(PHY_EXYNOS_USBDRD)
/* Put every Exynos9820 USB DRD PHY back as the previous loader left it */
void exynos_usbdrd_phy_give_back(void);
#else
static inline void exynos_usbdrd_phy_give_back(void) { }
#endif

#endif
