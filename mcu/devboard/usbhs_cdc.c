/* USB CDC-ACM on the CH32V307 USB high-speed controller. See usbhs_cdc.h.
 *
 * Endpoints: EP0 control (64 bytes), EP1 IN interrupt (CDC notifications,
 * never sent), EP2 OUT and EP2 IN bulk (512 bytes at high speed, 64 at full
 * speed). Data toggles are handled by hand, as the controller expects: after
 * each completed transfer the toggle bit in UEPn_x_CTRL is flipped. While an
 * interrupt flag is pending (UC_INT_BUSY) the controller NAKs on its own. */
#include "usbhs_cdc.h"

#include <string.h>

#include "chip.h"
#include "ch32v30x_usb.h"

#define USB_VID 0x1A86u /* WCH, with the PID of WCH's own CDC example */
#define USB_PID 0xFE0Cu
#define EP0_SIZE 64u
#define HS_BULK 512u
#define FS_BULK 64u
#define RX_SIZE 2048u /* rings: powers of two */
#define TX_SIZE 4096u

#define SPEED_TYPE_MASK 0x03u
#define SPEED_HIGH 0x01u

extern uint8_t SystemClockFromHse; /* u13/system.c */

/* ---------------------------------------------------------------- descriptors */

static const uint8_t k_dev_desc[18] = {
    18, USB_DESCR_TYP_DEVICE, 0x00, 0x02, /* USB 2.0 */
    0x02, 0x00, 0x00,                     /* class CDC */
    EP0_SIZE, (uint8_t)USB_VID, (uint8_t)(USB_VID >> 8), (uint8_t)USB_PID, (uint8_t)(USB_PID >> 8),
    0x00, 0x01,                           /* device release 1.00 */
    1, 2, 3,                              /* manufacturer, product, serial strings */
    1,                                    /* one configuration */
};

static const uint8_t k_qualifier[10] = {10, USB_DESCR_TYP_QUALIF, 0x00, 0x02, 0x02, 0x00, 0x00,
                                        EP0_SIZE, 1, 0};

#define CFG_LEN 67u
/* Built at run time: bulk size and interrupt interval depend on the speed, and
 * the same layout serves as the "other speed" descriptor. */
static uint8_t s_cfg[CFG_LEN];

static void build_cfg(uint8_t type, bool high_speed) {
  const uint16_t bulk = high_speed ? HS_BULK : FS_BULK;
  const uint8_t d[CFG_LEN] = {
      9, type, CFG_LEN, 0, 2, 1, 0, 0x80, 50, /* 2 interfaces, bus powered, 100 mA */
      /* interface 0: communications */
      9, USB_DESCR_TYP_INTERF, 0, 0, 1, 0x02, 0x02, 0x01, 0,
      5, USB_DESCR_TYP_CS_INTF, 0x00, 0x10, 0x01,  /* header, CDC 1.10 */
      5, USB_DESCR_TYP_CS_INTF, 0x01, 0x00, 0x01,  /* call management */
      4, USB_DESCR_TYP_CS_INTF, 0x02, 0x02,        /* ACM: line coding + control line state */
      5, USB_DESCR_TYP_CS_INTF, 0x06, 0x00, 0x01,  /* union: 0 controls 1 */
      7, USB_DESCR_TYP_ENDP, 0x81, 0x03, 8, 0, (uint8_t)(high_speed ? 8 : 16),
      /* interface 1: data */
      9, USB_DESCR_TYP_INTERF, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
      7, USB_DESCR_TYP_ENDP, 0x02, 0x02, (uint8_t)bulk, (uint8_t)(bulk >> 8), 0,
      7, USB_DESCR_TYP_ENDP, 0x82, 0x02, (uint8_t)bulk, (uint8_t)(bulk >> 8), 0,
  };
  memcpy(s_cfg, d, sizeof(d));
}

static const uint8_t k_lang[4] = {4, USB_DESCR_TYP_STRING, 0x09, 0x04};
static uint8_t s_str[2 + 2 * 24]; /* scratch for the string being sent */

