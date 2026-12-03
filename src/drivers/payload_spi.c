#include <stdint.h>
#include <string.h>
#include <config.h>
#include <registers.h>
#include <payload_spi.h>
#include <payload_spi_dma.h>

#if defined(CUBESAT_STM32N6) || defined(CUBESAT_AVIONICS_SPI_SLAVE)
#define LINK_SLAVE
#endif

#if defined(CUBESAT_STM32H7)
#define LINK_SPI_BASE 0x40013000U
#define LINK_GPIOA 0x58020000U
#define LINK_GPIOB 0x58020400U
#define LINK_GPIOD 0x58020C00U
#define LINK_GPIOE 0x58021000U
#define LINK_GPIOF 0x58021400U
#define LINK_GPIO_PORT(index) (LINK_GPIOA + 0x400U * (index))
#if defined(LINK_SLAVE)
#define LINK_CS_PORT LINK_GPIO_PORT(AVIONICS_SPI_CS_GPIO_PORT)
#define LINK_CS_PIN AVIONICS_SPI_CS_GPIO_PIN
#define LINK_CS_MASK (1U << LINK_CS_PIN)
#define LINK_READY_PORT LINK_GPIO_PORT(AVIONICS_SPI_READY_GPIO_PORT)
#define LINK_READY_PIN AVIONICS_SPI_READY_GPIO_PIN
#define LINK_READY_MASK (1U << LINK_READY_PIN)
#define LINK_PENDING_PORT LINK_GPIO_PORT(AVIONICS_SPI_PENDING_GPIO_PORT)
#define LINK_PENDING_PIN AVIONICS_SPI_PENDING_GPIO_PIN
#else
#define LINK_SPI_IRQ 35U
struct target_pins {
    uintptr_t cs_port;
    unsigned int cs_pin;
    uint32_t cs_mask;
    uintptr_t ready_port;
    unsigned int ready_pin;
    uint32_t ready_mask;
    uintptr_t pending_port;
    unsigned int pending_pin;
};
static const struct target_pins targets[] = {
    [PAYLOAD_SPI_TARGET_PAYLOAD] = {
        LINK_GPIO_PORT(COMMS_PAYLOAD_CS_GPIO_PORT), COMMS_PAYLOAD_CS_GPIO_PIN,
        1U << COMMS_PAYLOAD_CS_GPIO_PIN,
        LINK_GPIO_PORT(COMMS_PAYLOAD_READY_GPIO_PORT), COMMS_PAYLOAD_READY_GPIO_PIN,
        1U << COMMS_PAYLOAD_READY_GPIO_PIN,
        LINK_GPIO_PORT(COMMS_PAYLOAD_PENDING_GPIO_PORT), COMMS_PAYLOAD_PENDING_GPIO_PIN,
    },
    [PAYLOAD_SPI_TARGET_AVIONICS] = {
        LINK_GPIO_PORT(COMMS_AVIONICS_CS_GPIO_PORT), COMMS_AVIONICS_CS_GPIO_PIN,
        1U << COMMS_AVIONICS_CS_GPIO_PIN,
        LINK_GPIO_PORT(COMMS_AVIONICS_READY_GPIO_PORT), COMMS_AVIONICS_READY_GPIO_PIN,
        1U << COMMS_AVIONICS_READY_GPIO_PIN,
        LINK_GPIO_PORT(COMMS_AVIONICS_PENDING_GPIO_PORT), COMMS_AVIONICS_PENDING_GPIO_PIN,
    },
};
enum master_phase { MASTER_IDLE, MASTER_WAIT_READY, MASTER_TRANSFER, MASTER_RELEASE };
static enum master_phase master_phase;
static enum payload_spi_target master_target;
static uint32_t master_deadline;
static uint32_t master_release_at;
static int master_result;
#endif
#else
#define LINK_SPI_BASE 0x52005000U
#define LINK_GPIOA 0x56020000U
#define LINK_GPIOD 0x56020C00U
#define LINK_GPIOE 0x56021000U
#define LINK_GPIOG 0x56021800U
#define LINK_GPIO_PORT(index) (LINK_GPIOA + 0x400U * (index))
#define LINK_CS_PORT LINK_GPIOA
#define LINK_CS_MASK (1U << 3)
#define LINK_READY_PORT LINK_GPIO_PORT(PAYLOAD_SPI_READY_GPIO_PORT)
#define LINK_READY_PIN PAYLOAD_SPI_READY_GPIO_PIN
#define LINK_READY_MASK (1U << LINK_READY_PIN)
#define LINK_PENDING_PORT LINK_GPIO_PORT(PAYLOAD_SPI_PENDING_GPIO_PORT)
#define LINK_PENDING_PIN PAYLOAD_SPI_PENDING_GPIO_PIN
#endif

#define LINK_REG(offset) MMIO32(LINK_SPI_BASE + (offset))
#define LINK_DMA_ENABLE ((1U << 14) | (1U << 15))

#if defined(CUBESAT_STM32H7)
#include "utils/uptime.h"

#define EXTI_RTSR1 MMIO32(0x58000000U)
#define EXTI_FTSR1 MMIO32(0x58000004U)
#define EXTI_IMR1  MMIO32(0x58000080U)
#define EXTI_PR1   MMIO32(0x58000088U)
static volatile uint32_t exti_lines;

static void wake_link(void) {
#if defined(__arm__) || defined(__thumb__)
    __asm volatile ("sev" ::: "memory");
#endif
}

static void exti_pin(uintptr_t port, unsigned int pin) {
    const uint32_t mask = 1U << pin;
    const uint32_t shift = 4U * (pin % 4U);
    const uintptr_t exticr = 0x58000408U + 4U * (pin / 4U);
    const uint32_t port_index = (port - LINK_GPIOA) / 0x400U;
    MMIO32(exticr) = (MMIO32(exticr) & ~(15U << shift)) | (port_index << shift);
    EXTI_RTSR1 |= mask;
    EXTI_FTSR1 |= mask;
    EXTI_PR1 = mask;
    exti_lines |= mask;
    EXTI_IMR1 |= mask;
    h7_irq_enable(pin < 5U ? 6U + pin : pin < 10U ? 23U : 40U);
}

static void exti_interrupt(uint32_t lines) {
    EXTI_PR1 = EXTI_PR1 & exti_lines & lines;
    wake_link();
}

void EXTI0_IRQHandler(void) { exti_interrupt(1U << 0); }
void EXTI1_IRQHandler(void) { exti_interrupt(1U << 1); }
void EXTI2_IRQHandler(void) { exti_interrupt(1U << 2); }
void EXTI3_IRQHandler(void) { exti_interrupt(1U << 3); }
void EXTI4_IRQHandler(void) { exti_interrupt(1U << 4); }
void EXTI9_5_IRQHandler(void) { exti_interrupt(0x03E0U); }
void EXTI15_10_IRQHandler(void) { exti_interrupt(0xFC00U); }

#if !defined(LINK_SLAVE)
void SPI1_IRQHandler(void) {
    /* The service loop owns EOT and error flags. Mask the IRQ until it can
     * inspect those flags and release CS, even if the source stays pending. */
    h7_irq_disable(LINK_SPI_IRQ);
#if defined(__arm__) || defined(__thumb__)
    __asm volatile ("dsb sy\nisb sy" ::: "memory");
#endif
    wake_link();
}
#endif
#endif

payload_spi_rx_buffer_t payload_spi_rx_buffer;
static uint8_t transmit[PAYLOAD_SPI_SIZE] __attribute__((aligned(32)));
static int initialized;
static volatile int armed;
#if defined(LINK_SLAVE)
static int selected;
static uint32_t selected_at;
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
static int draining;
static uint32_t deselected_at;
#endif
#if defined(CUBESAT_STM32N6)
extern uint32_t HAL_GetTick(void);
#define slave_tick HAL_GetTick
#else
#define slave_tick uptime_ms
#endif
#endif

