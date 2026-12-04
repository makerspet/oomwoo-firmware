// GC2145 camera module bring-up on an ESP32-S3 camera board (N16R8).
//
// Finds the camera by trying the common ESP32-S3 camera board pinouts, then
// answers simple commands over USB serial so a PC script (camera.py) can grab
// frames, change the resolution and read or write sensor registers.
//
// The GC2145 has no JPEG encoder: frames come out as RGB565 and are encoded to
// JPEG on the ESP32 before they are sent.
//
// Commands (one per line):
//   i            camera and board info
//   c            capture one frame; reply "JPEG <len> <w> <h>\n" + bytes + "\nEND\n"
//   q <1-100>    JPEG quality for c (default 80)
//   s <n>        frame size (framesize_t: 5 QVGA, 8 VGA, 9 SVGA, 10 XGA, 11 HD, 13 UXGA)
//   f            frames per second over 2 s (no encoding)
//   h / v        toggle horizontal mirror / vertical flip
//   r <reg>      read a sensor register (hex)
//   w <reg> <v>  write a sensor register (hex)
//
// Build and flash: ./build.sh COM12 (arduino-esp32 2.0.17, esptool >= 4.8).
//
// What clean frames needed (2026-12-03, ESP32-S3-EYE pinout, GC2145 at 0x3C):
// - XCLK 16 MHz, not 20: at 20 MHz every RGB565 frame came 15360 bytes short
//   and was dropped (see find_camera()).
// - From SVGA up, a slower pixel clock (P0 0xFA = 0x30, default 0x10): at the
//   default the S3 loses bytes, lines skew and colours break up.
// - The driver's FB-SIZE log line crashes the chip (cam_task stack): log_hook().
// - frame2jpg() stops at 128 KB: capture() encodes through frame2jpg_cb().
// Measured: QVGA 28.6 fps, VGA 10.6, SVGA 4.0, XGA 4.4, HD 7.0, UXGA 2.2.
// Field of view: only SVGA (the full sensor subsampled 1/2) and UXGA show the
// whole field; the driver crops the other sizes. The stock lens is sharp in the
// middle and soft at the edges. Reference shots at each size are in shots/.
#include <Arduino.h>

#include "esp_camera.h"
#include "esp_log.h"
#include "img_converters.h"

struct Pinout; // for the prototypes the Arduino builder inserts here

// The camera driver logs "FB-SIZE: got != expected" from cam_task, whose 2 KB
// stack is too small for printf: the log line itself crashes the chip. This
// hook swallows every log line from cam_task and keeps the FB-SIZE numbers.
static vprintf_like_t g_prev_vprintf;
static volatile uint32_t g_cam_log_count, g_fbsize_count, g_fbsize_got, g_fbsize_want;

static int log_hook(const char *fmt, va_list ap) {
  if (strcmp(pcTaskGetName(nullptr), "cam_task") != 0) return g_prev_vprintf(fmt, ap);
  g_cam_log_count++;
  if (strstr(fmt, "FB-SIZE")) {
    va_list a;
    va_copy(a, ap);
    (void)va_arg(a, unsigned);     // timestamp
    (void)va_arg(a, const char *); // tag
    g_fbsize_got = va_arg(a, unsigned);
    g_fbsize_want = va_arg(a, unsigned);
    va_end(a);
    g_fbsize_count++;
  }
  return 0;
}

struct Pinout {
  const char *name;
  int pwdn, reset, xclk, sda, scl, d7, d6, d5, d4, d3, d2, d1, d0, vsync, href, pclk;
};

// d7..d0 are the camera data lines Y9..Y2 (the 8 most significant bits).
static const Pinout kPinouts[] = {
    // ESP32-S3-EYE layout, also used by the Freenove ESP32-S3 WROOM CAM and most
    // "ESP32-S3-CAM N16R8" boards
    {"ESP32-S3-EYE / ESP32-S3-CAM", -1, -1, 15, 4, 5, 16, 17, 18, 12, 10, 8, 9, 11, 6, 7, 13},
    {"Seeed XIAO ESP32S3 Sense", -1, -1, 10, 40, 39, 48, 11, 12, 14, 16, 18, 17, 15, 38, 47, 13},
    {"M5Stack CoreS3 / Unit CamS3", -1, -1, 11, 17, 41, 13, 4, 48, 46, 42, 3, 39, 40, 10, 14, 45},
};

static const Pinout *g_pins = nullptr;
static int g_quality = 80;

static int g_xclk_hz;

