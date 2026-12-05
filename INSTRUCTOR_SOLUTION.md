# TP01 · UART0 instructor solution

The application owns UART0 TX on GPIO1. The application console and ESP-IDF
bootloader logging are disabled. The ROM can still send startup output.
Power management is disabled, so the APB clock stays at 80 MHz.

## `uart0_enable_clock_and_release_reset(void)`

Read `DPORT_PERIP_CLK_EN_REG` and set `DPORT_UART_CLK_EN` (bit 2) and
`DPORT_UART_MEM_CLK_EN` (bit 24). The former clocks UART0, while the latter
clocks the shared UART FIFO memory. Read `DPORT_PERIP_RST_EN_REG` and clear
`DPORT_UART_RST` (bit 2) if it is set. Keep both read-modify-write operations
inside `PERIPH_RCC_ATOMIC()`. On ESP32 this uses ESP-IDF's peripheral RCC
critical section to serialize updates to the shared registers across cores
and with other users of that lock. The DPORT access macros implement the
target-specific register accesses.

ESP-IDF references (relative to `$IDF_PATH`):

- `components/soc/esp32/register/soc/dport_reg.h` defines both registers and their masks.
- `components/soc/esp32/include/soc/dport_access.h` defines the DPORT access macros.
- `components/esp_hw_support/include/esp_private/periph_ctrl.h` defines `PERIPH_RCC_ATOMIC()`.

## `uart0_configure_8n1(void)`

Read `UART_CONF0_REG(0)`, clear the format masks, then set the required fields
and write back once. This preserves the other fields in the register.

| Field | Value | Effect |
| --- | ---: | --- |
| `UART_BIT_NUM` | 3 | Eight data bits |
| `UART_STOP_BIT_NUM` | 1 | One stop bit |
| `UART_PARITY_EN` | 0 | Disable parity |
| `UART_TX_FLOW_EN` | 0 | Disable hardware TX flow control |
| `UART_TXD_INV` | 0 | Disable TX inversion |
| `UART_IRDA_EN` | 0 | Disable IrDA |
| `UART_LOOPBACK` | 0 | Disable internal loopback |
| `UART_TICK_REF_ALWAYS_ON` | 1 | Select APB as the baud clock |

The supplied `uart0_reset_tx_fifo()` reads the same register and pulses
`UART_TXFIFO_RST` after the format is configured. Both writes retain the
format bits. Software flow control and RS-485 are disabled separately in
`UART_SWFC_CONF_REG(0)` and `UART_RS485_CONF_REG(0)`.

ESP-IDF references:

- `components/soc/esp32/register/soc/uart_reg.h` defines the registers and fields.
- `components/hal/esp32/include/hal/uart_ll.h` documents the ESP32 clock selection and UART0 FIFO reset behavior in its implementation.

## `uart0_write_clock_divider(uint32_t divider)`

The supplied calculator computes the nearest divider in sixteenths.
For 115200 baud, `round(80,000,000 × 16 / 115,200) = 11111`.
Its upper bits give `11111 >> 4 = 694`, and the lowest four bits give `7`.
The actual divider is `694 + 7/16`, yielding approximately 115201 baud.

Read `UART_CLKDIV_REG(0)`, clear `UART_CLKDIV_M` and
`UART_CLKDIV_FRAG_M`, then insert 694 in `UART_CLKDIV[19:0]` and 7 in
`UART_CLKDIV_FRAG[23:20]`. Together those fields encode `0x7002B6`.
The final write preserves the rest of the register.

ESP-IDF references:

- `components/soc/esp32/register/soc/uart_reg.h` defines the register and the divider masks and shifts.
- `components/soc/esp32/include/soc/soc.h` defines `APB_CLK_FREQ`.

## Manual hardware validation

1. Confirm the board's flash capacity and serial port. The project uses the
   ESP-IDF default flash configuration of 2 MiB, DIO, 40 MHz.
2. Build the project and program the board manually with
   `idf.py -p /dev/ttyUSB0 flash`, replacing the port as needed.
3. Open a terminal at 115200 baud, 8N1, with flow control disabled (or run
   `idf.py -p /dev/ttyUSB0 monitor`). Press EN/RESET to observe the one-shot
   message with its CR/LF terminator.
4. To check the waveform, connect a 3.3 V logic analyzer to GPIO1 with common
   ground. Check idle high, one low start bit, eight data bits sent LSB first,
   one high stop bit, and a bit period of about 8.68 µs.
5. The ROM can leave UART0 operational before the exercise runs. To verify
   the actual initialization, inspect register values before and after the
   exercises with a debugger or use a separate instrumented build that starts
   from a different UART format and divider. For the FIFO and timeout paths,
   exercise an instrumented transmission longer than 128 bytes and check
   that a stalled FIFO suppresses further writes after 25 ms.
