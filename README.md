# TP01 · ESP32 UART0 instructor project

This reference application sends `Hello World from MMIO!` followed by CR/LF
once on UART0 TX (GPIO1), using explicit register accesses. It targets the
ESP32-WROOM-32 and uses ESP-IDF v5.5.5.

```sh
source ~/esp/esp-idf/export.sh
idf.py --version
idf.py set-target esp32
idf.py build
idf.py size
```

See [INSTRUCTOR_SOLUTION.md](INSTRUCTOR_SOLUTION.md) for the register
configuration, divider calculation, and manual hardware validation.
