#ifndef LIB_HW_TIMER_PWM_HPP_
#define LIB_HW_TIMER_PWM_HPP_

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <hal/nrf_timer.h>
#include <hal/nrf_gpio.h>

#include <cstdint>

struct hw_timer_pwm_cfg_t
{
    uintptr_t timer_base  = NRF_TIMER00_S_BASE;
    int       irq_num     = TIMER00_IRQn;
    size_t    port        = 0;
    size_t    pin         = 0;
    unsigned  freq        = 1000; //Hz
    bool      active_high = false;
};

/*
 * PWM-like output generated from a hardware timer (compare events + ISR)
 * without the dedicated PWM peripheral.
 */
template <hw_timer_pwm_cfg_t Cfg>
struct hw_timer_pwm_t
{
    static inline constexpr auto kPWM_Pin = NRF_GPIO_PIN_MAP(Cfg.port, Cfg.pin);
    static inline constexpr auto kPWM_TimerPrio = 1;
    static inline constexpr auto kPWM_TimerPrescaler = NRF_TIMER_FREQ_16MHz;
    static inline constexpr auto kPWM_TicksPerSec = 16'000'000;
    static inline constexpr auto kPWM_PeriodTicks = kPWM_TicksPerSec / Cfg.freq;
    static inline constexpr auto kPWM_MinDutyTickSize = kPWM_PeriodTicks / 200;//0.5%

    constexpr hw_timer_pwm_t() = default;

    static inline NRF_TIMER_Type *TimerBase() { return (NRF_TIMER_Type *)Cfg.timer_base; }

    static inline void set_active()
    {
        if constexpr (Cfg.active_high)
            nrf_gpio_pin_set(kPWM_Pin);
        else
            nrf_gpio_pin_clear(kPWM_Pin);
    }

    static inline void set_inactive()
    {
        if constexpr (!Cfg.active_high)
            nrf_gpio_pin_set(kPWM_Pin);
        else
            nrf_gpio_pin_clear(kPWM_Pin);
    }

    void set_duty(float duty_percent)
    {
        if (duty_percent < 0.0f) duty_percent = 0.0f;
        if (duty_percent > 100.0f) duty_percent = 100.0f;

        /* Boundary 0%: Disable compare events, force pin LOW */
        if (duty_percent <= 0.0f) {
            nrf_timer_int_disable(TimerBase(), NRF_TIMER_INT_COMPARE0_MASK | NRF_TIMER_INT_COMPARE1_MASK);
            set_inactive();
            m_DutyCycleTicks = 0;
            return;
        }

        /* Boundary 100%: Disable compare events, force pin HIGH */
        if (duty_percent >= 100.0f) {
            nrf_timer_int_disable(TimerBase(), NRF_TIMER_INT_COMPARE0_MASK | NRF_TIMER_INT_COMPARE1_MASK);
            set_active();
            m_DutyCycleTicks = kPWM_PeriodTicks;
            return;
        }

        /* Active PWM: Clamp narrow pulses (< 1.5 us) to avoid ISR re-entrancy collision */
        uint32_t ticks = (uint32_t)((duty_percent / 100.0f) * (float)kPWM_PeriodTicks);
        if (ticks < kPWM_MinDutyTickSize) ticks = kPWM_MinDutyTickSize;
        if (ticks > (kPWM_PeriodTicks - kPWM_MinDutyTickSize)) ticks = kPWM_PeriodTicks - kPWM_MinDutyTickSize;

        m_DutyCycleTicks = ticks;
        nrf_timer_cc_set(TimerBase(), NRF_TIMER_CC_CHANNEL0, m_DutyCycleTicks);
        nrf_timer_int_enable(TimerBase(), NRF_TIMER_INT_COMPARE0_MASK | NRF_TIMER_INT_COMPARE1_MASK);
    }

    float get_duty() const
    {
        return m_DutyCycleTicks * 100.f / (float)kPWM_PeriodTicks;
    }

    bool is_active() const
    {
        return m_DutyCycleTicks > 0;
    }

    void stop()
    {
        nrf_timer_int_disable(TimerBase(), NRF_TIMER_INT_COMPARE0_MASK | NRF_TIMER_INT_COMPARE1_MASK);
        nrf_timer_task_trigger(TimerBase(), NRF_TIMER_TASK_STOP);
        m_DutyCycleTicks = 0;
        set_inactive();
    }

    void deactivate()
    {
        if (is_active())
            stop();

        nrf_gpio_cfg(kPWM_Pin,
                     NRF_GPIO_PIN_DIR_INPUT,
                     NRF_GPIO_PIN_INPUT_DISCONNECT,
                     NRF_GPIO_PIN_NOPULL,
                     NRF_GPIO_PIN_S0S1,
                     NRF_GPIO_PIN_NOSENSE);
    }

    void setup()
    {
        /* 1. Configure pin as output, high drive */
        nrf_gpio_cfg(kPWM_Pin,
                     NRF_GPIO_PIN_DIR_OUTPUT,
                     NRF_GPIO_PIN_INPUT_DISCONNECT,
                     NRF_GPIO_PIN_NOPULL,
                     NRF_GPIO_PIN_S0H1,
                     NRF_GPIO_PIN_NOSENSE);
        nrf_gpio_pin_clear(kPWM_Pin);

        /* 2. Configure 32-bit Hardware Timer */
        nrf_timer_mode_set(TimerBase(), NRF_TIMER_MODE_TIMER);
        nrf_timer_bit_width_set(TimerBase(), NRF_TIMER_BIT_WIDTH_32);
        nrf_timer_prescaler_set(TimerBase(), kPWM_TimerPrescaler);

        /* CC[1] defines the period; hardware shortcut resets timer on match */
        nrf_timer_cc_set(TimerBase(), NRF_TIMER_CC_CHANNEL1, kPWM_PeriodTicks);
        nrf_timer_shorts_enable(TimerBase(), NRF_TIMER_SHORT_COMPARE1_CLEAR_MASK);

        /* 3. Connect IRQ */
        IRQ_CONNECT(Cfg.irq_num, kPWM_TimerPrio, timer_pwm_isr, NULL, 0);
        irq_enable(Cfg.irq_num);

        /* 4. Start timer */
        nrf_timer_task_trigger(TimerBase(), NRF_TIMER_TASK_CLEAR);
        nrf_timer_task_trigger(TimerBase(), NRF_TIMER_TASK_START);

        set_duty(0.0f);
    }
private:
    static void timer_pwm_isr(const void *arg)
    {
        if (nrf_timer_event_check(TimerBase(), NRF_TIMER_EVENT_COMPARE0)) {
            nrf_timer_event_clear(TimerBase(), NRF_TIMER_EVENT_COMPARE0);
            set_inactive();
        }

        /* End of period -> Set pin HIGH */
        if (nrf_timer_event_check(TimerBase(), NRF_TIMER_EVENT_COMPARE1)) {
            nrf_timer_event_clear(TimerBase(), NRF_TIMER_EVENT_COMPARE1);
            set_active();
        }
    }
    uint32_t m_DutyCycleTicks = 0;
};

#endif