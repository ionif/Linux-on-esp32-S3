# Linux on the M5Stack PaperS3

Linux 6.11 running natively on the M5Stack PaperS3. Linux runs on one core of the ESP32-S3, and
Espressif's firmware (ESP-IDF) runs on the other, handling Wi-Fi, flash and the 4.7" e-paper
panel.

The port builds on [svermigo's Paperboard build](https://github.com/svermigo/Linux-on-esp32-S3),
which is based on [paulneja's Linux-on-esp32-S3](https://github.com/paulneja/Linux-on-esp32-S3);
[Base system](#base-system) lists what comes from them. The e-paper driver is adapted from Wenting
Zhang's [PaperBoy](https://gitlab.com/zephray/paperboy) (MIT), including its fast drive, the
PaperS3's pin map and the power sequence.

## What works

- A portrait terminal on the panel, 68 or 80 columns (`termwidth 68|80`), with an on-screen touch
  keyboard. Keys repeat when held.
- The USB console and the panel are the same shell: what you type on either shows on both.
- Wi-Fi (`wifi`), NTP and HTTPS.
- Booting from the side button on battery, and turning off with `off`.
- `doom`: Doom dithered for the panel, with a touch game pad. The game data isn't included: put
  the shareware `doom1.wad` at `/home/doom/doom1.wad`.
- `browse`: a small reader-mode web browser (text, numbered links, DuckDuckGo search).
- Large programs get their memory from a pool of 64 KB pages, so they can restart without a reboot
  even when RAM is fragmented.
- Text on static pages stays black on white. The panel drive is balanced so the background doesn't
  drift grey.
- Hands-off flashing from a computer, even while a full-screen program is running (see below).

Not yet: the real-time clock (HTTPS needs an NTP sync after each boot) and the microSD slot.

## Hardware

M5Stack PaperS3: ESP32-S3R8 with 16 MB flash and 8 MB PSRAM, a 960x540 ED047TC1 e-paper panel with
GT911 touch, a battery and a USB-C port. No other hardware is needed.

The side button: **click** to power on and boot, **long-press** to enter USB download mode (for
flashing).

## Build

On a Linux host with Docker, as a regular user:

```sh
JOBS=8 bash build/reproduce.sh
```

On macOS with Docker Desktop, use `build/build-in-volume.sh` instead. It runs the same build inside
a Docker volume (macOS's case-insensitive file system breaks the toolchain build), and with
`--fast` or `--kernel` it rebuilds only what changed. Either way this builds the toolchain,
kernel, ESP-IDF firmware and userland from source, and the first build takes a lot of time and
disk space (see [the build pipeline](build/README.md)). Results go to `build-output/`.

## Flash

The PaperS3's console is the ESP32-S3's own USB port (on a Mac it shows up as
`/dev/cu.usbmodem*`; on Linux as `/dev/ttyACM*`). For the first flash, long-press the side button
to enter download mode, then:

```sh
./flash.sh -p /dev/cu.usbmodemXXXX
```

This flashes the newest build in `build-output/` (or pass `--images DIR`). **It writes the whole
chip, including `/etc` and `/home`.** Click the side button to boot afterwards if it doesn't
restart by itself.

Once Linux is running, the board can be put into download mode without touching it: run
`download-mode` on the board, or send the byte sequence `ESC ] papers3-download BEL` to the USB
console. The USB console driver acts on that sequence whatever program is running, so flashing
works even with Doom or the browser open.

## Development tools

`tools/papers3` wraps the edit-build-flash loop (macOS; needs Docker, esptool and Python 3):

```sh
tools/papers3 build --fast            # or --kernel, or no option for a clean build
tools/papers3 flash                   # hands-off; writes only partitions that changed, keeps /etc and /home
tools/papers3 run 'uname -a' 'free'   # run commands on the board's shell and print the output
tools/papers3 push LOCAL /tmp/FILE    # copy a file to the board over USB
```

`tools/bench-image.sh` runs the benchmark set used to compare images (cpubench, bignum, HTTPS
handshakes, Doom frame conversion).

## Using it

Open the USB console with any terminal program (the baud rate doesn't matter on USB). It logs in
as root automatically. Telnet and SSH still need the password, which is `changeme123`: change it
with `passwd`. Then run `wifi` to join a network.

Things to try: `browse`, `doom`, `termwidth 80`, `off`.

## Toolchain note

Hardware (zero-overhead) loops are on. The Xtensa FDPIC toolchain had a bug: a loop body over 256
bytes was relaxed into code with an absolute loop-end address that nothing relocates, so the loop
ran once. That broke RSA in mbedTLS and with it HTTPS. The build carries two small fixes: GCC keeps
such loops as ordinary loops, and gas reports an error instead of producing wrong code. See
[experiments/toolchain/fdpic-long-loop](experiments/toolchain/fdpic-long-loop/README.md). The
`gas-loop-expansion` branch has an alternative fix that makes long loops work in gas instead.

## Credits

- Max Filippov (jcmvbkbc): the Xtensa Linux port and ESP32 build
  ([linux-xtensa](https://github.com/jcmvbkbc/linux-xtensa),
  [esp32-linux-build](https://github.com/jcmvbkbc/esp32-linux-build)).
- paulneja: the split between Linux and ESP-IDF, and NOMMU `fork()`
  ([Linux-on-esp32-S3](https://github.com/paulneja/Linux-on-esp32-S3)).
- svermigo: the e-paper terminal this port is based on
  ([Linux-on-esp32-S3](https://github.com/svermigo/Linux-on-esp32-S3)).
- Wenting Zhang: the panel drive, pin map and power sequence, from
  [PaperBoy](https://gitlab.com/zephray/paperboy) (MIT).
- Valentin Roland and contributors: [epdiy](https://github.com/vroland/epdiy).
- M5Stack: the PaperS3 documentation and [M5GFX](https://github.com/m5stack/M5GFX).
- id Software ([DOOM](https://github.com/id-Software/DOOM)) and ozkl and contributors
  ([doomgeneric](https://github.com/ozkl/doomgeneric)).

Licenses are in [NOTICE](NOTICE), section 7 for the PaperS3 parts.

## Base system

From paulneja's and svermigo's work, unchanged here:

- Bash as the login shell, with BusyBox as `/bin/sh`, and native `fork()` on NOMMU through
  software memory banks. Also Dash, GNU Make, socat, nano and Lua. (MicroPython was dropped from
  the PaperS3 image to make room for Doom.)
- Users, permissions, `su`/`passwd`, per-user `cron`, and detachable `session` consoles.
- Optional SSH (`ssh-server on|off`) and web server (`web-server on|off`), both off by default.
  Telnet is on and sends passwords in clear text: see [SECURITY.md](SECURITY.md).

Limits:

- 8 MB of RAM, and no memory protection between processes (`fork()` copies memory, there is no MMU).
- Only Xtensa FDPIC binaries run.
- `/etc` and `/home` are JFFS2 on flash, and heavy writes can get very slow.
- The root filesystem is read-only cramfs, run straight from flash.

More: [architecture](ARCHITECTURE.md), [build pipeline](build/README.md),
[development](DEVELOPMENT.md), [userspace](experiments/mmu-poc/programs/USERSPACE-UPGRADE.md),
[troubleshooting](TROUBLESHOOTING.md), [changelog](CHANGELOG.md). The original README is in
[svermigo's repository](https://github.com/svermigo/Linux-on-esp32-S3) and in this repo's Git
history.

## License

GPLv3 (see [LICENSE](LICENSE)). The kernel RSA driver (kernel patch
`01-kernel-esp32s3-rsa-crypto.patch`) is GPL-2.0-or-later. Third-party components and their licenses are listed in [NOTICE](NOTICE).
