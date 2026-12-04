"""Talk to the gc2145-esp32s3 sketch over USB serial.

  py camera.py COM12 i                       camera info
  py camera.py COM12 c shot.jpg              grab a JPEG
  py camera.py COM12 "s 13" c uxga.jpg       set UXGA (1600x1200), then grab
  py camera.py COM12 f "r f0" "r f1"         fps, then the chip ID registers

Each argument is one command (see the sketch header); "c" takes the next
argument as the output file name. Needs pyserial (py -m pip install pyserial).
"""
import sys
import time

import serial


def read_line(port, timeout=10.0):
    end = time.time() + timeout
    buf = b""
    while time.time() < end:
        ch = port.read(1)
        if not ch:
            continue
        if ch == b"\n":
            return buf.decode(errors="replace").rstrip("\r")
        buf += ch
    raise TimeoutError(f"no reply (got {buf!r})")


def command(port, cmd):
    port.reset_input_buffer()
    port.write((cmd + "\n").encode())
    lines = [read_line(port)]  # first line may take a while ("f" runs 2 s)
    while True:  # then collect until the board goes quiet
        try:
            lines.append(read_line(port, 0.4))
        except TimeoutError:
            return lines


def grab(port, path):
    port.reset_input_buffer()
    port.write(b"c\n")
    while True:
        line = read_line(port, 15)
        if line.startswith("JPEG "):
            break
        if line.startswith("ERR"):
            raise RuntimeError(line)
    _, n, w, h, enc_ms = line.split()
    n = int(n)
    data = b""
    t0 = time.time()
    while len(data) < n:
        chunk = port.read(n - len(data))
        if not chunk and time.time() - t0 > 15:
            raise TimeoutError(f"got {len(data)} of {n} bytes")
        data += chunk
    with open(path, "wb") as f:
        f.write(data)
    print(f"{path}: {w}x{h}, {n} bytes, encoded in {enc_ms} ms, sent in {time.time() - t0:.2f} s")


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    # Open with DTR and RTS off: on the S3's built-in USB, RTS is the reset line.
    port = serial.Serial()
    port.port, port.baudrate, port.timeout = sys.argv[1], 115200, 0.5
    port.dtr = port.rts = False
    port.open()
    args = sys.argv[2:]
    i = 0
    while i < len(args):
        if args[i] == "c":
            grab(port, args[i + 1])
            i += 2
            continue
        for line in command(port, args[i]):
            print(line)
        i += 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