static uint16_t string_desc(uint8_t index) {
  char ascii[25];
  switch (index) {
    case 1: strcpy(ascii, "OOMWOO"); break;
    case 2: strcpy(ascii, "OOMWOO CH32V307 console"); break;
    case 3: { /* serial = 96-bit chip unique ID, hex */
      static const char hex[] = "0123456789ABCDEF";
      const volatile uint32_t *uid = (const volatile uint32_t *)0x1FFFF7E8u;
      for (int w = 0; w < 3; ++w) {
        const uint32_t v = uid[w];
        for (int i = 0; i < 8; ++i) ascii[w * 8 + i] = hex[(v >> (28 - 4 * i)) & 0xFu];
      }
      ascii[24] = '\0';
      break;
    }
    default: return 0u;
  }
  const uint16_t n = (uint16_t)strlen(ascii);
  s_str[0] = (uint8_t)(2u + 2u * n);
  s_str[1] = USB_DESCR_TYP_STRING;
  for (uint16_t i = 0; i < n; ++i) {
    s_str[2u + 2u * i] = (uint8_t)ascii[i];
    s_str[3u + 2u * i] = 0u;
  }
  return s_str[0];
}

/* ---------------------------------------------------------------- state */

static __attribute__((aligned(4))) uint8_t s_ep0_buf[EP0_SIZE];
static __attribute__((aligned(4))) uint8_t s_ep1_tx[8];
static __attribute__((aligned(4))) uint8_t s_ep2_rx[HS_BULK];
static __attribute__((aligned(4))) uint8_t s_ep2_tx[HS_BULK];

static uint8_t s_rx[RX_SIZE];
static uint8_t s_tx[TX_SIZE];
static volatile uint32_t s_rx_head, s_rx_tail, s_tx_head, s_tx_tail;

static volatile bool s_configured, s_high_speed, s_dtr, s_tx_busy, s_need_zlp, s_rx_paused;
static volatile uint32_t s_rx_bytes, s_tx_bytes, s_rx_dropped, s_tx_dropped, s_bus_resets;
static uint8_t s_line_coding[7] = {0x00, 0xC2, 0x01, 0x00, 0, 0, 8}; /* 115200 8N1 */

/* EP0 transfer in progress */
static USB_SETUP_REQ s_setup;
static const uint8_t *s_ep0_ptr;
static uint16_t s_ep0_left;
static bool s_ep0_zlp;     /* data stage ends on a full packet shorter than wLength */
static bool s_ep0_out;     /* expecting SET_LINE_CODING data */
static uint8_t s_ep0_small[2];

static uint16_t bulk_size(void) { return s_high_speed ? HS_BULK : FS_BULK; }
static uint32_t rx_free(void) { return RX_SIZE - (s_rx_head - s_rx_tail); }

/* ---------------------------------------------------------------- endpoints */

static void ep_data_reset(void) {
  USBHSD->UEP1_TX_LEN = 0u;
  USBHSD->UEP1_TX_CTRL = USBHS_UEP_T_TOG_DATA0 | USBHS_UEP_T_RES_NAK;
  USBHSD->UEP2_TX_LEN = 0u;
  USBHSD->UEP2_TX_CTRL = USBHS_UEP_T_TOG_DATA0 | USBHS_UEP_T_RES_NAK;
  USBHSD->UEP2_RX_CTRL = USBHS_UEP_R_TOG_DATA0 | USBHS_UEP_R_RES_ACK;
  s_tx_busy = false;
  s_need_zlp = false;
  s_rx_paused = false;
}

static void ep_init(void) {
  USBHSD->ENDP_CONFIG = USBHS_UEP1_T_EN | USBHS_UEP2_T_EN | USBHS_UEP2_R_EN;
  USBHSD->ENDP_TYPE = 0u;
  USBHSD->BUF_MODE = 0u;
  USBHSD->UEP0_MAX_LEN = EP0_SIZE;
  USBHSD->UEP2_MAX_LEN = HS_BULK;
  USBHSD->UEP0_DMA = (uint32_t)s_ep0_buf;
  USBHSD->UEP1_TX_DMA = (uint32_t)s_ep1_tx;
  USBHSD->UEP2_RX_DMA = (uint32_t)s_ep2_rx;
  USBHSD->UEP2_TX_DMA = (uint32_t)s_ep2_tx;
  USBHSD->UEP0_TX_LEN = 0u;
  USBHSD->UEP0_TX_CTRL = USBHS_UEP_T_RES_NAK;
  USBHSD->UEP0_RX_CTRL = USBHS_UEP_R_RES_ACK;
  ep_data_reset();
}

