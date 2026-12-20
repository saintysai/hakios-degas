/*
 * MT6897 hardware buttons driver for HakiOS (Xiaomi 14T / degas).
 * 100% read-only: polls MT6363 SID 4 (Power + Vol Down) and GPIO 32 (Vol Up).
 */
#ifndef _HAKIOS_MTK_BUTTONS_H_
#define _HAKIOS_MTK_BUTTONS_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef KERNEL
void hakios_mtk_buttons_init(void);
void hakios_mtk_buttons_quiesce(void);
bool hakios_mtk_toprgu_available(void);
void hakios_mtk_toprgu_arm_watchdog(uint32_t seconds, const char *why);
void hakios_mtk_toprgu_disarm_watchdog(const char *why);
void hakios_mtk_toprgu_warm_reset_now(const char *why);
#endif

#endif /* _HAKIOS_MTK_BUTTONS_H_ */