static void barrier(void) {
#if defined(__arm__) || defined(__thumb__)
    __asm volatile ("dmb sy" ::: "memory");
#else
    __asm volatile ("" ::: "memory");
#endif
}

int payload_spi_receive_acquire(const uint8_t **frame) {
#if defined(LINK_SLAVE)
    if (armed)
        return 0;
#endif
    if (!frame || payload_spi_rx_buffer.status != PAYLOAD_SPI_RX_READY)
        return 0;
    barrier();
    payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_PROCESSING;
    *frame = payload_spi_rx_buffer.data;
    return 1;
}

void payload_spi_receive_release(void) {
    if (payload_spi_rx_buffer.status == PAYLOAD_SPI_RX_PROCESSING) {
        barrier();
        payload_spi_rx_buffer.status = 0;
    }
}

int payload_spi_busy(void) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    return armed || !(GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK);
#elif defined(LINK_SLAVE)
    return armed && !(GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK);
#else
    return 0;
#endif
}

#if defined(LINK_SLAVE)
static void copy_received(uint8_t *out) {
    const uint8_t *frame;
    if (out && payload_spi_receive_acquire(&frame)) {
        memcpy(out, frame, PAYLOAD_SPI_SIZE);
        payload_spi_receive_release();
    }
}
#endif

static void alternate(uintptr_t port, unsigned int pin, unsigned int pull) {
    const unsigned int shift = pin * 2U;
    const unsigned int af_shift = (pin % 8U) * 4U;
    if (pin < 8U)
        GPIO_AFRL(port) = (GPIO_AFRL(port) & ~(15U << af_shift)) | (5U << af_shift);
    else
        GPIO_AFRH(port) = (GPIO_AFRH(port) & ~(15U << af_shift)) | (5U << af_shift);
    GPIO_OTYPER(port) &= ~(1U << pin);
    GPIO_OSPEEDR(port) = (GPIO_OSPEEDR(port) & ~(3U << shift)) | (1U << shift);
    GPIO_PUPDR(port) = (GPIO_PUPDR(port) & ~(3U << shift)) | (pull << shift);
    GPIO_MODER(port) = (GPIO_MODER(port) & ~(3U << shift)) | (2U << shift);
}

static void gpio_pin(uintptr_t port, unsigned int pin, int output, unsigned int pull) {
    const unsigned int shift = pin * 2U;
    GPIO_OTYPER(port) &= ~(1U << pin);
    GPIO_PUPDR(port) = (GPIO_PUPDR(port) & ~(3U << shift)) | (pull << shift);
    GPIO_MODER(port) = (GPIO_MODER(port) & ~(3U << shift)) |
                       ((output ? 1U : 0U) << shift);
}

static void ready(int high) {
#if defined(LINK_SLAVE)
    GPIO_BSRR(LINK_READY_PORT) = high ? LINK_READY_MASK : LINK_READY_MASK << 16;
#else
    (void)high;
#endif
}

static void stop_link(void) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    GPIO_MODER(LINK_GPIOA) &= ~(3U << 12);
    barrier();
#else
    ready(0);
#endif
    LINK_REG(0x08U) &= ~LINK_DMA_ENABLE;
    LINK_REG(0x00U) &= ~SPI_CR1_SPE;
    payload_spi_dma_stop();
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    draining = 0;
    if (GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK)
        ready(0);
#endif
    armed = 0;
}

void payload_spi_pause(void) {
    if (initialized) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        const int was_armed = armed;
#endif
        stop_link();
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        if ((was_armed || selected) && !(GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK)) {
            selected = 1;
            payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;
            ready(1);
            return;
        }
#endif
        if (payload_spi_rx_buffer.status == PAYLOAD_SPI_RX_RECEIVING)
            payload_spi_rx_buffer.status = 0;
    }
}