/* Starts the next bulk IN packet if the endpoint is free. Called from the
 * ISR, or from thread code with the USB interrupt masked. */
static void tx_kick(void) {
  if (s_tx_busy || !s_configured) return;
  uint32_t n = s_tx_head - s_tx_tail;
  if (n == 0u && !s_need_zlp) return;
  const uint32_t mps = bulk_size();
  if (n > mps) n = mps;
  for (uint32_t i = 0; i < n; ++i) s_ep2_tx[i] = s_tx[(s_tx_tail + i) & (TX_SIZE - 1u)];
  s_tx_tail += n;
  s_tx_bytes += n;
  s_need_zlp = false;
  USBHSD->UEP2_TX_LEN = (uint16_t)n;
  USBHSD->UEP2_TX_CTRL = (USBHSD->UEP2_TX_CTRL & ~USBHS_UEP_T_RES_MASK) | USBHS_UEP_T_RES_ACK;
  s_tx_busy = true;
}

/* ---------------------------------------------------------------- control */

static void ep0_stall(void) {
  USBHSD->UEP0_TX_CTRL = USBHS_UEP_T_TOG_DATA1 | USBHS_UEP_T_RES_STALL;
  USBHSD->UEP0_RX_CTRL = USBHS_UEP_R_TOG_DATA1 | USBHS_UEP_R_RES_STALL;
}

static void ep0_send_chunk(bool first) {
  const uint16_t n = s_ep0_left > EP0_SIZE ? EP0_SIZE : s_ep0_left;
  memcpy(s_ep0_buf, s_ep0_ptr, n);
  s_ep0_ptr += n;
  s_ep0_left -= n;
  USBHSD->UEP0_TX_LEN = n;
  const uint8_t tog = first ? USBHS_UEP_T_TOG_DATA1
                            : (uint8_t)((USBHSD->UEP0_TX_CTRL ^ USBHS_UEP_T_TOG_DATA1) & USBHS_UEP_T_TOG_MASK);
  USBHSD->UEP0_TX_CTRL = tog | USBHS_UEP_T_RES_ACK;
}

static void ep0_status_in(void) {
  USBHSD->UEP0_TX_LEN = 0u;
  USBHSD->UEP0_TX_CTRL = USBHS_UEP_T_TOG_DATA1 | USBHS_UEP_T_RES_ACK;
}

