# Linux on the M5Stack PaperS3

Linux 6.11 running natively on the M5Stack PaperS3. Linux runs on one core of the ESP32-S3, and
Espressif's firmware (ESP-IDF) runs on the other, handling Wi-Fi, flash and the 4.7" e-paper
panel.

The port builds on [svermigo's Paperboard build](https://github.com/svermigo/Linux-on-esp32-S3),
which is based on [paulneja's Linux-on-esp32-S3](https://github.com/paulneja/Linux-on-esp32-S3);
[Base system](#base-system) lists what comes from them. The e-paper driver is adapted from Wenting
Zhang's [PaperBoy](https://gitlab.com/zephray/paperboy) (MIT), including its fast drive, the
PaperS3's pin map and the power sequence; [E-paper panel](#e-paper-panel) lists what was changed.

This port was vibe-coded: most of the code, debugging and documentation was done by Claude Code,
and I just tested ideas on the board. Expect rough edges, and read the code before relying on it.

## What works

- A portrait terminal across the panel's full width, 77 or 90 columns (`termwidth 77|90`), with an
  on-screen touch keyboard. Keys repeat when held.
- The USB console and the panel are the same shell: what you type on either shows on both.
- Wi-Fi (`wifi`), NTP and HTTPS.
- Booting from the side button on battery, and turning off with `off`.
- `doom`: Doom dithered for the panel, full screen with the PaperS3 held sideways, touch buttons
  along the top. The game data isn't included: put
  the shareware `doom1.wad` at `/home/doom/doom1.wad`.
- `home`: a home screen of touch icons (Doom, Blocks, Browse, Chat, Terminal, and a calendar that
  shows the date). Each app takes over the panel while it runs, and home comes back when it quits.
- `blocks`: a falling-block puzzle, held upright, with touch buttons. The game logic is
  [jserv/tetris](https://github.com/jserv/tetris) (MIT).
- `browse`: a small reader-mode web browser (text, numbered links, DuckDuckGo search), with JPEG,
  PNG and GIF pictures. `chat` is an IRC client for Libera.Chat.
- Large programs get their memory from a pool of 64 KB pages, so they can restart without a reboot
  even when RAM is fragmented (see [Memory](#memory)).
- Text on static pages stays black on white. The panel drive is balanced so the background doesn't
  drift grey.
- Hands-off flashing from a computer, even while a full-screen program is running (see below).

The microSD card (FAT) can be mounted at `/mnt`: `mount -t vfat /dev/mmcblk0p1 /mnt`.

Not yet: the real-time clock (HTTPS needs an NTP sync after each boot).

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
tools/papers3 pull REMOTE LOCAL       # copy a file off the board
```

`tools/bench-image.sh` runs the benchmark set used to compare images (cpubench, bignum, HTTPS
handshakes, Doom frame conversion).

## Using it

Open the USB console with any terminal program (the baud rate doesn't matter on USB). It logs in
as root automatically. Telnet and SSH still need the password, which is `changeme123`: change it
with `passwd`. Then run `wifi` to join a network.

Things to try: `home`, `blocks`, `browse`, `doom`, `termwidth 90`, `off`.

## Memory

The ESP32-S3 has 8 MB of PSRAM, and Linux gets about 6 MB of it. Without an MMU, every block a
program asks for must be one physically contiguous run of memory. After a few programs have come
and gone, there is usually enough memory free, but only in small pieces: a program that needs a
300 KB block fails to start, even with 2 MB free. On a stock NOMMU kernel only a reboot fixes that.
The port handles it in a few layers.

- **A page pool built on the chip's memory-mapping hardware.** The S3 maps PSRAM into the address
  space in 64 KB pages, through a table that ESP-IDF on core 0 looks after. The pool driver
  ([paperboard/linux/esp32-pagepool.c](paperboard/linux/esp32-pagepool.c)) takes free 64 KB pages
  wherever they are, asks core 0 to map them side by side in a window of address space that Linux
  doesn't use (7 MB, 112 slots), and hands the window address back. The program gets contiguous
  memory without a contiguous block existing anywhere. When the program frees it, the slots are
  unmapped and the pages go back.
- **The kernel uses the pool for program memory**
  ([experiments/mmu-poc/fork/pagepool-nommu.patch](experiments/mmu-poc/fork/pagepool-nommu.patch)
  and the `-exec` and `-ibus` patches next to it). Program mappings of 64 KB or more always come
  from the pool. Mappings of 16 to 64 KB try for a contiguous block first, without retrying, and
  fall back to the pool. Program code loaded from a file, such as a game on the microSD card, runs
  from the pool through the chip's instruction-bus alias of the same memory. The thresholds are
  module parameters (`pool_min`, `fallback_min`), so stress tests can change them at run time.
- **960 KB set aside for the pool.** The pool's 64 KB pages normally come from the same allocator
  as every small kernel allocation, and enough small allocations split all of them. So the device
  tree reserves 960 KB (`pagepool-mem@3deb0000`, in
  [patch 07](new-files/board/espressif/esp32s3/patches/linux/07-esp32-pagepool.patch)) that only
  the pool uses. It is used first, and Linux's allocator only after that. Core 0's panel engine
  keeps its pixel planes in a separate 384 KB reserved region at the top, which spares core 0's
  small internal memory.
- **Programs leave room for Linux.** Doom grows its memory zone in pieces and gives back any piece
  that would leave less than 450 KB free (`DOOM_FLOOR_KB`), so the shell, Wi-Fi and the panel
  keep working while it runs.
- **Low memory doesn't strand the shell.** If bash can't start a command and less than 900 KB is
  available, it switches to the much smaller dash and retries
  ([low-memory-shell.sh](new-files/board/espressif/esp32s3/rootfs_overlay/etc/profile.d/low-memory-shell.sh)).
  A refused allocation prints one line to the console, and the kernel's full memory report appears
  at most once a minute
  ([nommu-quiet-oom.patch](experiments/mmu-poc/fork/nommu-quiet-oom.patch)).

`pooltest` and `poolstress` (in [paperboard/linux](paperboard/linux)) check the pool on the board,
including injected failures from core 0, and `poolperf.sh` times it. `fork()` itself is upstream's
work; see [Base system](#base-system).

## Toolchain note

Hardware (zero-overhead) loops are on. The Xtensa FDPIC toolchain had a bug: a loop body over 256
bytes was relaxed into code with an absolute loop-end address that nothing relocates, so the loop
ran once. That broke RSA in mbedTLS and with it HTTPS. The build carries two small fixes: GCC keeps
such loops as ordinary loops, and gas reports an error instead of producing wrong code. See
[experiments/toolchain/fdpic-long-loop](experiments/toolchain/fdpic-long-loop/README.md). The
`gas-loop-expansion` branch has an alternative fix that makes long loops work in gas instead.

## Base system

From paulneja's and svermigo's work, unchanged here:

- Bash as the login shell, with BusyBox as `/bin/sh`, and native `fork()` on NOMMU through
  software memory banks. Also Dash, GNU Make, socat, nano and Lua. (MicroPython was dropped from
  the PaperS3 image to make room for Doom.)
- Users, permissions, `su`/`passwd`, per-user `cron`, and detachable `session` consoles. To save
  memory, cron and the kernel log daemon are off by default: `cron-server on` and `kernel-log on`
  turn them on (the kernel log is still in `dmesg`).
- Optional SSH (`ssh-server on|off`) and web server (`web-server on|off`), both off by default.
  Telnet is on and sends passwords in clear text: see [SECURITY.md](SECURITY.md).

Limits:

- 8 MB of PSRAM, of which Linux gets about 6 MB, and no memory protection between processes
  (`fork()` copies memory, there is no MMU).
- Only Xtensa FDPIC binaries run.
- `/etc` and `/home` are JFFS2 on flash, and heavy writes can get very slow.
- The root filesystem is read-only cramfs, run straight from flash.

More: [architecture](ARCHITECTURE.md), [build pipeline](build/README.md),
[development](DEVELOPMENT.md), [userspace](experiments/mmu-poc/programs/USERSPACE-UPGRADE.md),
[troubleshooting](TROUBLESHOOTING.md), [changelog](CHANGELOG.md). The original README is in
[svermigo's repository](https://github.com/svermigo/Linux-on-esp32-S3) and in this repo's Git
history.

## E-paper panel

The panel is driven from core 0 by the engine in `paperboard/linux/pb_console.c`. Linux writes to
it through `/dev/epd` (`paperboard/linux/esp_epd.c`). Before the engine starts, epdiy draws the
boot messages, using a PaperS3 board file (`paperboard/epdiy/src/board/m5_papers3.c`).

From Wenting Zhang's [PaperBoy](https://gitlab.com/zephray/paperboy) (MIT; the notice is kept in
`pb_console.c`):

- the frame and gate timing, the 8-bit i80 bus setup and the power-on sequence;
- the push codes, and the scheme of pushing a changed pixel for a fixed number of frames (4) instead
  of running a full waveform;
- the placement of the 480x432 window on the panel (pixel mode still uses it; the terminal now uses
  the full 540-pixel width);
- the PaperS3 pin map (the epdiy board file uses the same pins and delays, without PaperBoy code);
- the GT911 touch setup (`main/touch.c`), ported to ESP-IDF's older I2C API.

What was changed:

- **Memory.** PaperBoy keeps a 4-bit counter for each pixel. Here the image and its push state
  are 1-bit planes, three in the terminal (89 KB in core 0's internal RAM for the full-width window)
  and four in pixel mode (118 KB), against about 143 KB for PaperBoy's layout over the same window. The planes are worked
  on 32 pixels at a time, and only rows with pending changes are computed.
- **Power.** Frames run only while something changes, and the panel powers down after 1 s idle.
  PaperBoy scans neutral frames all the time; `ESC ] pbscan=1 BEL` turns that back on.
- **Balanced drive.** A pixel starting a change is first pushed the opposite way for a frame or two,
  as M5Stack's own display driver ([M5GFX](https://github.com/m5stack/M5GFX)) does. With one-way
  pushes only, static text drifted grey within minutes.
- **Tidy pass.** After 0.6 s without changes, every pixel gets 2 frames the opposite way, then 2
  toward its current colour. It doesn't flash, it clears the ghosts that typing leaves, and the
  balanced frames keep the background from greying.
- **Type, then delete.** A pixel whose target flips back mid-push now finishes its push. Before,
  it stopped half-way and left a grey mark.
- **Pixel mode** for full-screen programs (Doom, `gfxdemo`, `pbfilm`): per-pixel push counters, so a
  pixel can turn round at once, 6 frames per change, and an acknowledgement for each frame shown.
  `ESC ] pbgfx=1 BEL` gives PaperBoy's centered 480×432 window; `pbgfx=2` the whole 540×432;
  `pbgfx=3` the full 540×960 screen, keyboard area included (a tap types `q`). Its four 65 KB
  planes live in a 256 KB PSRAM slice the kernel reserves for core 0 (`core0-mem`).
- **DC pin.** The i80 bus wants a DC pin that the panel doesn't have. PaperBoy passes GPIO 49,
  which doesn't exist on the ESP32-S3 (a likely boot-loop cause on older ESP-IDF), so we pass
  GPIO 47, the unused microSD CS pin.

New in this port: the full-width portrait terminal (77 or 90 columns), the on-screen keyboard and
game pad (only the pixels that change are redrawn), and the runtime controls (`ESC ] pb… BEL`,
listed at the top of `pb_console.c`).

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
- jserv and NCKU: [tetris](https://github.com/jserv/tetris) (MIT), the game logic of `blocks`.
- ChaN (TJpgDec), kikuchan ([pngle](https://github.com/kikuchan/pngle)) and lecram
  ([gifdec](https://github.com/lecram/gifdec)): the browser's picture decoders.

Licenses are in [NOTICE](NOTICE), section 7 for the PaperS3 parts.

## License

GPLv3 (see [LICENSE](LICENSE)). The kernel RSA driver (kernel patch
`01-kernel-esp32s3-rsa-crypto.patch`) is GPL-2.0-or-later. Third-party components and their licenses are listed in [NOTICE](NOTICE).