void payload_spi_dma_complete(int error) {
    if (!armed || (payload_spi_rx_buffer.status != PAYLOAD_SPI_RX_RECEIVING &&
                   !(error && payload_spi_rx_buffer.status == PAYLOAD_SPI_RX_READY)))
        return;
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    /* Software CS stays acknowledged until the master raises CS. Do not
     * expose received data while the bus transaction is still selected. */
    if (!(GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK)) {
        if (error)
            payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;
        return;
    }
#else
    ready(0);
#endif
    barrier();
    if (error) {
        payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;
    } else {
        payload_spi_rx_buffer.sequence++;
        payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_READY;
    }
}

static int prepare(void) {
    if (payload_spi_rx_buffer.status &
        (PAYLOAD_SPI_RX_RECEIVING | PAYLOAD_SPI_RX_READY | PAYLOAD_SPI_RX_PROCESSING))
        return -1;
#if defined(LINK_SLAVE)
    stop_link();
#endif
#if defined(CUBESAT_STM32H7)
    MMIO32(STM32H7_RCC_BASE + 0x98U) |= 1U << 12;
    MMIO32(STM32H7_RCC_BASE + 0x98U) &= ~(1U << 12);
    (void)MMIO32(STM32H7_RCC_BASE + 0x98U);
#if defined(__arm__) || defined(__thumb__)
    __asm volatile ("dsb sy" ::: "memory");
#endif
    (void)LINK_REG(0x00U);
    const uint32_t prescaler = PAYLOAD_SPI_MASTER_MBR;
#else
    STM32N6_RCC_APB2RSTSR = 1U << 20;
    STM32N6_RCC_APB2RSTCR = 1U << 20;
    LINK_REG(0x00U) = 0;
    const uint32_t prescaler = 5U;
#endif
#if defined(LINK_SLAVE)
#if !defined(CUBESAT_AVIONICS_SPI_SLAVE)
    /* Hardware NSS gates MISO and ignores clocks addressed to the other slave. */
    LINK_REG(0x0CU) = 0;
#endif
    selected = 0;
    selected_at = slave_tick();
#endif
    LINK_REG(0x08U) = 7U | (7U << 16) | (prescaler << 28);
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    /* Configure SS after the peripheral reset has propagated and CFG1 is set. */
    LINK_REG(0x0CU) = SPI_CFG2_SSM;
    LINK_REG(0x00U) = SPI_CR1_SSI;
    if (!(LINK_REG(0x0CU) & SPI_CFG2_SSM))
        goto failed;
#elif !defined(LINK_SLAVE)
    /* Set internal NSS before master mode. Keep AF outputs released until
     * MASTER is set, so an armed slave sees no stray clock transitions. */
    LINK_REG(0x0CU) = SPI_CFG2_SSM;
    LINK_REG(0x00U) = SPI_CR1_SSI;
    LINK_REG(0x0CU) = SPI_CFG2_AFCNTR | SPI_CFG2_MASTER | SPI_CFG2_SSM;
#endif
    LINK_REG(0x04U) = PAYLOAD_SPI_SIZE;
    LINK_REG(0x10U) = 0;
    LINK_REG(0x18U) = 0xFF8U;
    payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_RECEIVING;
    armed = 1;
    if (payload_spi_dma_start(transmit, payload_spi_rx_buffer.data, PAYLOAD_SPI_SIZE))
        goto failed;
    LINK_REG(0x08U) |= LINK_DMA_ENABLE;
#if !defined(LINK_SLAVE)
    LINK_REG(0x00U) = SPI_CR1_SSI | SPI_CR1_SPE;
#else
    LINK_REG(0x00U) |= SPI_CR1_SPE;
#endif
#if defined(LINK_SLAVE)
    /* Let DMA put the first bytes in TX FIFO before exposing READY/SCK. */
    uint32_t remaining = PAYLOAD_SPI_POLL_LIMIT;
    while (LINK_REG(0x14U) & SPI_SR_TXP) {
        if (payload_spi_dma_status() < 0 || !--remaining)
            goto failed;
    }
    if (payload_spi_rx_buffer.status != PAYLOAD_SPI_RX_RECEIVING ||
        payload_spi_dma_status() < 0)
        goto failed;
#endif
    return 0;
failed:
    stop_link();
    payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;
    return -1;
}