static camera_config_t make_config(const Pinout &p, int xclk_hz, framesize_t fs = FRAMESIZE_VGA) {
  camera_config_t c = {};
  c.pin_pwdn = p.pwdn;
  c.pin_reset = p.reset;
  c.pin_xclk = p.xclk;
  c.pin_sccb_sda = p.sda;
  c.pin_sccb_scl = p.scl;
  c.pin_d7 = p.d7;
  c.pin_d6 = p.d6;
  c.pin_d5 = p.d5;
  c.pin_d4 = p.d4;
  c.pin_d3 = p.d3;
  c.pin_d2 = p.d2;
  c.pin_d1 = p.d1;
  c.pin_d0 = p.d0;
  c.pin_vsync = p.vsync;
  c.pin_href = p.href;
  c.pin_pclk = p.pclk;
  c.xclk_freq_hz = xclk_hz;
  c.ledc_timer = LEDC_TIMER_0;
  c.ledc_channel = LEDC_CHANNEL_0;
  c.pixel_format = PIXFORMAT_RGB565;
  c.frame_size = fs;
  c.jpeg_quality = 12; // unused for RGB565
  // Two buffers if they fit in PSRAM next to the JPEG output buffer (half a
  // frame); UXGA RGB565 is 3.8 MB a frame, so UXGA gets one.
  const size_t frame = (size_t)resolution[fs].width * resolution[fs].height * 2;
  c.fb_count = 2 * frame + frame / 2 + 256 * 1024 < ESP.getFreePsram() ? 2 : 1;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.grab_mode = c.fb_count > 1 ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY;
  return c;
}

static const char *sensor_name(uint16_t pid) {
  switch (pid) {
    case GC2145_PID: return "GC2145";
    case GC0308_PID: return "GC0308";
    case GC032A_PID: return "GC032A";
    case OV2640_PID: return "OV2640";
    case OV3660_PID: return "OV3660";
    case OV5640_PID: return "OV5640";
    default: return "unknown";
  }
}

static void print_info() {
  Serial.printf("chip %s rev %d, %d cores, %u MHz; flash %u MB; PSRAM %u KB free %u KB\n",
                ESP.getChipModel(), ESP.getChipRevision(), ESP.getChipCores(), ESP.getCpuFreqMHz(),
                ESP.getFlashChipSize() >> 20, ESP.getPsramSize() >> 10, ESP.getFreePsram() >> 10);
  sensor_t *s = esp_camera_sensor_get();
  if (!s) {
    Serial.println("camera: not found");
    return;
  }
  Serial.printf("camera: %s (PID 0x%04X, SCCB addr 0x%02X) on the %s pinout, XCLK %d MHz\n",
                sensor_name(s->id.PID), s->id.PID, s->slv_addr, g_pins->name, s->xclk_freq_hz / 1000000);
  Serial.printf("frame size %d (%ux%u), mirror %d, flip %d\n", s->status.framesize,
                resolution[s->status.framesize].width, resolution[s->status.framesize].height,
                s->status.hmirror, s->status.vflip);
  Serial.printf("driver: %u log lines from cam_task, %u bad frame sizes (last %u bytes, want %u)\n",
                g_cam_log_count, g_fbsize_count, g_fbsize_got, g_fbsize_want);
}

static bool find_camera() {
  for (const Pinout &p : kPinouts) {
    // 16 MHz, not the usual 20: in this camera driver (arduino-esp32 2.0.17) the
    // S3 DMAs straight into PSRAM only at 16 MHz. At 20 MHz it copies through
    // internal RAM and every RGB565 frame came up 15360 bytes short and was dropped.
    for (int mhz : {16, 10}) {
      camera_config_t cfg = make_config(p, mhz * 1000000);
      Serial.printf("trying %s, XCLK %d MHz ... ", p.name, mhz);
      esp_err_t err = esp_camera_init(&cfg);
      if (err == ESP_OK) {
        Serial.println("found");
        g_pins = &p;
        g_xclk_hz = mhz * 1000000;
        return true;
      }
      Serial.printf("no (%s)\n", esp_err_to_name(err));
      if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_NOT_SUPPORTED) break; // no sensor on this bus
    }
  }
  return false;
}

static camera_fb_t *fresh_frame() {
  // With GRAB_LATEST the first buffer may be stale; drop it.
  camera_fb_t *fb = esp_camera_fb_get();
  if (fb) esp_camera_fb_return(fb);
  return esp_camera_fb_get();
}

static void capture() {
  camera_fb_t *fb = fresh_frame();
  if (!fb) {
    Serial.println("ERR capture failed");
    return;
  }
  // frame2jpg() caps its output at 128 KB, which cuts off HD and UXGA frames:
  // encode through the callback into a PSRAM buffer of 1 byte per pixel (a
  // quality-80 JPEG of a real scene needs well under half of that).
  struct Out {
    uint8_t *buf;
    size_t cap, len;
  } out = {(uint8_t *)ps_malloc(fb->len / 2), fb->len / 2, 0};
  if (!out.buf) {
    esp_camera_fb_return(fb);
    Serial.println("ERR out of PSRAM");
    return;
  }
  auto sink = [](void *arg, size_t index, const void *data, size_t n) -> size_t {
    Out *o = (Out *)arg;
    if (index + n > o->cap) return 0;
    memcpy(o->buf + index, data, n);
    o->len = index + n;
    return n;
  };
  const uint32_t t0 = millis();
  const bool ok = frame2jpg_cb(fb, g_quality, sink, &out);
  const uint32_t enc_ms = millis() - t0;
  const int w = fb->width, h = fb->height;
  esp_camera_fb_return(fb);
  uint8_t *jpg = out.buf;
  const size_t len = out.len;
  if (!ok) {
    free(jpg);
    Serial.println("ERR jpeg encode failed");
    return;
  }
  Serial.printf("JPEG %u %d %d %u\n", (unsigned)len, w, h, (unsigned)enc_ms);
  Serial.flush();
  for (size_t off = 0; off < len;) off += Serial.write(jpg + off, min((size_t)4096, len - off));
  Serial.print("\nEND\n");
  free(jpg);
}

