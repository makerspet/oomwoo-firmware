#!/usr/bin/env python3
"""Stand in for U13 on the U13 <-> U28 link from a PC serial port.

Wire a USB-UART (e.g. a WCH-LinkE's TX/RX) to U28's USART2: adapter TX ->
PA3, adapter RX -> PA2, GND. The script sends a CONTROL frame every 10 ms
(U13's heartbeat) and prints the STATUS frames U28 sends back.

  py u28_link.py COM13                      # watch STATUS, LEDs on AUTO
  py u28_link.py COM13 --led-power blink_fast --led-home breathe
  py u28_link.py COM13 --listen             # send nothing: U28 reports U13 lost
  py u28_link.py COM13 --seconds 5          # run 5 s, print link statistics

Frame format: include/oomwoo_protocol.h; payloads: mcu/common/mcu_link.h.
"""
import argparse
import struct
import sys
import time

import serial

MAGIC = b"OW"
VERSION = 1
MSG_STATUS = 0xC001
MSG_CONTROL = 0xC002
BAUD = 1_000_000

LEDS = {"auto": 0, "off": 1, "on": 2, "blink_slow": 3, "blink_fast": 4, "breathe": 5}
POWER = ["BOOT", "RUN", "OFF_REQUEST", "OFF"]
CHARGE = ["OFF_DOCK", "CHARGING", "DONE", "FAULT", "NO_BATTERY"]
USB = ["DETACHED", "ATTACHED", "SOURCING", "BLOCKED"]
BUTTONS = [(0x01, "clean"), (0x02, "home"), (0x04, "power"), (0x08, "FACTORY_RESET")]
FLAGS = [(0x01, "bin"), (0x02, "docked"), (0x04, "chg_hi"), (0x08, "U13_LOST")]
CTL_FLAGS = {"cam_run": 0x01, "side_tof_on": 0x02, "chg_i_hi": 0x04, "rails_off": 0x08,
             "sensors_on": 0x10}


def crc16(data):
    """CRC-16/CCITT-FALSE."""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def encode(msg_type, payload, seq, flags=0):
    head = MAGIC + struct.pack("<BBHHH", VERSION, flags, seq & 0xFFFF, msg_type, len(payload))
    body = head + payload
    return body + struct.pack("<H", crc16(body))


class Decoder:
    """Resynchronising stream decoder; yields (msg_type, seq, payload)."""

    def __init__(self):
        self.buf = bytearray()
        self.crc_errors = 0

    def feed(self, data):
        self.buf += data
        while True:
            i = self.buf.find(MAGIC)
            if i < 0:
                del self.buf[:-1]
                return
            del self.buf[:i]
            if len(self.buf) < 12:
                return
            ver, _flags, seq, mtype, plen = struct.unpack_from("<BBHHH", self.buf, 2)
            if ver != VERSION or plen > 512:
                del self.buf[:1]
                continue
            n = 10 + plen + 2
            if len(self.buf) < n:
                return
            frame = bytes(self.buf[:n])
            if struct.unpack_from("<H", frame, n - 2)[0] != crc16(frame[:-2]):
                self.crc_errors += 1
                del self.buf[:1]
                continue
            del self.buf[:n]
            yield mtype, seq, frame[10:-2]


def bits(value, table):
    return ",".join(name for mask, name in table if value & mask) or "-"


def show_status(p):
    (uptime, vbat, dc_in, vbus, ntc, bat_id, ldr, hall_l, hall_r, temp, buttons, flags,
     power, charge, usb, fw) = struct.unpack_from("<IHHHHHHHHhBBBBBB", p)
    name = lambda t, i: t[i] if i < len(t) else str(i)  # noqa: E731
    return (f"up {uptime / 1000:8.2f}s  vbat {vbat:5d}  dc_in {dc_in:5d}  vbus {vbus:5d} mV  "
            f"ntc {ntc:4d} id {bat_id:4d} ldr {ldr:4d} hall {hall_l:4d}/{hall_r:4d}  "
            f"{temp / 10:5.1f}C  btn {bits(buttons, BUTTONS):13s} flags {bits(flags, FLAGS):10s} "
            f"pwr {name(POWER, power)} chg {name(CHARGE, charge)} usb {name(USB, usb)} fw {fw}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("port")
    ap.add_argument("--baud", type=int, default=BAUD)
    ap.add_argument("--listen", action="store_true", help="do not send CONTROL frames")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (0: Ctrl+C)")
    ap.add_argument("--rate", type=float, default=4, help="STATUS lines printed per second")
    for led in ("home", "power", "clean"):
        ap.add_argument(f"--led-{led}", choices=LEDS, default="auto")
    ap.add_argument("--torch", type=int, default=0, help="torch PWM 0-100 (needs sensors_on)")
    ap.add_argument("--usb", choices=["sink", "source"], default="sink")
    ap.add_argument("--flag", action="append", default=[], choices=CTL_FLAGS,
                    help="CONTROL flag to set (repeatable)")
    a = ap.parse_args()

    ctl_flags = 0
    for f in a.flag:
        ctl_flags |= CTL_FLAGS[f]
    port = serial.Serial(a.port, a.baud, timeout=0)
    port.dtr = port.rts = False
    dec = Decoder()
    seq = 0
    frames = 0
    last_seq = None
    seq_gaps = 0
    t0 = time.monotonic()
    next_tx = next_print = t0
    try:
        while not a.seconds or time.monotonic() - t0 < a.seconds:
            now = time.monotonic()
            if not a.listen and now >= next_tx:
                payload = bytes([ctl_flags, a.torch, LEDS[a.led_home], LEDS[a.led_power],
                                 1 if a.usb == "source" else 0, seq & 0xFF, LEDS[a.led_clean]])
                port.write(encode(MSG_CONTROL, payload, seq))
                seq += 1
                next_tx += 0.010
                if next_tx < now:
                    next_tx = now + 0.010
            for mtype, fseq, payload in dec.feed(port.read(4096)):
                if mtype != MSG_STATUS or len(payload) < 30:
                    continue
                frames += 1
                if last_seq is not None and (fseq - last_seq) & 0xFFFF != 1:
                    seq_gaps += 1
                last_seq = fseq
                if now >= next_print:
                    print(show_status(payload), flush=True)
                    next_print = now + 1 / a.rate
            time.sleep(0.001)
    except KeyboardInterrupt:
        pass
    dt = time.monotonic() - t0
    print(f"{frames} STATUS frames in {dt:.1f} s ({frames / dt:.0f}/s), "
          f"{dec.crc_errors} CRC errors, {seq_gaps} sequence gaps, {seq} CONTROL frames sent",
          file=sys.stderr)
    return 0 if frames else 1


if __name__ == "__main__":
    sys.exit(main())
