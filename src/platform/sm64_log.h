// Minimal logging for the platform layer.
//
// Serial.printf() goes through the Arduino UART driver, which takes a FreeRTOS
// mutex. When it is called from inside the game engine's setup path (with the
// engine holding the CPU and no idle task running) that mutex can be contended
// and the call spins until the task watchdog fires - which looks like a hang in
// whatever function happened to be printing.
//
// ets_printf() is the mask ROM's own UART writer: polled, no locks, no
// allocation, safe from any context including before the scheduler starts.
// The cost is that it understands only a subset of printf formats, which is
// fine for the numbers this layer prints.

#ifndef SM64_LOG_H
#define SM64_LOG_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

// Mask ROM's polled UART writer (PROVIDE(esp_rom_printf = ets_printf) in
// esp32s3.rom.api.ld).
int ets_printf(const char *fmt, ...);

#define ESP_LOG(...) ets_printf(__VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif
