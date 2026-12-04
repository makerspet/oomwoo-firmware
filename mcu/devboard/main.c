/* Bring-up firmware for a CH32V307VCT6 development board (AliExpress "CH32V307
 * core board": 8 MHz and 32.768 kHz crystals, LED1 PA15, LED2 PB4, USR button
 * PB3, USB-C on PB6/PB7 (USB HS) and on PA11/PA12 (USB FS), 10 Mbit Ethernet,
 * TF card, 24C32 EEPROM, W25Q SPI flash).
 *
 * The console runs on the USB HS port as a USB serial port (the same
 * controller and pins as the robot's phone port) and, in parallel, on USART1
 * (PA9 TX, PA10 RX, 115200 8N1) for a WCH-LinkE. It drives only the two LEDs:
 * every other pin stays an input unless a command says otherwise.
 *
 * Build: make -C mcu devboard. Flash: wchisp flash build/devboard/devboard.bin
 * (hold BOOT0, tap RST, release BOOT0), or wlink with a WCH-LinkE. */
#include <string.h>

#include "chip.h"
#include "cli.h"
#include "gpio.h"
#include "systime.h"
#include "uart.h"
#include "usbhs_cdc.h"

#define HCLK_HZ 144000000u
#define PCLK2_HZ 72000000u

extern uint8_t SystemClockFromHse; /* u13/system.c */

static const pin_t k_led1 = {GPIOA, 15};
static const pin_t k_led2 = {GPIOB, 4};
static const pin_t k_usr = {GPIOB, 3};

static uart_t s_uart;
static bool s_blink = true;
static uint32_t s_reset_flags;
static bool s_usb_ok;

void USART1_IRQHandler(void) ISR;
void USART1_IRQHandler(void) { uart_irq(&s_uart); }

static void console_write(const char *s, uint32_t len) {
  usbhs_cdc_write(s, len);
  uart_write(&s_uart, s, len);
}

/* ---------------------------------------------------------------- helpers */

static bool parse_pin(const char *s, pin_t *p) {
  static GPIO_TypeDef *const ports[] = {GPIOA, GPIOB, GPIOC, GPIOD, GPIOE};
  char c = s[0];
  if (c == 'P' || c == 'p') c = *++s;
  if (c >= 'a' && c <= 'e') c = (char)(c - 'a' + 'A');
  if (c < 'A' || c > 'E') return false;
  long n;
  if (!cli_int(s + 1, &n) || n < 0 || n > 15) return false;
  p->port = ports[c - 'A'];
  p->num = (uint8_t)n;
  return true;
}

static const char *reset_cause(uint32_t f) {
  if (f & RCC_LPWRRSTF) return "low power";
  if (f & RCC_WWDGRSTF) return "window watchdog";
  if (f & RCC_IWDGRSTF) return "watchdog";
  if (f & RCC_SFTRSTF) return "software";
  if (f & RCC_PORRSTF) return "power on";
  if (f & RCC_PINRSTF) return "RST pin";
  return "unknown";
}

/* ---------------------------------------------------------------- commands */

static void cmd_info(int argc, char **argv) {
  const uint32_t chip_id = *(const volatile uint32_t *)0x1FFFF704u;
  const uint16_t flash_kb = *(const volatile uint16_t *)0x1FFFF7E0u;
  const volatile uint32_t *uid = (const volatile uint32_t *)0x1FFFF7E8u;
  static const char *const split[] = {"192 KB flash + 128 KB RAM", "224 KB flash + 96 KB RAM",
                                      "256 KB flash + 64 KB RAM", "288 KB flash + 32 KB RAM"};
  const uint32_t obr = FLASH->OBR;
  cli_printf("chip ID %08lx (CH32V307VCT6 is 30700518), flash %u KB total\n", (unsigned long)chip_id,
             flash_kb);
  cli_printf("unique ID %08lx %08lx %08lx\n", (unsigned long)uid[0], (unsigned long)uid[1],
             (unsigned long)uid[2]);
  cli_printf("option bytes OBR %08lx: %s, read protection %s\n", (unsigned long)obr,
             split[(obr >> 8) & 3u], (obr & 2u) ? "ON" : "off");
  cli_printf("clock %lu MHz from %s, reset by %s\n", (unsigned long)(SystemCoreClock / 1000000u),
             SystemClockFromHse ? "the 8 MHz crystal" : "HSI (crystal FAILED)", reset_cause(s_reset_flags));
  cli_printf("USB HS console %s\n", s_usb_ok ? "running" : "off (needs the crystal)");
}

static void cmd_usb(int argc, char **argv) {
  usbhs_cdc_status_t s;
  usbhs_cdc_status(&s);
  cli_printf("configured %d, %s speed, DTR %d, host baud %lu\n", s.configured, s.high_speed ? "high" : "full",
             s.dtr, (unsigned long)s.baud);
  cli_printf("rx %lu bytes (%lu dropped), tx %lu bytes (%lu dropped), bus resets %lu\n",
             (unsigned long)s.rx_bytes, (unsigned long)s.rx_dropped, (unsigned long)s.tx_bytes,
             (unsigned long)s.tx_dropped, (unsigned long)s.bus_resets);
}

static void cmd_led(int argc, char **argv) {
  long n;
  bool on;
  if (argc == 2 && strcmp(argv[1], "blink") == 0) {
    s_blink = true;
    return;
  }
  if (argc != 3 || !cli_int(argv[1], &n) || (n != 1 && n != 2) || !cli_on_off(argv[2], &on)) {
    cli_printf("usage: led <1|2> <on|off>  (drives the pin high for on), or: led blink\n");
    return;
  }
  s_blink = false;
  pin_write(n == 1 ? k_led1 : k_led2, on);
  cli_printf("LED%ld pin %s\n", n, on ? "high" : "low");
}

static void cmd_gpio(int argc, char **argv) {
  static GPIO_TypeDef *const ports[] = {GPIOA, GPIOB, GPIOC, GPIOD, GPIOE};
  for (int i = 0; i < 5; ++i) {
    const uint32_t v = ports[i]->INDR & 0xFFFFu;
    char bits[17];
    for (int b = 0; b < 16; ++b) bits[b] = (v >> (15 - b)) & 1u ? '1' : '0';
    bits[16] = '\0';
    cli_printf("P%c 15..0 %s (%04lx)\n", 'A' + i, bits, (unsigned long)v);
  }
}

static void cmd_lse(int argc, char **argv) {
  RCC->APB1PCENR |= RCC_PWREN | RCC_BKPEN;
  PWR->CTLR |= PWR_CTLR_DBP;
  RCC->BDCTLR |= RCC_LSEON;
  const uint32_t t0 = systime_ms();
  while ((RCC->BDCTLR & RCC_LSERDY) == 0u && systime_ms() - t0 < 3000u) {
  }
  if (RCC->BDCTLR & RCC_LSERDY) {
    cli_printf("32.768 kHz crystal running after %lu ms\n", (unsigned long)(systime_ms() - t0));
  } else {
    cli_printf("32.768 kHz crystal did NOT start in 3 s\n");
  }
}

static void cmd_ram(int argc, char **argv) {
  static uint32_t buf[4096]; /* 16 KB */
  uint32_t errors = 0u;
  for (uint32_t pass = 0; pass < 3u; ++pass) {
    for (uint32_t i = 0; i < 4096u; ++i) {
      buf[i] = pass == 0u ? 0x55AA55AAu : pass == 1u ? ~0x55AA55AAu : i * 2654435761u;
    }
    for (uint32_t i = 0; i < 4096u; ++i) {
      const uint32_t want = pass == 0u ? 0x55AA55AAu : pass == 1u ? ~0x55AA55AAu : i * 2654435761u;
      if (buf[i] != want) ++errors;
    }
  }
  cli_printf("RAM test, 16 KB x 3 patterns: %lu errors\n", (unsigned long)errors);
}

/* Bit-banged I2C scan on any two pins, open drain with the internal pull-ups,
 * so a wrong guess cannot fight another driver. */
static pin_t s_scl, s_sda;
static void i2c_delay(void) { systime_delay_us(5); }
static void sda_set(bool v) { pin_mode(s_sda, v ? PM_IN_PULL : PM_OUT_OD); }
static void scl_set(bool v) { pin_mode(s_scl, v ? PM_IN_PULL : PM_OUT_OD); }
static bool i2c_addr_ack(uint8_t addr7) {
  sda_set(true);
  scl_set(true);
  i2c_delay();
  sda_set(false); /* start */
  i2c_delay();
  scl_set(false);
  const uint8_t byte = (uint8_t)(addr7 << 1); /* write */
  for (int i = 7; i >= 0; --i) {
    sda_set((byte >> i) & 1u);
    i2c_delay();
    scl_set(true);
    i2c_delay();
    scl_set(false);
  }
  sda_set(true);
  i2c_delay();
  scl_set(true);
  i2c_delay();
  const bool ack = !pin_read(s_sda);
  scl_set(false);
  sda_set(false); /* stop */
  i2c_delay();
  scl_set(true);
  i2c_delay();
  sda_set(true);
  i2c_delay();
  return ack;
}

static void cmd_i2c(int argc, char **argv) {
  if (argc != 3 || !parse_pin(argv[1], &s_scl) || !parse_pin(argv[2], &s_sda)) {
    cli_printf("usage: i2c <scl> <sda>, e.g. i2c B10 B11\n");
    return;
  }
  pin_low(s_scl); /* output bit low: OD drives low, input mode pulls up */
  pin_low(s_sda);
  scl_set(true);
  sda_set(true);
  systime_delay_us(100);
  if (!pin_read(s_scl) || !pin_read(s_sda)) {
    cli_printf("a line is held low (SCL %d, SDA %d): not an idle I2C bus\n", pin_read(s_scl), pin_read(s_sda));
    pin_mode(s_scl, PM_IN_FLOAT);
    pin_mode(s_sda, PM_IN_FLOAT);
    return;
  }
  uint32_t found = 0u;
  for (uint8_t a = 0x08; a < 0x78; ++a) {
    if (i2c_addr_ack(a)) {
      cli_printf("  0x%02x%s\n", a, (a & 0x78u) == 0x50u ? " (EEPROM range)" : "");
      ++found;
    }
  }
  cli_printf("%lu device(s)\n", (unsigned long)found);
  pin_mode(s_scl, PM_IN_FLOAT);
  pin_mode(s_sda, PM_IN_FLOAT);
}