int payload_spi_init(void) {
    uint32_t remaining = PAYLOAD_SPI_POLL_LIMIT;
    initialized = armed = 0;
#if defined(LINK_SLAVE)
    selected = 0;
#endif
    memset(&payload_spi_rx_buffer, 0, sizeof(payload_spi_rx_buffer));
    memset(transmit, 0, sizeof(transmit));
#if defined(CUBESAT_STM32H7)
    STM32H7_RCC_CR |= 1U;
    while (!(STM32H7_RCC_CR & (1U << 2)))
        if (!--remaining) return -1;
    MMIO32(STM32H7_RCC_BASE + 0x4CU) &= ~(3U << 28);
    STM32H7_RCC_D2CCIP1R = (STM32H7_RCC_D2CCIP1R & ~(7U << 12)) | (4U << 12);
    STM32H7_RCC_AHB4ENR |= (1U << 0) | (1U << 1) | (1U << 3) | (1U << 4) | (1U << 5)
#if defined(LINK_SLAVE)
        | (1U << AVIONICS_SPI_CS_GPIO_PORT) | (1U << AVIONICS_SPI_READY_GPIO_PORT)
        | (1U << AVIONICS_SPI_PENDING_GPIO_PORT)
#else
        | (1U << COMMS_PAYLOAD_CS_GPIO_PORT) | (1U << COMMS_PAYLOAD_READY_GPIO_PORT)
        | (1U << COMMS_AVIONICS_CS_GPIO_PORT) | (1U << COMMS_AVIONICS_READY_GPIO_PORT)
        | (1U << COMMS_PAYLOAD_PENDING_GPIO_PORT) | (1U << COMMS_AVIONICS_PENDING_GPIO_PORT)
#endif
        ;
    STM32H7_RCC_APB2ENR |= 1U << 12;
    (void)STM32H7_RCC_APB2ENR;
    MMIO32(STM32H7_RCC_BASE + 0xF4U) |= 1U << 1;
    (void)MMIO32(STM32H7_RCC_BASE + 0xF4U);
#if defined(LINK_SLAVE)
    ready(0);
    gpio_pin(LINK_CS_PORT, LINK_CS_PIN, 0, 1U);
    gpio_pin(LINK_READY_PORT, LINK_READY_PIN, 1, 0U);
    exti_pin(LINK_CS_PORT, LINK_CS_PIN);
#else
    /* Raise both selects before making either pin an output. */
    for (unsigned int i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i)
        GPIO_BSRR(targets[i].cs_port) = targets[i].cs_mask;
    for (unsigned int i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        gpio_pin(targets[i].cs_port, targets[i].cs_pin, 1, 0U);
        gpio_pin(targets[i].ready_port, targets[i].ready_pin, 0, 2U);
        gpio_pin(targets[i].pending_port, targets[i].pending_pin, 0, 2U);
        exti_pin(targets[i].ready_port, targets[i].ready_pin);
        exti_pin(targets[i].pending_port, targets[i].pending_pin);
    }
    master_phase = MASTER_IDLE;
#endif
    alternate(LINK_GPIOA, 5U, 2U); // Hold SCK low during peripheral reset.
#if !defined(LINK_SLAVE)
    /* Slow the clock edges to avoid extra crossings on the shared jumper bus. */
    GPIO_OSPEEDR(LINK_GPIOA) = (GPIO_OSPEEDR(LINK_GPIOA) & ~(3U << 10)) |
                             (PAYLOAD_SPI_SCK_SPEED << 10);
#endif
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    GPIO_MODER(LINK_GPIOA) &= ~(3U << 12);
    GPIO_PUPDR(LINK_GPIOA) &= ~(3U << 12);
#else
    alternate(LINK_GPIOA, 6U, 2U);
#endif
    alternate(LINK_GPIOB, 5U, 0U);
#else
    STM32N6_RCC_CR |= 1U << 3;
    while (!(STM32N6_RCC_SR & (1U << 3)))
        if (!--remaining) return -1;
    STM32N6_RCC_BUSENSR = (1U << 6) | (1U << 9);
    STM32N6_RCC_AHB4ENSR = (1U << 18) | (1U << 0) | (1U << 3) | (1U << 4) |
                         (1U << 6) | (1U << PAYLOAD_SPI_READY_GPIO_PORT) |
                         (1U << PAYLOAD_SPI_PENDING_GPIO_PORT);
    (void)STM32N6_RCC_AHB4ENR;
    STM32N6_PWR_SVMCR3 &= ~(1U << 24);
    STM32N6_RCC_CCIPR9 &= ~(7U << 20);
    STM32N6_RCC_APB2ENSR = 1U << 20;
    (void)STM32N6_RCC_APB2ENR;
    alternate(LINK_GPIOA, 3U, 1U);
    ready(0);
    gpio_pin(LINK_READY_PORT, LINK_READY_PIN, 1, 0U);
    alternate(LINK_GPIOG, 2U, 0U);
    alternate(LINK_GPIOG, 1U, 0U);
    alternate(LINK_GPIOE, 15U, 0U);
#endif
#if defined(LINK_SLAVE)
    GPIO_BSRR(LINK_PENDING_PORT) = 1U << (LINK_PENDING_PIN + 16U);
    gpio_pin(LINK_PENDING_PORT, LINK_PENDING_PIN, 1, 0U);
#endif
    if (payload_spi_dma_init())
        return -1;
    initialized = 1;
    return 0;
}

