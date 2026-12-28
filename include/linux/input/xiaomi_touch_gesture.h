/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __INPUT_XIAOMI_TOUCH_GESTURE_H
#define __INPUT_XIAOMI_TOUCH_GESTURE_H

#include <linux/kconfig.h>
#include <linux/types.h>

#if IS_ENABLED(CONFIG_TOUCHSCREEN_XIAOMI_TOUCHFEATURE)
/**
 * xiaomi_touch_doubletap_enabled: - Check whether a touchscreen has to detect double taps.
 *
 * Panels sharing their power and reset with the touchscreen have to stay
 * powered while this returns true.
 */
bool xiaomi_touch_doubletap_enabled(void);
#else
static inline bool xiaomi_touch_doubletap_enabled(void)
{
	return false;
}
#endif

#endif
