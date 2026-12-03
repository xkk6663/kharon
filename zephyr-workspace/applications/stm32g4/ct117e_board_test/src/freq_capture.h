#pragma once

#include <stdint.h>

/*
 * CT117E-M4 frequency inputs (SCH page 2):
 *   R39 -> PB4  -> TIM16_CH1
 *   R40 -> PA15 -> TIM2_CH1
 *
 * Both timers run at 1 MHz (PSC derived from the actual APB timer clock),
 * input-capture on the rising edge, and the period is converted to Hz.
 */
int freq_capture_init(void);
uint32_t freq_capture_r39_hz(void);
uint32_t freq_capture_r40_hz(void);
