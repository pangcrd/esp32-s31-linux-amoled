# ESP32-S31 Linux

English | [简体中文](README.zh-CN.md) | [Tiếng Việt](README-VI.md)

Linux 7.3.4 and OpenSBI 1.9 on the Espressif ESP32-S31, a microcontroller
with two RV32 harts at 320 MHz and 512 KiB of SRAM. Linux runs on hart 1
in the 16 MiB octal PSRAM. Hart 0 runs the ESP-Hosted radio firmware for
Wi-Fi, Bluetooth and Thread. A stock kernel with a small patch set boots a
Buildroot userspace: a shell, `wpa_supplicant`, BlueZ, SSH, USB and more.

```text
ESP ROM -> ESP-IDF 2nd stage -> loader (hart 0) -> OpenSBI (hart 1) -> Linux (hart 1)
```

![fastfetch on the ESP32-S31-Korvo-1](docs/fastfetch.svg)

This fork adds a **CO5300 QSPI AMOLED console (410x502)** and **microSD
boot** to the Function-CoreBoard-1 build, plus SSH key auto-import (see
[Quick start](#quick-start)). Everything else works as in
[upstream](https://github.com/annoyedmilk/esp32-s31-linux#readme) — the
advanced userspace features (Wi-Fi AP, Bluetooth, Thread, MQTT, GPIO,
I2C, WireGuard, firewall) are documented there, not repeated here.

![ESP32-S31 Function-CoreBoard-1 with the CO5300 AMOLED shield — the MOD hardware](docs/esp32-s31-coreboard1-mod.jpg)

[docs/internals.md](docs/internals.md) tells how the port works.
[CHANGELOG.md](CHANGELOG.md) lists the changes of each release.

## Quick start

This is the fork's CoreBoard-1 AMOLED build. You need **2 files** — the
board will not boot without both:

- `flash.bin` — the bootloader + kernel. Flash it with ESP Forge.
- `sdcard.img` (659 MB) — the root disk. Write it to a microSD card or a
  USB stick with balenaEtcher.

### 1. Flash `flash.bin` with ESP Forge

Open [ESP Forge](https://tools.pangcrd.com/flasher) in Chrome or Edge, pick
the firmware below, and flash. No install needed.

![Choose the Linux 7.3 ESP32-S31 Core Function Board firmware in ESP Forge](docs/esp-forge-choose-firmware.png)

### 2. Write `sdcard.img` to the boot media

With [balenaEtcher](https://etcher.balena.io/), write `sdcard.img` to
**either** the shield microSD card **or** a USB stick — never both at
once (both copies share the same root PARTUUID, `45533331-02`, and the
kernel cannot tell them apart). All data on the media is lost.

While the card or stick is still in your PC, add these two files to the
`ESP32S31` FAT drive (the drive that appears in File Explorer). Both are
optional — the board boots without them — but without them there is no
Wi-Fi or SSH, only the serial console.

**Wi-Fi** — in Notepad, save this as `wpa_supplicant.conf` at the top of
the drive (file type **All files**, UTF-8, no BOM). Replace the SSID and
password, keep the quotes:

```text
ctrl_interface=/var/run/wpa_supplicant
update_config=1
network={
    ssid="YOUR_SSID"
    psk="YOUR_PASSWORD"
}
```

**SSH** — in PowerShell or Command Prompt, run `ssh-keygen -t ed25519`
and press Enter for the defaults. Copy `id_ed25519.pub` from
`%USERPROFILE%\.ssh` to the top of the FAT drive. Keep the private key
(`id_ed25519`, no extension) on your PC — never copy it to the board.
An existing `.pub` file works too; several `*.pub` files or one file
named `authorized_keys` are accepted, CRLF included.

### 3. Boot and log in

Insert the media in the board (USB stick in the USB-A port, microSD in
the shield slot) and reset. The panel shows a banner and the
`esp32s31#` prompt; the console logs in as root without a password.
For a serial shell, open the UART port at 115200 baud.

Find the board's IP in your router's DHCP leases, or try
`ssh root@esp32s31.local`, then `ssh root@<board-ip>`. On first
contact, verify the displayed **ECDSA host fingerprint** before typing
`yes` — check it on the board with
`dropbearkey -y -f /etc/dropbear/dropbear_ecdsa_host_key`.
Rewriting the image generates a fresh host key; if SSH reports a changed
key, verify the new fingerprint on the board, run
`ssh-keygen -R <board-ip>`, reconnect, and accept only the matching
fingerprint.

**SSH still blocked?** With the `.pub` file in place, check on the
board (serial console):

```sh
ls -la /etc/dropbear/           # host keys must exist
cat /root/.ssh/authorized_keys  # your public key must be listed
```

- `authorized_keys` empty: the key was not imported — check the `.pub`
  is at the top of the FAT drive and reboot.
- `REMOTE HOST IDENTIFICATION HAS CHANGED`: the host key changed after
  an image rewrite. On Windows, drop the old entry and reconnect:

```bat
ssh-keygen -f %USERPROFILE%\.ssh\known_hosts -R <board-ip>
ssh root@<board-ip>
```

Verify the new fingerprint on the board before typing `yes`.

**Check the network.** On the board (serial or SSH):

```sh
iw dev wlan0 link        # Wi-Fi link: SSID and signal
ip addr show wlan0       # Wi-Fi IP address
ip addr show eth0        # Ethernet IP address (CoreBoard-1)
wpa_cli status           # wpa_supplicant state
```

No IP on `wlan0` means the board is not on the network — check
`wpa_supplicant.conf` on the FAT and reboot.

**Use trusted boot media.** Anyone with physical access can add their
own public key to the FAT and obtain a root login. That same access
already lets them modify the ext4 rootfs directly. Use this image only
where you control the SD card or USB stick.

## Features

| Feature | `esp32s31` | `coreboard1` | `korvo1` |
| --- | --- | --- | --- |
| Root | squashfs in the flash, with a writable UBIFS overlay | ext4 on the USB stick or microSD card | ext4 on the microSD card |
| AMOLED console (CO5300 QSPI, 410x502, DMA) | no | **yes (this fork)** | no |
| Boot from microSD | no | **yes (this fork, shield slot)** | the root card |
| SSH key auto-import from the boot FAT | no | **yes (this fork)** | no |
| Persistence | All files: the overlay is in the flash | All files on the stick/card | All files on the card |
| Swap | zram (6 MiB) | zram, then 64 MiB on p3 | zram, then 64 MiB on p3 |
| RAM for Linux (MemTotal) | about 11.6 MiB | about 11.1 MiB | 10.4 MiB |
| UART console (`ttyS0`) | yes | yes | yes |
| LCD console, USB keyboard, tmux desktop, touch (GT1151) | no | no | yes |
| Wi-Fi station (`wlan0`): WPA2 and WPA3 Personal | yes | yes | yes |
| Wi-Fi access point: WPA2 Personal, DHCP for the clients | `wpa_supplicant`, `udhcpd` | `wpa_supplicant`, `hostapd`, `udhcpd` | `wpa_supplicant`, `hostapd`, `udhcpd` |
| Firewall and NAT (`nft`, rules load at boot) | yes | yes | yes |
| WireGuard VPN (`wg`, client or server) | yes | yes, also `wg-quick` | yes (a module), also `wg-quick` |
| Bluetooth (`hci0`): BlueZ, `bluetoothctl` | yes | yes | yes |
| Thread (IEEE 802.15.4): OpenThread border router for Matter | no | yes | yes |
| Ethernet (`eth0`) | no | Gigabit | a USB adapter |
| USB host (DWC2) | no | the root stick/card; a second stick by hand | keyboards, mice, storage, Ethernet adapters |
| Name on the LAN (`esp32s31.local`, mDNS) | yes | yes | yes |
| Reboot after a kernel panic or a hang (soft watchdog) | yes | yes | yes |
| Crash log of the last boot (pstore) | yes | yes | yes |
| RGB LED (`/sys/class/leds/rgb:status`) | no | GPIO60 | GPIO37 |
| GPIO, hardware RNG, HTTPS with `curl`, SSH (Dropbear, key only) | yes | yes | yes |
| I2C for user space (`/dev/i2c-N`, `i2cdetect`, `i2cget`, `i2cset`) | no | `i2c-0` on ESP_I2C (GPIO50/51) | `i2c-0`: the touch controller and the codec |

Notes:

- The Korvo-1 and the Function-CoreBoard-1 do not boot without their root
  disk. The kernel waits for it.
- Write the flash image and the disk image from the same release: the
  kernel loads its modules from the disk.
- `poweroff` puts the chip into deep sleep. Only the reset button starts
  it again.
- Linux is uniprocessor. The FPU is not used (F without D), so userspace
  is soft-float.
- There is no audio or camera driver.

## Tested hardware

Tested on the Function-CoreBoard-1 with the CO5300 AMOLED shield
(`coreboard1` build), chip revision v0.0. `python -m esptool --chip
esp32s31 -p PORT chip-id` shows the revision of your board.

| What | Result |
| --- | --- |
| Boot from microSD (shield slot, SDIO 4-bit 40 MHz) | pass — read 13.2 MB/s, write 4.7 MB/s (`dd` 100 MB) |
| Boot from USB stick, dual-boot (one medium at a time) | pass |
| AMOLED console 410x502, DMA | pass — ~42 ms/frame, no errors |
| Banner + auto-login (`esp32s31#` prompt) | pass |
| Wi-Fi station WPA2, DHCP auto after reboot | pass |
| SSH key-only, auto-import of `.pub` from the FAT (USB and SD) | pass |
| Host-key change after image rewrite, fingerprint check | pass |
| USB keyboard, touch (CST9217), LVGL app | not tested yet |

The `esp32s31` and `korvo1` builds are tested on the Korvo-1 as in
[upstream](https://github.com/annoyedmilk/esp32-s31-linux#tested-hardware).

## SD card pinout (plain ESP32-S31)

The shield slot is already wired to these pins. On a plain ESP32-S31
module, wire a microSD breakout the same way (SDMMC slot 0, 4-bit,
40 MHz):

<table>
<tr>
<td rowspan="10" valign="middle"><img src="docs/microsd-sdio-breakout-rbg.png" width="320" alt="microSD breakout, SDIO pins"></td>
<th>Breakout</th>
<th>ESP32-S31</th>
</tr>
<tr><td>3V</td><td>3V3</td></tr>
<tr><td>GND</td><td>GND</td></tr>
<tr><td>CLK</td><td>GPIO24</td></tr>
<tr><td>CMD</td><td>GPIO25</td></tr>
<tr><td>D0</td><td>GPIO20</td></tr>
<tr><td>D1</td><td>GPIO21</td></tr>
<tr><td>D2</td><td>GPIO22</td></tr>
<tr><td>D3</td><td>GPIO23</td></tr>
<tr><td>DET</td><td>— (not used; the kernel polls for the card)</td></tr>
</table>

The breakout's SPI pins (SO, SI, CS) are for Arduino/ESP-IDF, not for
this Linux image. The stock `esp32s31` build boots from flash without
SDMMC — to boot a plain module from SD, enable SDMMC slot 0 in the DTS
as in `esp32s31_coreboard1_amoled.dts` and rebuild.

## Build from source

On Linux (or WSL2), with ESP-IDF at `~/esp/esp-idf` at the commit in
`bootloader/esp-idf.version`, patched with `scripts/patch-esp-idf.sh`:

```sh
git submodule update --init --recursive
export ESP32S31_VERSION="$(make -s version)"
BR_OUT="$PWD/build/br-output-coreboard1-amoled"
sh scripts/enable-amoled.sh "$BR_OUT"
make -C external/buildroot O="$BR_OUT" BR2_EXTERNAL="$PWD/br2-external"
sh scripts/copy-images.sh "$BR_OUT/images" build/coreboard1 bootloader/partitions-coreboard1.csv
make -s flash-args BOARD=coreboard1 > build/coreboard1/flash-args.txt
source ~/esp/esp-idf/export.sh
python -m esptool --chip esp32s31 merge-bin -o build/coreboard1/flash.bin @build/coreboard1/flash-args.txt
```

`flash.bin` goes to `build/coreboard1/flash.bin`, the disk image to
`build/coreboard1/buildroot/sdcard.img`. A full build takes about 45
minutes. `make help` shows all targets. For macOS (Buildroot runs in a
container) and the other boards, see the
[upstream build instructions](https://github.com/annoyedmilk/esp32-s31-linux#build-from-source).

## Compile your own program

A normal user-space program — a plain `main.c` with `printf`, files,
sockets, `/dev/i2c-0` and so on — does not need a Linux rebuild or a
kernel driver. Cross-compile it on your PC, copy the binary to the
board, and run it like any Linux program.

The compiler comes from building the image from source once (above).
Buildroot leaves it in the build output:

```sh
build/br-output-coreboard1-amoled/host/bin/riscv32-buildroot-linux-musl-gcc -O2 -o hello main.c
scp hello root@<board-ip>:/root/
ssh root@<board-ip> 'chmod +x /root/hello && /root/hello'
```

Use this compiler, not a generic `riscv64-linux-gnu-gcc`: the board is
rv32 with musl libc and a soft-float userspace, so a 64-bit glibc
binary will not run. If you only flashed a ready-made image, you do
not have the compiler yet — build from source once to get it.

Editing the program is then just recompile and `scp` over the old
binary. The file lives in `/root` on the boot media, so it survives
reboots; it is lost only when the disk image is rewritten.

## Updates

From v1.0.0, the releases of one major version keep these interfaces:
the output of the `pinctrl` command, the banner line
`=== ESP32-S31 Linux / Buildroot ===`, the names in `/etc/default/*`,
and the partition table of the module alone. To update, flash `flash.bin`
of the new release and write its disk image (this erases the files on
the disk, so copy them first).

## License

`LICENSE` (MIT) applies to the build system, scripts and rootfs files.
Other files have SPDX headers: `bootloader/` and the OpenSBI platform
are BSD-2-Clause, `bootloader/components/esp_hosted/` is Apache-2.0,
`linux/` and `br2-external/package/esp-hosted-linux/` are GPL-2.0.
The images of a release contain the programs of many other projects:
their licence texts are in `esp32s31-linux-VERSION-licenses.tar.xz` and
their sources in `esp32s31-linux-VERSION-sources.tar` of the same release.
