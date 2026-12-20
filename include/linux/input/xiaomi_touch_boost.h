/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_INPUT_XIAOMI_TOUCH_BOOST_H
#define _LINUX_INPUT_XIAOMI_TOUCH_BOOST_H

#include <linux/types.h>

#define XIAOMI_LPM_EVENT_INPUT 0x1
#define XIAOMI_LPM_EVENT_FCAM 0x2

#if defined(CONFIG_XIAOMI_MIUI) && defined(CONFIG_CPU_BOOST)
extern void touch_irq_boost(void);
#else
static inline void touch_irq_boost(void)
{
}
#endif

#if defined(CONFIG_XIAOMI_MIUI) && defined(CONFIG_MSM_PM)
extern void lpm_disable_for_dev(bool on, char event_dev);
#else
static inline void lpm_disable_for_dev(bool on, char event_dev)
{
}
#endif

#endif /* _LINUX_INPUT_XIAOMI_TOUCH_BOOST_H */