static void on_setup(void) {
  memcpy(&s_setup, s_ep0_buf, sizeof(s_setup));
  USBHSD->UEP0_TX_CTRL = USBHS_UEP_T_TOG_DATA1 | USBHS_UEP_T_RES_NAK;
  USBHSD->UEP0_RX_CTRL = USBHS_UEP_R_TOG_DATA1 | USBHS_UEP_R_RES_NAK;
  s_ep0_out = false;

  const uint8_t type = s_setup.bRequestType & USB_REQ_TYP_MASK;
  const uint8_t recip = s_setup.bRequestType & USB_REQ_RECIP_MASK;
  const uint8_t *data = NULL;
  uint16_t len = 0u;
  bool ok = true;

  if (type == USB_REQ_TYP_STANDARD) {
    switch (s_setup.bRequest) {
      case USB_GET_DESCRIPTOR:
        switch (s_setup.wValue >> 8) {
          case USB_DESCR_TYP_DEVICE: data = k_dev_desc; len = sizeof(k_dev_desc); break;
          case USB_DESCR_TYP_CONFIG:
            s_high_speed = (USBHSD->SPEED_TYPE & SPEED_TYPE_MASK) == SPEED_HIGH;
            build_cfg(USB_DESCR_TYP_CONFIG, s_high_speed);
            data = s_cfg;
            len = CFG_LEN;
            break;
          case USB_DESCR_TYP_SPEED: /* other-speed configuration */
            build_cfg(USB_DESCR_TYP_SPEED, !s_high_speed);
            data = s_cfg;
            len = CFG_LEN;
            break;
          case USB_DESCR_TYP_QUALIF: data = k_qualifier; len = sizeof(k_qualifier); break;
          case USB_DESCR_TYP_STRING:
            if ((s_setup.wValue & 0xFFu) == 0u) {
              data = k_lang;
              len = sizeof(k_lang);
            } else {
              len = string_desc((uint8_t)s_setup.wValue);
              data = s_str;
              ok = len != 0u;
            }
            break;
          default: ok = false; break;
        }
        break;
      case USB_SET_ADDRESS: break; /* applied after the status stage */
      case USB_GET_CONFIGURATION:
        s_ep0_small[0] = s_configured ? 1u : 0u;
        data = s_ep0_small;
        len = 1u;
        break;
      case USB_SET_CONFIGURATION:
        s_configured = (s_setup.wValue & 0xFFu) != 0u;
        ep_data_reset();
        break;
      case USB_GET_INTERFACE:
        s_ep0_small[0] = 0u;
        data = s_ep0_small;
        len = 1u;
        break;
      case USB_SET_INTERFACE: break;
      case USB_GET_STATUS:
        s_ep0_small[0] = 0u;
        s_ep0_small[1] = 0u;
        data = s_ep0_small;
        len = 2u;
        break;
      case USB_CLEAR_FEATURE:
        if (recip == USB_REQ_RECIP_ENDP && (s_setup.wValue & 0xFFu) == USB_REQ_FEAT_ENDP_HALT) {
          switch (s_setup.wIndex & 0xFFu) {
            case 0x82: USBHSD->UEP2_TX_CTRL = USBHS_UEP_T_TOG_DATA0 | USBHS_UEP_T_RES_NAK; s_tx_busy = false; break;
            case 0x02: USBHSD->UEP2_RX_CTRL = USBHS_UEP_R_TOG_DATA0 | USBHS_UEP_R_RES_ACK; break;
            case 0x81: USBHSD->UEP1_TX_CTRL = USBHS_UEP_T_TOG_DATA0 | USBHS_UEP_T_RES_NAK; break;
            default: ok = false; break;
          }
        }
        break;
      case USB_SET_FEATURE: break; /* remote wakeup / test modes: accept, ignore */
      default: ok = false; break;
    }
  } else if (type == USB_REQ_TYP_CLASS) {
    switch (s_setup.bRequest) {
      case CDC_GET_LINE_CODING: data = s_line_coding; len = sizeof(s_line_coding); break;
      case CDC_SET_LINE_CODING: s_ep0_out = true; break;
      case CDC_SET_LINE_CTLSTE: s_dtr = (s_setup.wValue & 1u) != 0u; break;
      case CDC_SEND_BREAK: break;
      default: ok = false; break;
    }
  } else {
    ok = false;
  }

  if (!ok) {
    ep0_stall();
  } else if (s_setup.bRequestType & USB_REQ_TYP_IN) {
    if (len > s_setup.wLength) len = s_setup.wLength;
    s_ep0_ptr = data;
    s_ep0_left = len;
    s_ep0_zlp = len < s_setup.wLength && (len % EP0_SIZE) == 0u;
    ep0_send_chunk(true);
  } else if (s_setup.wLength == 0u) {
    ep0_status_in();
  } else {
    USBHSD->UEP0_RX_CTRL = USBHS_UEP_R_TOG_DATA1 | USBHS_UEP_R_RES_ACK; /* data stage */
  }
}

static void on_ep0_in(void) {
  if ((s_setup.bRequestType & USB_REQ_TYP_IN) == 0u) {
    /* Status stage of a request without IN data is done. */
    if ((s_setup.bRequestType & USB_REQ_TYP_MASK) == USB_REQ_TYP_STANDARD &&
        s_setup.bRequest == USB_SET_ADDRESS) {
      USBHSD->DEV_AD = (uint8_t)(s_setup.wValue & 0x7Fu);
    }
    USBHSD->UEP0_TX_CTRL = USBHS_UEP_T_RES_NAK;
    return;
  }
  if (s_ep0_left > 0u) {
    ep0_send_chunk(false);
  } else if (s_ep0_zlp) {
    s_ep0_zlp = false;
    ep0_send_chunk(false); /* zero-length packet */
  } else {
    USBHSD->UEP0_TX_CTRL = USBHS_UEP_T_RES_NAK;
    USBHSD->UEP0_RX_CTRL = USBHS_UEP_R_TOG_DATA1 | USBHS_UEP_R_RES_ACK; /* status OUT */
  }
}