int payload_spi_target_ready(enum payload_spi_target target) {
#if !defined(LINK_SLAVE)
    if (!initialized || (unsigned int)target >= sizeof(targets) / sizeof(targets[0]))
        return 0;
    return !!(GPIO_IDR(targets[target].ready_port) & targets[target].ready_mask);
#else
    (void)target;
    return 0;
#endif
}

int payload_spi_target_pending(enum payload_spi_target target) {
#if !defined(LINK_SLAVE)
    if (!initialized || (unsigned int)target >= sizeof(targets) / sizeof(targets[0]))
        return 0;
    const struct target_pins *pins = &targets[target];
    return !!(GPIO_IDR(pins->pending_port) & (1U << pins->pending_pin));
#else
    (void)target;
    return 0;
#endif
}

void payload_spi_set_pending(int pending) {
#if defined(LINK_SLAVE)
    if (initialized)
        GPIO_BSRR(LINK_PENDING_PORT) = 1U << (LINK_PENDING_PIN + (pending ? 0U : 16U));
#else
    (void)pending;
#endif
}

#if !defined(LINK_SLAVE)
static int expired(uint32_t now, uint32_t deadline) {
    return (int32_t)(now - deadline) >= 0;
}

static void start_clocks(uint32_t now) {
    const uint32_t frame_ms = (PAYLOAD_SPI_SIZE * 8000U + PAYLOAD_SPI_MASTER_CLOCK_HZ - 1U) /
                             PAYLOAD_SPI_MASTER_CLOCK_HZ;
    master_phase = MASTER_TRANSFER;

    master_deadline = now + frame_ms + COMMS_SPI_FRAME_TIMEOUT_MS;

    h7_irq_clear(LINK_SPI_IRQ);

    LINK_REG(0x10U) = SPI_SR_EOT | SPI_SR_ERRORS;

    h7_irq_enable(LINK_SPI_IRQ);

    LINK_REG(0x00U) |= SPI_CR1_CSTART;
}

static void release_selection(uint32_t now, int result) {

    const struct target_pins *pins = &targets[master_target];

    h7_irq_disable(LINK_SPI_IRQ);

    LINK_REG(0x10U) = 0;

    if (result < 0)
        LINK_REG(0x00U) &= ~SPI_CR1_SPE;

    GPIO_BSRR(pins->cs_port) = pins->cs_mask;

    if (result > 0)
        payload_spi_dma_complete(0);

    else
        payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;

    stop_link();

    master_result = result;
    master_deadline = now + COMMS_SPI_FRAME_TIMEOUT_MS;
    master_release_at = now + (master_target == PAYLOAD_SPI_TARGET_AVIONICS && result < 0);
    master_phase = MASTER_RELEASE;
}
#endif

