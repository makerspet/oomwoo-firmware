/* USB CDC-ACM serial port on the CH32V307's USB high-speed controller
 * (PB6/PB7: the robot's phone port, and one USB-C port on the dev board).
 *
 * Interrupt driven with RX and TX rings; the host sees a plain COM port
 * (Windows 10+ binds its built-in usbser driver, Linux cdc_acm). Runs at high
 * speed (512-byte packets) or full speed (64), whichever the host offers.
 * Needs the 8 MHz crystal: the USB PHY PLL takes HSE / 2. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
  bool configured;     /* host has selected the configuration */
  bool high_speed;
  bool dtr;            /* host has the port open (most terminals set DTR) */
  uint32_t baud;       /* what the host asked for; meaningless for USB */
  uint32_t rx_bytes, tx_bytes, rx_dropped, tx_dropped, bus_resets;
} usbhs_cdc_status_t;

/* Returns false if the crystal is not running (no USB HS without it). */
bool usbhs_cdc_init(void);
int usbhs_cdc_getc(void); /* -1 if empty */
/* Queues bytes; drops what does not fit (and counts it). Data is dropped
 * while no host is connected. Returns the number queued. */
uint32_t usbhs_cdc_write(const void *data, uint32_t len);
uint32_t usbhs_cdc_tx_free(void); /* bytes that fit in the TX ring now */
void usbhs_cdc_status(usbhs_cdc_status_t *s);