static void on_ep0_out(uint8_t st) {
  if ((st & USBHS_UIS_TOG_OK) == 0u) return;
  if (s_ep0_out) {
    const uint16_t n = USBHSD->RX_LEN;
    memcpy(s_line_coding, s_ep0_buf, n < sizeof(s_line_coding) ? n : sizeof(s_line_coding));
    s_ep0_out = false;
    USBHSD->UEP0_RX_CTRL = USBHS_UEP_R_RES_NAK;
    ep0_status_in();
  } else {
    USBHSD->UEP0_RX_CTRL = USBHS_UEP_R_RES_NAK; /* status OUT of an IN request */
  }
}

/* ---------------------------------------------------------------- bulk */

static void on_ep2_out(uint8_t st) {
  if ((st & USBHS_UIS_TOG_OK) == 0u) return; /* repeated packet: drop, keep toggle */
  const uint32_t n = USBHSD->RX_LEN;
  USBHSD->UEP2_RX_CTRL ^= USBHS_UEP_R_TOG_DATA1;
  for (uint32_t i = 0; i < n; ++i) {
    if (rx_free() == 0u) {
      ++s_rx_dropped;
      continue;
    }
    s_rx[s_rx_head & (RX_SIZE - 1u)] = s_ep2_rx[i];
    ++s_rx_head;
  }
  s_rx_bytes += n;
  if (rx_free() < HS_BULK) { /* no room for another packet: NAK until read */
    USBHSD->UEP2_RX_CTRL = (USBHSD->UEP2_RX_CTRL & ~USBHS_UEP_R_RES_MASK) | USBHS_UEP_R_RES_NAK;
    s_rx_paused = true;
  }
}

static void on_ep2_in(void) {
  const bool full = USBHSD->UEP2_TX_LEN == bulk_size();
  USBHSD->UEP2_TX_CTRL = (uint8_t)(((USBHSD->UEP2_TX_CTRL ^ USBHS_UEP_T_TOG_DATA1) & ~USBHS_UEP_T_RES_MASK) |
                                   USBHS_UEP_T_RES_NAK);
  s_tx_busy = false;
  s_need_zlp = full && s_tx_head == s_tx_tail; /* end a transfer of full packets */
  tx_kick();
}

void USBHS_IRQHandler(void) ISR;
void USBHS_IRQHandler(void) {
  const uint8_t fg = USBHSD->INT_FG;
  const uint8_t st = USBHSD->INT_ST;
  if (fg & USBHS_UIF_TRANSFER) {
    const uint8_t ep = st & USBHS_UIS_ENDP_MASK;
    switch (st & USBHS_UIS_TOKEN_MASK) {
      case USBHS_UIS_TOKEN_IN:
        if (ep == 0u) on_ep0_in();
        else if (ep == 2u) on_ep2_in();
        else if (ep == 1u) USBHSD->UEP1_TX_CTRL = (USBHSD->UEP1_TX_CTRL & ~USBHS_UEP_T_RES_MASK) | USBHS_UEP_T_RES_NAK;
        break;
      case USBHS_UIS_TOKEN_OUT:
        if (ep == 0u) on_ep0_out(st);
        else if (ep == 2u) on_ep2_out(st);
        break;
      default: break;
    }
    USBHSD->INT_FG = USBHS_UIF_TRANSFER;
  } else if (fg & USBHS_UIF_SETUP_ACT) {
    on_setup();
    USBHSD->INT_FG = USBHS_UIF_SETUP_ACT;
  } else if (fg & USBHS_UIF_BUS_RST) {
    s_configured = false;
    s_dtr = false;
    ++s_bus_resets;
    USBHSD->DEV_AD = 0u;
    ep_init();
    USBHSD->INT_FG = USBHS_UIF_BUS_RST;
  } else if (fg & USBHS_UIF_SUSPEND) {
    USBHSD->INT_FG = USBHS_UIF_SUSPEND;
  } else {
    USBHSD->INT_FG = fg;
  }
}

