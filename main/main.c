#include <stdbool.h>
#include <stdint.h>

#include "esp_private/periph_ctrl.h"
#include "esp_timer.h"
#include "soc/dport_access.h"
#include "soc/dport_reg.h"
#include "soc/gpio_reg.h"
#include "soc/io_mux_reg.h"
#include "soc/soc.h"
#include "soc/uart_reg.h"

enum {
    UART_PORT = 0,
    TX_FIFO_DEPTH = 128,
    TX_TIMEOUT_US = 25000,
};

// ESP32 physical addresses from the SDK headers.
#define UART0_CLOCK_REG   DPORT_PERIP_CLK_EN_REG   // 0x3ff000c0
#define UART0_RESET_REG   DPORT_PERIP_RST_EN_REG   // 0x3ff000c4
#define TX_MUX_REG        IO_MUX_GPIO1_REG        // 0x3ff49088
#define TX_PAD_REG        GPIO_PIN1_REG           // 0x3ff4408c
#define UART0_DIV_REG     UART_CLKDIV_REG(UART_PORT)      // 0x3ff40014
#define UART0_STATUS_REG  UART_STATUS_REG(UART_PORT)      // 0x3ff4001c
#define UART0_FORMAT_REG  UART_CONF0_REG(UART_PORT)       // 0x3ff40020
#define UART0_SWFLOW_REG  UART_SWFC_CONF_REG(UART_PORT)   // 0x3ff4003c
#define UART0_RS485_REG   UART_RS485_CONF_REG(UART_PORT)  // 0x3ff40044
#define UART0_MEMORY_REG  UART_MEM_CONF_REG(UART_PORT)    // 0x3ff40058
#define UART0_TX_FIFO_REG UART_FIFO_AHB_REG(UART_PORT)    // 0x60000000

// A single task owns UART0. A timeout disables transmission until reinitialization.
static bool uart0_ready;

/**
 * \brief Compute the UART divider in sixteenths for an 80 MHz APB clock.
 * \param[in] baudrate Requested bit rate in bits per second.
 * \return The rounded divider in sixteenths, or zero if it cannot be represented.
 */
static uint32_t uart0_calculate_clock_divider(uint32_t baudrate)
{
    if (baudrate == 0) {
        return 0;
    }

    // The APB clock is fixed at 80 MHz. Round the divider to the nearest sixteenth.
    const uint32_t divider = (APB_CLK_FREQ * 16U + baudrate / 2U) / baudrate;
    const uint32_t integer = divider >> 4;
    if (integer == 0 || integer > UART_CLKDIV_V) {
        return 0;
    }

    return divider;
}

/**
 * \brief Enable the UART0 peripheral clock and release UART0 from reset.
 */
static void uart0_enable_clock_and_release_reset(void)
{
    // Both cores share DPORT with other peripherals.
    PERIPH_RCC_ATOMIC() {
        const uint32_t clock = DPORT_READ_PERI_REG(UART0_CLOCK_REG);
        DPORT_WRITE_PERI_REG(UART0_CLOCK_REG,
                            clock | DPORT_UART_CLK_EN | DPORT_UART_MEM_CLK_EN);

        const uint32_t reset = DPORT_READ_PERI_REG(UART0_RESET_REG);
        if ((reset & DPORT_UART_RST) != 0) {
            DPORT_WRITE_PERI_REG(UART0_RESET_REG, reset & ~DPORT_UART_RST);
        }
    }
}

/**
 * \brief Wait for the UART0 TX FIFO to empty and the transmitter to become idle.
 * \return True if TX becomes idle within 25 ms, false on timeout.
 */
static bool uart0_wait_for_tx_idle(void)
{
    // Let any pending output from the ROM or bootloader finish.
    const int64_t deadline = esp_timer_get_time() + TX_TIMEOUT_US;
    while ((REG_READ(UART0_STATUS_REG) & (UART_TXFIFO_CNT_M | UART_ST_UTX_OUT_M)) != 0) {
        if (esp_timer_get_time() >= deadline) {
            return false;
        }
    }

    return true;
}

/**
 * \brief Write the integer and fractional fields of the UART0 clock divider.
 * \param[in] divider Validated clock divider in sixteenths.
 */
static void uart0_write_clock_divider(uint32_t divider)
{
    volatile uint32_t *const clkdiv = (volatile uint32_t *)UART0_DIV_REG;
    const uint32_t integer = divider >> 4;

    uint32_t value = *clkdiv;  // Read the register.
    value &= ~(UART_CLKDIV_M | UART_CLKDIV_FRAG_M);
    value |= (integer << UART_CLKDIV_S) | ((divider & UART_CLKDIV_FRAG_V) << UART_CLKDIV_FRAG_S);
    *clkdiv = value;  // Write the updated register value.
}

/**
 * \brief Disable UART0 software flow control and RS-485 mode.
 */
static void uart0_disable_software_flow_control_and_rs485(void)
{
    uint32_t value = REG_READ(UART0_SWFLOW_REG);
    REG_WRITE(UART0_SWFLOW_REG, value & ~UART_SW_FLOW_CON_EN);

    value = REG_READ(UART0_RS485_REG);
    REG_WRITE(UART0_RS485_REG, value & ~(UART_RS485_EN | UART_DL1_EN));
}

/**
 * \brief Enable UART0 FIFO memory and allocate 128 bytes to the TX FIFO.
 */
static void uart0_configure_tx_fifo_memory(void)
{
    const uint32_t value = REG_READ(UART0_MEMORY_REG);
    REG_WRITE(UART0_MEMORY_REG, (value & ~(UART_MEM_PD | UART_TX_SIZE_M)) |
                              (1U << UART_TX_SIZE_S));
}

/**
 * \brief Select the APB clock and configure UART0 for 8N1.
 */
static void uart0_configure_8n1(void)
{
    const uint32_t format_mask = UART_BIT_NUM_M | UART_STOP_BIT_NUM_M |
                                 UART_PARITY_EN | UART_TX_FLOW_EN | UART_TXD_INV |
                                 UART_IRDA_EN | UART_LOOPBACK;
    uint32_t value = REG_READ(UART0_FORMAT_REG) & ~format_mask;
    value |= UART_TICK_REF_ALWAYS_ON | (3U << UART_BIT_NUM_S) | (1U << UART_STOP_BIT_NUM_S);
    REG_WRITE(UART0_FORMAT_REG, value);
}

/**
 * \brief Pulse the UART0 TX FIFO reset bit while preserving the line configuration.
 */
static void uart0_reset_tx_fifo(void)
{
    const uint32_t value = REG_READ(UART0_FORMAT_REG);
    REG_WRITE(UART0_FORMAT_REG, value | UART_TXFIFO_RST);
    REG_WRITE(UART0_FORMAT_REG, value & ~UART_TXFIFO_RST);
}

/**
 * \brief Configure GPIO1 as the native push-pull UART0 TX output.
 */
static void uart0_route_tx_to_gpio1(void)
{
    uint32_t value = REG_READ(TX_PAD_REG);
    REG_WRITE(TX_PAD_REG, value & ~GPIO_PIN1_PAD_DRIVER);

    // Route the native U0TXD function directly to GPIO1 through the IO_MUX.
    value = REG_READ(TX_MUX_REG);
    value &= ~(MCU_SEL_M | FUN_DRV_M | FUN_PU | FUN_PD);
    value |= (FUNC_U0TXD_U0TXD << MCU_SEL_S) | (2U << FUN_DRV_S);
    REG_WRITE(TX_MUX_REG, value);
}

/**
 * \brief Initialize UART0 TX on GPIO1 for 8 data bits, no parity, and 1 stop bit.
 * \param[in] baudrate Requested bit rate in bits per second.
 * \note Transmission stays disabled if the divider is invalid or TX fails to become idle.
 */
void uart0_mmio_init(uint32_t baudrate)
{
    uart0_ready = false;
    const uint32_t divider = uart0_calculate_clock_divider(baudrate);
    if (divider == 0) {
        return;
    }

    uart0_enable_clock_and_release_reset();
    if (!uart0_wait_for_tx_idle()) {
        return;
    }

    uart0_write_clock_divider(divider);
    uart0_disable_software_flow_control_and_rs485();
    uart0_configure_tx_fifo_memory();
    uart0_configure_8n1();
    uart0_reset_tx_fifo();
    uart0_route_tx_to_gpio1();
    uart0_ready = true;
}

/**
 * \brief Wait for space in the UART0 TX FIFO and enqueue one byte.
 * \param[in] data Byte to enqueue.
 * \note If UART0 is unready, the byte is skipped. A 25 ms timeout disables further sends until reinitialization.
 */
void uart0_mmio_send_byte(uint8_t data)
{
    if (!uart0_ready) {
        return;
    }

    const int64_t deadline = esp_timer_get_time() + TX_TIMEOUT_US;
    uint32_t status = REG_READ(UART0_STATUS_REG);
    while (((status & UART_TXFIFO_CNT_M) >> UART_TXFIFO_CNT_S) >= TX_FIFO_DEPTH) {
        if (esp_timer_get_time() >= deadline) {
            uart0_ready = false;
            return;
        }
        status = REG_READ(UART0_STATUS_REG);
    }

    REG_WRITE(UART0_TX_FIFO_REG, data);
}

/**
 * \brief Enqueue the bytes of a string in the UART0 TX FIFO.
 * \param[in] str Pointer to a valid NUL-terminated string.
 * \note The NUL terminator is excluded. An unready UART or a timeout stops the send.
 */
void uart0_mmio_send_string(const char *str)
{
    while (uart0_ready && *str != '\0') {
        uart0_mmio_send_byte((uint8_t)*str++);
    }
}

/**
 * \brief Initialize UART0 at 115200 baud and send the demonstration message once.
 */
void app_main(void)
{
    uart0_mmio_init(115200);
    uart0_mmio_send_string("Hello World from MMIO!\r\n");
}
