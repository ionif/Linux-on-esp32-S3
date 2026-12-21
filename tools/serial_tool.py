#!/usr/bin/env python3
"""Serial helpers for the PaperS3 USB console (macOS /dev/cu.usbmodem*).

  serial_tool.py log SECONDS [FILE]     capture console output, reconnecting across USB re-enumeration
  serial_tool.py wait-boot [SECONDS]    wait until init has started cron (end of rcS), then return
  serial_tool.py run CMD [CMD ...]      send each command, print what comes back until a prompt or ~timeout
  serial_tool.py send CMD               type one command and return at once (e.g. download-mode)
  serial_tool.py probe                 print linux / rom / none: what is answering on USB
  serial_tool.py push LOCAL REMOTE      copy a file over the console (base64 -d on the device, SHA-1 checked)
  serial_tool.py pull REMOTE LOCAL      copy a file off the device (dd | base64 in pieces, SHA-1 checked)

Never run bash loops with $(...) on the device: every substitution forks a ~1.3 MB bash (NOMMU).
"""
import glob
import sys
import time

import serial


def port():
    ports = sorted(glob.glob('/dev/cu.usbmodem*'))
    return ports[0] if ports else None


def open_port(deadline):
    while time.time() < deadline:
        p = port()
        if p:
            try:
                return serial.Serial(p, 115200, timeout=0.2)
            except Exception:
                pass
        time.sleep(0.2)
    return None


def log(seconds, path=None):
    end = time.time() + seconds
    out = open(path, 'ab') if path else None
    s = None
    while time.time() < end:
        if s is None:
            s = open_port(end)
            if s is None:
                break
            note = f'\n[serial: opened {s.port} at {time.strftime("%T")}]\n'.encode()
            sys.stdout.buffer.write(note)
            if out:
                out.write(note)
        try:
            data = s.read(4096)
        except Exception as e:
            note = f'\n[serial: lost at {time.strftime("%T")}: {e}]\n'.encode()
            sys.stdout.buffer.write(note)
            if out:
                out.write(note)
            s = None
            continue
        if data:
            sys.stdout.buffer.write(data)
            sys.stdout.flush()
            if out:
                out.write(data)
                out.flush()


def wait_boot(seconds=120):
    """Return once Linux is up. The boot log is often lost (the USB console drops output while the
    host is not reading, and the port goes away during the reset), so after 20 s also ask: a Return
    every 5 s, and a shell prompt in reply means it booted. A Return is harmless to init and to the ROM.
    From 40 s the Return comes after a Ctrl-C, which leaves the home screen the board boots into."""
    start = time.time()
    end = start + seconds
    buf = b''
    s = None
    next_poke = start + 20
    while time.time() < end:
        if s is None:
            s = open_port(end)
            if s is None:
                break
        try:
            buf += s.read(4096)
            if time.time() >= next_poke:
                next_poke = time.time() + 5
                buf = buf[-64:]
                # From 40 s (boot is done by then) a Ctrl-C first: the panel's shell starts on the home
                # screen, which answers nothing; Ctrl-C leaves it for the prompt.
                s.write(b'\x03\r' if time.time() >= start + 40 else b'\r')
        except Exception:
            s = None
            continue
        if b'Starting cron' in buf or b'# ' in buf[-64:]:
            time.sleep(3)
            print('booted')
            return 0
    print('timeout waiting for boot', file=sys.stderr)
    return 1


def probe():
    """Print 'linux' if the console answers a Return (Linux shell), 'rom' if it stays silent
    (ROM download mode), 'none' if there is no port. Sends nothing esptool-like into a shell."""
    s = open_port(time.time() + 3)
    if s is None:
        print('none')
        return 1
    s.read(65536)
    s.write(b'\r')
    end = time.time() + 1.5
    got = b''
    while time.time() < end and not got:
        got = s.read(256)
    print('linux' if got else 'rom')
    return 0