/* ---------------------------------------------------------------- API */

bool usbhs_cdc_init(void) {
  if (!SystemClockFromHse) return false;
  RCC_USBCLK48MConfig(RCC_USBCLK48MCLKSource_USBPHY);
  RCC_USBHSPLLCLKConfig(RCC_HSBHSPLLCLKSource_HSE);
  RCC_USBHSConfig(RCC_USBPLL_Div2); /* 8 MHz crystal / 2 = 4 MHz PLL reference */
  RCC_USBHSPLLCKREFCLKConfig(RCC_USBHSPLLCKREFCLK_4M);
  RCC_USBHSPHYPLLALIVEcmd(ENABLE);
  RCC_AHBPeriphClockCmd(RCC_AHBPeriph_USBHS, ENABLE);

  USBHSD->CONTROL = USBHS_UC_CLR_ALL | USBHS_UC_RESET_SIE;
  for (volatile uint32_t i = 0; i < 2000u; ++i) {
  } /* > 10 us */
  USBHSD->CONTROL &= ~USBHS_UC_RESET_SIE;
  USBHSD->HOST_CTRL = USBHS_UH_PHY_SUSPENDM;
  USBHSD->CONTROL = USBHS_UC_DMA_EN | USBHS_UC_INT_BUSY | USBHS_UC_SPEED_HIGH;
  USBHSD->INT_EN = USBHS_UIE_SETUP_ACT | USBHS_UIE_TRANSFER | USBHS_UIE_DETECT | USBHS_UIE_SUSPEND;
  ep_init();
  USBHSD->CONTROL |= USBHS_UC_DEV_PU_EN; /* connect: pull-up on D+ */
  NVIC_EnableIRQ(USBHS_IRQn);
  return true;
}

int usbhs_cdc_getc(void) {
  if (s_rx_head == s_rx_tail) return -1;
  const uint8_t c = s_rx[s_rx_tail & (RX_SIZE - 1u)];
  ++s_rx_tail;
  if (s_rx_paused && rx_free() >= HS_BULK) {
    NVIC_DisableIRQ(USBHS_IRQn);
    s_rx_paused = false;
    USBHSD->UEP2_RX_CTRL = (USBHSD->UEP2_RX_CTRL & ~USBHS_UEP_R_RES_MASK) | USBHS_UEP_R_RES_ACK;
    NVIC_EnableIRQ(USBHS_IRQn);
  }
  return c;
}

uint32_t usbhs_cdc_write(const void *data, uint32_t len) {
  if (!s_configured) return 0u;
  const uint8_t *p = (const uint8_t *)data;
  NVIC_DisableIRQ(USBHS_IRQn);
  uint32_t n = 0u;
  while (n < len && s_tx_head - s_tx_tail < TX_SIZE) {
    s_tx[s_tx_head & (TX_SIZE - 1u)] = p[n++];
    ++s_tx_head;
  }
  s_tx_dropped += len - n;
  tx_kick();
  NVIC_EnableIRQ(USBHS_IRQn);
  return n;
}

uint32_t usbhs_cdc_tx_free(void) { return TX_SIZE - (s_tx_head - s_tx_tail); }

void usbhs_cdc_status(usbhs_cdc_status_t *s) {
  s->configured = s_configured;
  s->high_speed = s_high_speed;
  s->dtr = s_dtr;
  s->baud = (uint32_t)s_line_coding[0] | ((uint32_t)s_line_coding[1] << 8) |
            ((uint32_t)s_line_coding[2] << 16) | ((uint32_t)s_line_coding[3] << 24);
  s->rx_bytes = s_rx_bytes;
  s->tx_bytes = s_tx_bytes;
  s->rx_dropped = s_rx_dropped;
  s->tx_dropped = s_tx_dropped;
  s->bus_resets = s_bus_resets;
}
