#pragma once

#include "stm32f401xe.h"
#include <cstdint>

class AudioPwm {
public:
    static constexpr uint32_t kSampleRateHz = 20000U;
    static constexpr uint32_t kIsrBudgetCycles = 800U; // 16 MHz / 20 kHz

    static void init() noexcept {
        RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN;
        RCC->APB1ENR |= RCC_APB1ENR_TIM2EN | RCC_APB1ENR_TIM3EN;
        (void)RCC->APB1ENR;

        // PA0 (TIM2_CH1) and PA1 (TIM2_CH2) -> Alternate Function AF1
        GPIOA->MODER &= ~(GPIO_MODER_MODER0_Msk | GPIO_MODER_MODER1_Msk);
        GPIOA->MODER |=  (2U << GPIO_MODER_MODER0_Pos) | (2U << GPIO_MODER_MODER1_Pos);

        GPIOA->AFR[0] &= ~(GPIO_AFRL_AFSEL0_Msk | GPIO_AFRL_AFSEL1_Msk);
        GPIOA->AFR[0] |=  (1U << GPIO_AFRL_AFSEL0_Pos) | (1U << GPIO_AFRL_AFSEL1_Pos);

        // TIM2: 16 MHz / 256 = 62.5 kHz differential ultrasonic PWM carrier
        TIM2->PSC   = 0U;
        TIM2->ARR   = 255U;
        TIM2->CCR1  = 128U; // Silent midpoint (~0 V net DC across piezo)
        TIM2->CCR2  = 127U;
        TIM2->CCMR1 = (6U << TIM_CCMR1_OC1M_Pos) | TIM_CCMR1_OC1PE
                    | (6U << TIM_CCMR1_OC2M_Pos) | TIM_CCMR1_OC2PE;
        TIM2->CCER  = TIM_CCER_CC1E | TIM_CCER_CC2E;
        TIM2->EGR   = TIM_EGR_UG;
        TIM2->CR1   = TIM_CR1_ARPE | TIM_CR1_CEN;

        // TIM3: 16 MHz / 800 = 20,000 Hz hard-real-time audio sample interrupt
        TIM3->PSC  = 0U;
        TIM3->ARR  = 799U;
        TIM3->DIER = TIM_DIER_UIE;
        TIM3->EGR  = TIM_EGR_UG;
        TIM3->SR   = 0U;

        NVIC_SetPriority(TIM3_IRQn, 1U);
        NVIC_EnableIRQ(TIM3_IRQn);
        TIM3->CR1 = TIM_CR1_CEN;
    }

    static inline void write_sample(uint8_t sample) noexcept {
        TIM2->CCR1 = sample;
        TIM2->CCR2 = static_cast<uint8_t>(255U - sample);
    }
};