def send(line):
    """Type one command line into the console without waiting for it (e.g. one that restarts)."""
    s = open_port(time.time() + 10)
    if s is None:
        print('no PaperS3 serial port', file=sys.stderr)
        return 1
    s.write(b'\r')
    time.sleep(0.3)
    s.write((line + '\r').encode())
    s.flush()
    time.sleep(0.5)
    return 0


DOWNLOAD_SEQUENCE = b'\x1b]papers3-download\x07'


def download():
    """Send the download-mode sequence. Linux's USB console driver matches it before the tty layer
    (kernel patch 08), so it works whatever program owns the console. The ROM ignores it."""
    s = open_port(time.time() + 10)
    if s is None:
        print('no PaperS3 serial port', file=sys.stderr)
        return 1
    s.write(DOWNLOAD_SEQUENCE)
    s.flush()
    time.sleep(0.3)
    return 0


def run(cmds, per_cmd=20.0):
    s = open_port(time.time() + 10)
    if s is None:
        print('no PaperS3 serial port', file=sys.stderr)
        return 1
    s.write(b'\r')
    time.sleep(0.5)
    s.read(65536)
    marker = '__PAPERS3_DONE__'
    for c in cmds:
        if not c.strip():
            continue
        if c == '^C':   # a bare Ctrl-C: leaves the home screen (or any program) for the shell
            s.write(b'\x03')
            time.sleep(2.0)
            s.write(b'\r')
            time.sleep(0.5)
            s.read(65536)
            continue
        s.write((c + f'; echo {marker}\r').encode())
        buf = b''
        end = time.time() + per_cmd
        while time.time() < end:
            buf += s.read(4096)
            # The echoed command line contains the marker once; the output contains it a second time.
            if buf.count(marker.encode()) >= 2:
                break
        text = buf.decode(errors='replace').replace('\x1b[?2004h', '').replace('\x1b[?2004l', '')
        lines = [l for l in text.splitlines() if marker not in l]
        print('\n'.join(lines).strip('\r\n'))
    return 0


def push(local, remote, piece=32768, rate=40000):
    """Copy in pieces: each is one `base64 -d >> part` ended by Ctrl-D, and the next piece waits for
    the device's done marker. Sending the whole file at once outran base64 + JFFS2 writes and wedged
    the USB console. `rate` paces bytes/s within a piece."""
    import base64, hashlib
    data = open(local, 'rb').read()
    want = hashlib.sha1(data).hexdigest()
    s = open_port(time.time() + 10)
    if s is None:
        print('no PaperS3 serial port', file=sys.stderr)
        return 1
    part = remote + '.part'
    marker = b'__PUSH_OK__'

    def cmd(line, timeout=30.0):
        s.write(line.encode() + b'\r')
        buf = b''
        end = time.time() + timeout
        while time.time() < end:
            buf += s.read(4096)
            if marker in buf:
                return buf
        raise RuntimeError(f'no reply to {line!r}: {buf[-300:]!r}')

    s.write(b'\r'); time.sleep(0.5); s.read(65536)
    cmd(f"stty -echo; rm -f '{part}'; echo {marker.decode()}")
    t0 = time.time()
    try:
        for i in range(0, len(data), piece):
            enc = base64.encodebytes(data[i:i + piece])
            s.write(f"base64 -d >> '{part}'; echo {marker.decode()}\r".encode())
            time.sleep(0.3)
            for j in range(0, len(enc), 1024):
                s.write(enc[j:j + 1024]); s.flush()
                time.sleep(1024 / rate)
            s.write(b'\x04')
            buf = b''
            end = time.time() + 30
            while marker not in buf:
                if time.time() > end:
                    raise RuntimeError(f'piece at {i}: no reply: {buf[-300:]!r}')
                buf += s.read(4096)
            done = i + piece if i + piece < len(data) else len(data)
            print(f'\r{done * 100 // len(data)}%  {done / (time.time() - t0) / 1024:.0f} KB/s', end='', flush=True)
        print()
        out = cmd(f"sha1sum '{part}'; echo {marker.decode()}", 120)
        if want.encode() not in out:
            print(f'SHA-1 mismatch: want {want}: {out[-300:]!r}', file=sys.stderr)
            return 1
        cmd(f"mv '{part}' '{remote}'; sync; echo {marker.decode()}", 120)
    finally:
        s.write(b'stty echo\r'); time.sleep(0.3)
    print(f'ok: {remote} ({len(data)} bytes, sha1 {want}) in {time.time() - t0:.0f} s')
    return 0