int payload_spi_exchange_start(enum payload_spi_target target,
                               const uint8_t tx[PAYLOAD_SPI_SIZE]) {
#if !defined(LINK_SLAVE)
    if (!initialized || !tx || master_phase != MASTER_IDLE ||
        (unsigned int)target >= sizeof(targets) / sizeof(targets[0]) ||
        !payload_spi_dma_idle() || payload_spi_target_ready(PAYLOAD_SPI_TARGET_AVIONICS))
        return -1;

    const int software_cs = target == PAYLOAD_SPI_TARGET_AVIONICS;
    if (!software_cs && !payload_spi_target_ready(target))
        return -1;

    GPIO_OSPEEDR(LINK_GPIOA) = (GPIO_OSPEEDR(LINK_GPIOA) & ~(3U << 10)) |
        ((software_cs ? AVIONICS_SPI_SCK_SPEED : PAYLOAD_SPI_SCK_SPEED) << 10);
    memcpy(transmit, tx, PAYLOAD_SPI_SIZE);
    if (prepare())
        return -1;
    if (!software_cs && !payload_spi_target_ready(target)) {
        stop_link();
        payload_spi_rx_buffer.status = 0;
        return -1;
    }

    const struct target_pins *pins = &targets[target];
    master_target = target;
    master_deadline = uptime_ms() + COMMS_SPI_FRAME_TIMEOUT_MS;
    master_phase = MASTER_WAIT_READY;
    GPIO_BSRR(pins->cs_port) = pins->cs_mask << 16;
    if (!software_cs) {
        (void)GPIO_IDR(pins->cs_port);
#if defined(__arm__) || defined(__thumb__)
        __asm volatile ("dsb sy" ::: "memory");
#endif
        for (unsigned int settle = 0; settle < PAYLOAD_SPI_CS_SETTLE_CYCLES; ++settle)
            __asm volatile ("nop");
        start_clocks(uptime_ms());
    }
    return 0;
#else
    (void)target; (void)tx;
    return -1;
#endif
}

int payload_spi_exchange_poll(void) {
#if !defined(LINK_SLAVE)
    const uint32_t now = uptime_ms();
    if (master_phase == MASTER_WAIT_READY) {
        if (payload_spi_dma_status() < 0) {
            release_selection(now, -1);
        } else if (payload_spi_target_ready(master_target)) {
            start_clocks(now);
        } else if (expired(now, master_deadline)) {
            release_selection(now, PAYLOAD_SPI_EXCHANGE_TIMEOUT);
        }
    }

    if (master_phase == MASTER_TRANSFER) {
        const int dma = payload_spi_dma_status();
        const uint32_t spi = LINK_REG(0x14U);
        if (dma < 0 || (spi & SPI_SR_ERRORS)) {
            release_selection(now, -1);
        } else if (dma > 0 && (spi & SPI_SR_EOT) &&
                   !(GPIO_IDR(LINK_GPIOA) & (1U << 5)) &&
                   (master_target == PAYLOAD_SPI_TARGET_AVIONICS ||
                    !payload_spi_target_ready(master_target))) {
            release_selection(now, 1);
        } else if (expired(now, master_deadline)) {
            release_selection(now, PAYLOAD_SPI_EXCHANGE_TIMEOUT);
        }
    }

    if (master_phase == MASTER_RELEASE) {
        const int idle = payload_spi_dma_idle() &&
            (master_target != PAYLOAD_SPI_TARGET_AVIONICS ||
             !payload_spi_target_ready(master_target));
        if (idle && expired(now, master_release_at)) {
            master_phase = MASTER_IDLE;
            return master_result;
        }
        if (expired(now, master_deadline)) {
            payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;
            master_phase = MASTER_IDLE;
            return PAYLOAD_SPI_EXCHANGE_TIMEOUT;
        }
    }
#endif
    return 0;
}