/* Sends <kb> KB of text to the USB port as fast as it drains, for a host-side
 * throughput test; ends with "END <kb>\n". */
static void cmd_speed(int argc, char **argv) {
  long kb;
  if (argc != 2 || !cli_int(argv[1], &kb) || kb < 1 || kb > 100000) {
    cli_printf("usage: speed <kb>\n");
    return;
  }
  static char line[64];
  for (int i = 0; i < 63; ++i) line[i] = (char)('A' + i % 26);
  line[63] = '\n';
  const uint32_t t0 = systime_ms();
  for (long i = 0; i < kb * 16; ++i) {
    while (usbhs_cdc_tx_free() < sizeof(line)) {
      usbhs_cdc_status_t s;
      usbhs_cdc_status(&s);
      if (!s.dtr || systime_ms() - t0 > 60000u) return; /* host went away */
    }
    usbhs_cdc_write(line, sizeof(line));
  }
  cli_printf("END %ld\n", kb);
}

static void cmd_reboot(int argc, char **argv) {
  cli_printf("rebooting\n");
  systime_delay_us(20000);
  NVIC_SystemReset();
}

static const cli_cmd_t k_cmds[] = {
    {"info", "chip ID, flash/RAM split, clocks, reset cause", cmd_info},
    {"usb", "USB HS console status", cmd_usb},
    {"led", "<1|2> <on|off> | blink", cmd_led},
    {"gpio", "input levels of every pin", cmd_gpio},
    {"lse", "start the 32.768 kHz crystal", cmd_lse},
    {"ram", "16 KB RAM pattern test", cmd_ram},
    {"i2c", "<scl> <sda>: scan, open drain (e.g. B10 B11)", cmd_i2c},
    {"speed", "<kb>: send test data over USB as fast as it drains", cmd_speed},
    {"reboot", "software reset", cmd_reboot},
};

/* ---------------------------------------------------------------- main */

int main(void) {
  s_reset_flags = RCC->RSTSCKR;
  RCC->RSTSCKR |= RCC_RMVF;
  RCC->APB2PCENR |= RCC_AFIOEN | RCC_IOPAEN | RCC_IOPBEN | RCC_IOPCEN | RCC_IOPDEN | RCC_IOPEEN | RCC_USART1EN;
  systime_init(HCLK_HZ);

  pin_output(k_led1, false, PM_OUT_PP_2M);
  pin_output(k_led2, false, PM_OUT_PP_2M);
  pin_high(k_usr); /* pull-up */
  pin_mode(k_usr, PM_IN_PULL);

  pin_output((pin_t){GPIOA, 9}, true, PM_AF_PP);  /* USART1 TX */
  pin_high((pin_t){GPIOA, 10});
  pin_mode((pin_t){GPIOA, 10}, PM_IN_PULL);       /* USART1 RX */
  uart_init(&s_uart, USART1, PCLK2_HZ, 115200u, USART1_IRQn, 0xA0);

  s_usb_ok = usbhs_cdc_init();
  cli_init(console_write, k_cmds, sizeof(k_cmds) / sizeof(k_cmds[0]), "v307> ");
  cli_printf("OOMWOO CH32V307 dev board bring-up %d (type help)\n", FW_VERSION);

  bool usr_was = false;
  bool cfg_was = false;
  for (;;) {
    int c;
    while ((c = usbhs_cdc_getc()) >= 0) cli_feed((char)c);
    while ((c = uart_getc(&s_uart)) >= 0) cli_feed((char)c);

    const uint32_t now = systime_ms();
    if (s_blink) {
      pin_write(k_led1, (now % 1000u) < 100u);     /* heartbeat */
    }
    const bool usr = !pin_read(k_usr);
    if (s_blink) pin_write(k_led2, usr);
    if (usr != usr_was) {
      cli_printf("USR button %s (PB3 %s)\n", usr ? "pressed" : "released", usr ? "low" : "high");
      usr_was = usr;
    }
    usbhs_cdc_status_t st;
    usbhs_cdc_status(&st);
    if (st.dtr != cfg_was) { /* greet whoever opens the port */
      cfg_was = st.dtr;
      if (st.dtr) cli_printf("\nOOMWOO CH32V307 dev board bring-up %d (type help)\nv307> ", FW_VERSION);
    }
  }
}
