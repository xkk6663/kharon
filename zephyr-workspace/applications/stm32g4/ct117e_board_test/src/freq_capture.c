#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <stm32g4xx.h>

#include "freq_capture.h"

/* 1 MHz capture timebase: 1 tick = 1 us. */
#define CAPTURE_HZ 1000000U

static volatile uint32_t r39_hz;
static volatile uint32_t r40_hz;

static inline uint32_t apb1_timer_clock(void)
{
	uint32_t hclk = SystemCoreClock;
	uint32_t ppre1 = (RCC->CFGR & RCC_CFGR_PPRE1_Msk) >> RCC_CFGR_PPRE1_Pos;

	/* PPRE1: 0 = /1, 1 = /2, 2 = /4, 3 = /8, 4 = /16. */
	if (ppre1 == 0U) {
		return hclk;
	}

	uint32_t pclk1 = hclk / (1UL << (ppre1 - 1U));

	/* Timer kernel clock is 2 x PCLK whenever APB1 is divided. */
	return pclk1 * 2U;
}

static inline uint32_t apb2_timer_clock(void)
{
	uint32_t hclk = SystemCoreClock;
	uint32_t ppre2 = (RCC->CFGR & RCC_CFGR_PPRE2_Msk) >> RCC_CFGR_PPRE2_Pos;

	if (ppre2 == 0U) {
		return hclk;
	}

	uint32_t pclk2 = hclk / (1UL << (ppre2 - 1U));

	return pclk2 * 2U;
}

static inline uint32_t psc_for_1mhz(uint32_t timer_clk)
{
	uint32_t psc = timer_clk / CAPTURE_HZ;

	if (psc == 0U) {
		psc = 1U;
	}
	return psc - 1U;
}

static inline void gpio_af1_output_speed_high(GPIO_TypeDef *port, uint32_t pin)
{
	uint32_t moder_shift = pin * 2U;
	uint32_t afr_index = (pin < 8U) ? 0U : 1U;
	uint32_t afr_shift = (pin & 7U) * 4U;

	port->MODER = (port->MODER & ~(3UL << moder_shift)) | (2UL << moder_shift);
	port->AFR[afr_index] =
		(port->AFR[afr_index] & ~(0xFUL << afr_shift)) | (1UL << afr_shift);
	port->OSPEEDR = (port->OSPEEDR & ~(3UL << moder_shift)) |
			(3UL << moder_shift);
	port->PUPDR = (port->PUPDR & ~(3UL << moder_shift));
}

/* TIM2 is 32-bit: a 1 MHz period covers > 1 hour, no overflow tracking. */
static void tim2_isr(const void *arg)
{
	ARG_UNUSED(arg);

	if ((TIM2->SR & TIM_SR_CC1IF) != 0U) {
		uint32_t capture = TIM2->CCR1;

		TIM2->SR = 0U;
		TIM2->CNT = 0U;

		if (capture != 0U) {
			r40_hz = CAPTURE_HZ / capture;
		}
	}
}

/* TIM16 is 16-bit: keep an overflow count so low frequencies still work. */
static volatile uint32_t tim16_overflow;

static void tim16_isr(const void *arg)
{
	ARG_UNUSED(arg);

	uint32_t sr = TIM16->SR;

	if ((sr & TIM_SR_CC1IF) != 0U) {
		uint32_t capture = TIM16->CCR1;
		uint32_t period = (tim16_overflow * 65536U) + capture;

		TIM16->CNT = 0U;
		tim16_overflow = 0U;

		if (period != 0U) {
			r39_hz = CAPTURE_HZ / period;
		}
	}

	if ((sr & TIM_SR_UIF) != 0U) {
		tim16_overflow++;
	}

	TIM16->SR = 0U;
}

int freq_capture_init(void)
{
	/* GPIOA/PB clocks are already on for LCD/keys, but make this explicit. */
	RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN | RCC_AHB2ENR_GPIOBEN;

	gpio_af1_output_speed_high(GPIOA, 15U); /* PA15 = TIM2_CH1  (R40) */
	gpio_af1_output_speed_high(GPIOB, 4U);  /* PB4  = TIM16_CH1 (R39) */

	RCC->APB1ENR1 |= RCC_APB1ENR1_TIM2EN;
	RCC->APB2ENR |= RCC_APB2ENR_TIM16EN;

	uint32_t psc2 = psc_for_1mhz(apb1_timer_clock());
	uint32_t psc16 = psc_for_1mhz(apb2_timer_clock());
	if (psc2 > 0xFFFFU || psc16 > 0xFFFFU) {
		return -ERANGE;
	}

	/* TIM2_CH1, rising edge, input filter. */
	TIM2->CR1 = 0U;
	TIM2->PSC = psc2;
	TIM2->ARR = 0xFFFFFFFFU;
	TIM2->CCMR1 = TIM_CCMR1_CC1S_0 | (3UL << TIM_CCMR1_IC1F_Pos);
	TIM2->CCER = TIM_CCER_CC1E;
	TIM2->DIER = TIM_DIER_CC1IE;
	TIM2->EGR = TIM_EGR_UG;
	TIM2->SR = 0U;
	TIM2->CNT = 0U;
	TIM2->CR1 = TIM_CR1_CEN;

	/* TIM16_CH1, rising edge, input filter + update IRQ for overflow. */
	TIM16->CR1 = 0U;
	TIM16->PSC = psc16;
	TIM16->ARR = 0xFFFFU;
	TIM16->CCMR1 = TIM_CCMR1_CC1S_0 | (3UL << TIM_CCMR1_IC1F_Pos);
	TIM16->CCER = TIM_CCER_CC1E;
	TIM16->DIER = TIM_DIER_CC1IE | TIM_DIER_UIE;
	TIM16->EGR = TIM_EGR_UG;
	TIM16->SR = 0U;
	TIM16->CNT = 0U;
	TIM16->CR1 = TIM_CR1_CEN;

	IRQ_CONNECT(TIM2_IRQn, 1, tim2_isr, NULL, 0);
	/* TIM16 shares the TIM1_UP vector on STM32G4. */
	IRQ_CONNECT(TIM1_UP_TIM16_IRQn, 2, tim16_isr, NULL, 0);
	irq_enable(TIM2_IRQn);
	irq_enable(TIM1_UP_TIM16_IRQn);

	return 0;
}

uint32_t freq_capture_r39_hz(void)
{
	return r39_hz;
}

uint32_t freq_capture_r40_hz(void)
{
	return r40_hz;
}