def pull(remote, local, piece=32768):
    """Copy a file off the device: each piece is `dd ... | base64` ended by a marker."""
    import base64, hashlib, re
    s = open_port(time.time() + 10)
    if s is None:
        print('no PaperS3 serial port', file=sys.stderr)
        return 1
    marker = b'__PULL_OK__'

    def cmd(line, timeout=60.0):
        s.write(line.encode() + b'\r')
        buf = b''
        end = time.time() + timeout
        while time.time() < end:
            buf += s.read(65536)
            if marker + b'\r\n' in buf or marker + b'\n' in buf:
                return buf[:buf.rindex(marker)]
        raise RuntimeError(f'no reply to {line!r}: {buf[-300:]!r}')

    s.write(b'\r'); time.sleep(0.5); s.read(65536)
    cmd(f"stty -echo; echo {marker.decode()}")
    t0 = time.time()
    try:
        info = cmd(f"wc -c < '{remote}'; sha1sum '{remote}'; echo {marker.decode()}").decode(errors='replace')
        size = int(re.search(r'^\s*(\d+)\s*$', info, re.M).group(1))
        want = re.search(r'\b([0-9a-f]{40})\b', info).group(1)
        data = bytearray()
        for i in range((size + piece - 1) // piece):
            # Take only what lies between the begin marker and the end marker: the prompt of the
            # previous command (with its escape codes) may still arrive in this buffer.
            out = cmd(f"echo __PULL_BEGIN__; dd if='{remote}' bs={piece} skip={i} count=1 2>/dev/null | base64; echo {marker.decode()}")
            out = out[out.rindex(b'__PULL_BEGIN__') + len(b'__PULL_BEGIN__'):]
            data += base64.b64decode(re.sub(rb'[^A-Za-z0-9+/=]', b'', out))
            print(f'\r{len(data)}/{size}', end='', file=sys.stderr, flush=True)
        print(file=sys.stderr)
    finally:
        s.write(b'stty echo\r'); time.sleep(0.3)
    got = hashlib.sha1(data).hexdigest()
    if len(data) != size or got != want:
        print(f'mismatch: {len(data)} bytes sha1 {got}, want {size} sha1 {want}', file=sys.stderr)
        return 1
    open(local, 'wb').write(data)
    print(f'ok: {local} ({size} bytes, sha1 {got}) in {time.time() - t0:.0f} s')
    return 0


if __name__ == '__main__':
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    if a[0] == 'log':
        log(float(a[1]) if len(a) > 1 else 60, a[2] if len(a) > 2 else None)
    elif a[0] == 'wait-boot':
        sys.exit(wait_boot(float(a[1]) if len(a) > 1 else 120))
    elif a[0] == 'probe':
        sys.exit(probe())
    elif a[0] == 'download':
        sys.exit(download())
    elif a[0] == 'send' and len(a) == 2:
        sys.exit(send(a[1]))
    elif a[0] == 'run':
        sys.exit(run(a[1:]))
    elif a[0] == 'push' and len(a) == 3:
        sys.exit(push(a[1], a[2]))
    elif a[0] == 'pull' and len(a) == 3:
        sys.exit(pull(a[1], a[2]))
    else:
        sys.exit(__doc__)