void payload_spi_set_response(const uint8_t next[PAYLOAD_SPI_SIZE]) {
#if defined(LINK_SLAVE)
    if (!armed && next)
        memcpy(transmit, next, PAYLOAD_SPI_SIZE);
#else
    (void)next;
#endif
}

int payload_spi_service(uint8_t out[PAYLOAD_SPI_SIZE]) {
#if defined(LINK_SLAVE)
    if (!initialized)
        return -1;
    if (!armed) {
        if (payload_spi_rx_buffer.status == PAYLOAD_SPI_RX_READY) {
            copy_received(out);
            return 1;
        }
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        /* A cancelled or failed selection still needs a release acknowledgement. */
        if (selected) {
            if (!(GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK))
                return 0;
            stop_link();
            selected = 0;
            return payload_spi_rx_buffer.status == PAYLOAD_SPI_RX_ERROR ? -1 : 0;
        }
        if ((GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK) ||
            payload_spi_rx_buffer.status == PAYLOAD_SPI_RX_PROCESSING)
            return 0;
#else
        if (!(GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK) ||
            payload_spi_rx_buffer.status == PAYLOAD_SPI_RX_PROCESSING)
            return 0;
#endif
        if (prepare()) {
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
            selected = 1;
            ready(1);
#endif
            return -1;
        }
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
        if (GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK) {
            stop_link();
            payload_spi_rx_buffer.status = 0;
            return 0;
        }
        LINK_REG(0x00U) &= ~SPI_CR1_SSI;
        alternate(LINK_GPIOA, 6U, 0U);
        if (GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK) {
            stop_link();
            payload_spi_rx_buffer.status = 0;
            return 0;
        }
        selected = 1;
#endif
        ready(1);
        return 0;
    }
    int status = payload_spi_dma_status();
    /* N6 also publishes from its DMA IRQ. This is idempotent and lets the
     * polling H7 slave use the same receive-buffer/READY handshake. */
    if (status < 0)
        payload_spi_dma_complete(1);
#if !defined(CUBESAT_AVIONICS_SPI_SLAVE)
    else if (status > 0)
        payload_spi_dma_complete(0);
#endif
    if (LINK_REG(0x14U) & SPI_SR_ERRORS)
        payload_spi_dma_complete(1);
    if (!(GPIO_IDR(LINK_CS_PORT) & LINK_CS_MASK)) {
        if (!selected)
            selected_at = slave_tick();
        selected = 1;
        if ((uint32_t)(slave_tick() - selected_at) >= PAYLOAD_SPI_SLAVE_TIMEOUT_MS) {
            stop_link();
            payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
            ready(1);
#endif
            return -1;
        }
        return 0;
    }
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    /* Keep READY high while the final DMA write drains after CS rises. */
    if (!status && selected && payload_spi_rx_buffer.status != PAYLOAD_SPI_RX_ERROR) {
        const uint32_t now = slave_tick();
        if (!draining) {
            draining = 1;
            deselected_at = now;
        }
        if ((uint32_t)(now - deselected_at) < 1U)
            return 0;
    }
#endif
    if (!status && !selected && payload_spi_rx_buffer.status != PAYLOAD_SPI_RX_ERROR)
        return 0;
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    /* The master waits for READY to fall before selecting again. Publish a
     * completed frame after observing deselection and before dropping READY. */
    if (status == 1)
        payload_spi_dma_complete(0);
#endif
    stop_link();
#if defined(CUBESAT_AVIONICS_SPI_SLAVE)
    selected = 0;
#endif
    if (status != 1 || payload_spi_rx_buffer.status != PAYLOAD_SPI_RX_READY) {
        payload_spi_rx_buffer.status = PAYLOAD_SPI_RX_ERROR;
        return -1;
    }
    copy_received(out);
    return 1;
#else
    (void)out;
    return -1;
#endif
}