static void measure_fps() {
  uint32_t n = 0, bytes = 0;
  const uint32_t t0 = millis();
  while (millis() - t0 < 2000) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) break;
    bytes = fb->len;
    esp_camera_fb_return(fb);
    n++;
  }
  const uint32_t dt = millis() - t0;
  Serial.printf("%u frames in %u ms = %.1f fps (%u bytes/frame)\n", n, dt, n * 1000.0f / dt, bytes);
}

static void handle(String line) {
  line.trim();
  if (line.isEmpty()) return;
  sensor_t *s = esp_camera_sensor_get();
  const char cmd = line[0];
  const String arg = line.substring(1);
  if (cmd == 'i') {
    print_info();
    return;
  }
  if (!s) {
    Serial.println("ERR no camera");
    return;
  }
  switch (cmd) {
    case 'c': capture(); break;
    case 'f': measure_fps(); break;
    case 'q': g_quality = constrain(arg.toInt(), 1, 100); Serial.printf("OK quality %d\n", g_quality); break;
    case 's': {
      // The driver sizes its frame buffers at init, so a new size means a new init.
      const int fs = arg.toInt();
      if (fs < 0 || fs > FRAMESIZE_UXGA) {
        Serial.println("ERR frame size (0-13)");
        break;
      }
      const bool mirror = s->status.hmirror, flip = s->status.vflip;
      esp_camera_deinit();
      camera_config_t cfg = make_config(*g_pins, g_xclk_hz, (framesize_t)fs);
      if (esp_camera_init(&cfg) != ESP_OK) {
        Serial.println("ERR camera re-init failed");
        break;
      }
      s = esp_camera_sensor_get();
      // From SVGA up the sensor sends more data per line, and at
      // the default pixel clock (P0 0xFA = 0x10) the S3 loses bytes: lines skew and
      // colours break up. 0x30 slows the clock enough for clean frames: HD at 7 fps,
      // UXGA at about 2 fps. 0x20 is faster but drops the odd run of pixels.
      if (fs >= FRAMESIZE_SVGA) {
        s->set_reg(s, 0xFE, 0xFF, 0x00);
        s->set_reg(s, 0xFA, 0xFF, 0x30);
      }
      s->set_hmirror(s, mirror);
      s->set_vflip(s, flip);
      Serial.printf("OK %ux%u, %d frame buffer(s)\n", resolution[fs].width, resolution[fs].height, (int)cfg.fb_count);
      break;
    }
    case 'h': s->set_hmirror(s, !s->status.hmirror); Serial.printf("OK mirror %d\n", s->status.hmirror); break;
    case 'v': s->set_vflip(s, !s->status.vflip); Serial.printf("OK flip %d\n", s->status.vflip); break;
    case 'r': {
      const int reg = strtol(arg.c_str(), nullptr, 16);
      Serial.printf("OK reg 0x%02X = 0x%02X\n", reg, s->get_reg(s, reg, 0xFF));
      break;
    }
    case 'w': {
      char *end = nullptr;
      const int reg = strtol(arg.c_str(), &end, 16);
      const int val = strtol(end, nullptr, 16);
      Serial.printf(s->set_reg(s, reg, 0xFF, val) == 0 ? "OK\n" : "ERR\n");
      break;
    }
    default: Serial.println("ERR unknown command (i c q s f h v r w)");
  }
}

void setup() {
  Serial.begin(115200);
  const uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 3000) delay(10);
  delay(200);
  g_prev_vprintf = esp_log_set_vprintf(log_hook);
  Serial.println("\nGC2145 bring-up");
  if (!psramFound()) Serial.println("WARNING: no PSRAM (check the PSRAM option: OPI for N16R8)");
  if (!find_camera()) Serial.println("camera: not found on any known pinout");
  print_info();
  Serial.println("READY");
}

void loop() {
  static String line;
  while (Serial.available()) {
    const char ch = (char)Serial.read();
    if (ch == '\n') {
      handle(line);
      line = "";
    } else if (ch != '\r') {
      line += ch;
    }
  }
  delay(1);
}
