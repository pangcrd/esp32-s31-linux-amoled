# ESP32-S31 Linux

[English](README.md) | [简体中文](README.zh-CN.md) | Tiếng Việt

Linux 7.3.4 và OpenSBI 1.9 trên vi điều khiển Espressif ESP32-S31, hai
nhân RV32 320 MHz, 512 KiB SRAM. Linux chạy trên nhân 1 trong 16 MiB
octal PSRAM. Nhân 0 chạy firmware radio ESP-Hosted cho Wi-Fi, Bluetooth
và Thread. Kernel gần như nguyên gốc, chỉ thêm vài patch nhỏ, boot vào
userspace Buildroot: shell, `wpa_supplicant`, BlueZ, SSH, USB và hơn nữa.

```text
ESP ROM -> ESP-IDF 2nd stage -> loader (nhân 0) -> OpenSBI (nhân 1) -> Linux (nhân 1)
```

![fastfetch trên ESP32-S31-Korvo-1](docs/fastfetch.svg)

Fork này thêm **console AMOLED CO5300 QSPI (410x502)** và **boot từ
microSD** cho bản Function-CoreBoard-1, cùng tính năng tự nhập SSH key
(xem [Quick start](#quick-start)). Mọi thứ khác giống
[upstream](https://github.com/annoyedmilk/esp32-s31-linux#readme) — các
tính năng userspace nâng cao (Wi-Fi AP, Bluetooth, Thread, MQTT, GPIO,
I2C, WireGuard, firewall) xem ở đó, không lặp lại ở đây.

![ESP32-S31 Function-CoreBoard-1 với shield AMOLED CO5300 — phần cứng bản MOD](docs/esp32-s31-coreboard1-mod.jpg)

[docs/internals.md](docs/internals.md) giải thích port này hoạt động ra
sao. [CHANGELOG.md](CHANGELOG.md) liệt kê thay đổi từng release.

## Quick start

Đây là bản AMOLED cho CoreBoard-1 của fork. Cần **2 file** — thiếu một
trong hai thì board không boot:

- `flash.bin` — bootloader + kernel. Nạp bằng ESP Forge.
- `sdcard.img` (659 MB) — ổ đĩa root. Ghi ra thẻ microSD hoặc USB stick
  bằng balenaEtcher.

### 1. Nạp `flash.bin` bằng ESP Forge

Mở [ESP Forge](https://tools.pangcrd.com/flasher) bằng Chrome hoặc Edge,
chọn firmware dưới đây rồi nạp. Không cần cài đặt gì.

![Chọn firmware Linux 7.3 ESP32-S31 Core Function Board trong ESP Forge](docs/esp-forge-choose-firmware.png)

### 2. Ghi `sdcard.img` ra thiết bị boot

Dùng [balenaEtcher](https://etcher.balena.io/) ghi `sdcard.img` ra
**một trong hai**: thẻ microSD trên shield **hoặc** USB stick — không
bao giờ cắm cả hai cùng lúc (cả hai bản copy chung một root PARTUUID,
`45533331-02`, kernel không phân biệt được). Mọi dữ liệu trên thiết bị
đều bị xóa.

Trong lúc thẻ/stick còn cắm trên PC, thêm 2 file này vào ổ FAT
`ESP32S31` (ổ hiện trong File Explorer). Cả hai đều không bắt buộc —
board boot bình thường không cần chúng — nhưng không có chúng thì không
có Wi-Fi hay SSH, chỉ còn console serial.

**Wi-Fi** — mở Notepad, lưu nội dung sau thành `wpa_supplicant.conf`
ở thư mục gốc của ổ (kiểu file **All files**, UTF-8, không BOM). Thay
tên Wi-Fi và mật khẩu, giữ nguyên dấu ngoặc kép:

```text
ctrl_interface=/var/run/wpa_supplicant
update_config=1
network={
    ssid="TÊN_WIFI"
    psk="MẬT_KHẨU_WIFI"
}
```

**SSH** — mở PowerShell hoặc Command Prompt, chạy
`ssh-keygen -t ed25519` rồi Enter hết theo mặc định. Copy
`id_ed25519.pub` trong `%USERPROFILE%\.ssh` ra thư mục gốc của ổ FAT.
Giữ private key (`id_ed25519`, không có đuôi) trên PC — không bao giờ
copy nó lên board. File `.pub` có sẵn cũng dùng được; chấp nhận nhiều
file `*.pub` hoặc một file tên `authorized_keys`, kể cả CRLF của Windows.

### 3. Boot và đăng nhập

Cắm thiết bị vào board (USB stick vào cổng USB-A, microSD vào khe trên
shield) rồi reset. Panel hiện banner và prompt `esp32s31#`; console
đăng nhập root không cần mật khẩu. Muốn dùng serial shell thì mở cổng
UART ở 115200 baud.

Tìm IP của board trong danh sách DHCP của router, hoặc thử
`ssh root@esp32s31.local`, rồi `ssh root@<địa-chỉ-IP>`. Lần kết nối đầu
tiên, kiểm tra **fingerprint ECDSA** hiển thị trước khi gõ `yes` — đối
chiếu trên board bằng
`dropbearkey -y -f /etc/dropbear/dropbear_ecdsa_host_key`.
Ghi lại image sẽ sinh host key mới; nếu SSH báo key đã đổi, kiểm tra
fingerprint mới trên board, chạy `ssh-keygen -R <địa-chỉ-IP>`, kết nối
lại và chỉ chấp nhận fingerprint khớp.

**SSH vẫn bị chặn?** Đã có file `.pub` mà vẫn không vào được, kiểm tra
trên board (serial):

```sh
ls -la /etc/dropbear/           # host key phải tồn tại
cat /root/.ssh/authorized_keys  # phải có public key của bạn
```

- `authorized_keys` trống: key chưa được nhập — kiểm tra file `.pub`
  có ở thư mục gốc ổ FAT không rồi reboot.
- `REMOTE HOST IDENTIFICATION HAS CHANGED`: host key đã đổi sau khi ghi
  lại image. Trên Windows, xóa entry cũ rồi kết nối lại:

```bat
ssh-keygen -f %USERPROFILE%\.ssh\known_hosts -R <địa-chỉ-IP>
ssh root@<địa-chỉ-IP>
```

Kiểm tra fingerprint mới trên board trước khi gõ `yes`.

**Kiểm tra mạng.** Trên board (serial hoặc SSH):

```sh
iw dev wlan0 link        # Link Wi-Fi: SSID và tín hiệu
ip addr show wlan0       # Địa chỉ IP Wi-Fi
ip addr show eth0        # Địa chỉ IP Ethernet (CoreBoard-1)
wpa_cli status           # Trạng thái wpa_supplicant
```

`wlan0` không có IP nghĩa là board chưa vào mạng — kiểm tra
`wpa_supplicant.conf` trên FAT rồi reboot.

**Dùng thiết bị boot đáng tin.** Ai cầm được thẻ/stick đều có thể thêm
public key của họ vào FAT và đăng nhập root. Nhưng cầm được thiết bị thì
cũng sửa được trực tiếp rootfs ext4 rồi. Chỉ dùng image này ở nơi bạn
kiểm soát được thẻ SD hoặc USB stick.

## Tính năng

| Tính năng | `esp32s31` | `coreboard1` | `korvo1` |
| --- | --- | --- | --- |
| Root | squashfs trong flash, overlay UBIFS ghi được | ext4 trên USB stick hoặc thẻ microSD | ext4 trên thẻ microSD |
| Console AMOLED (CO5300 QSPI, 410x502, DMA) | không | **có (fork này)** | không |
| Boot từ microSD | không | **có (fork này, khe trên shield)** | chính thẻ root |
| Tự nhập SSH key từ FAT lúc boot | không | **có (fork này)** | không |
| Lưu trữ | Mọi file: overlay trong flash | Mọi file trên stick/thẻ | Mọi file trên thẻ |
| Swap | zram (6 MiB) | zram, rồi 64 MiB trên p3 | zram, rồi 64 MiB trên p3 |
| RAM cho Linux (MemTotal) | khoảng 11,6 MiB | khoảng 11,1 MiB | 10,4 MiB |
| Console UART (`ttyS0`) | có | có | có |
| Console LCD, bàn phím USB, tmux desktop, touch (GT1151) | không | không | có |
| Wi-Fi station (`wlan0`): WPA2 và WPA3 Personal | có | có | có |
| Wi-Fi access point: WPA2 Personal, DHCP cho client | `wpa_supplicant`, `udhcpd` | `wpa_supplicant`, `hostapd`, `udhcpd` | `wpa_supplicant`, `hostapd`, `udhcpd` |
| Firewall và NAT (`nft`, rule nạp lúc boot) | có | có | có |
| WireGuard VPN (`wg`, client hoặc server) | có | có, thêm `wg-quick` | có (module), thêm `wg-quick` |
| Bluetooth (`hci0`): BlueZ, `bluetoothctl` | có | có | có |
| Thread (IEEE 802.15.4): OpenThread border router cho Matter | không | có | có |
| Ethernet (`eth0`) | không | Gigabit | adapter USB |
| USB host (DWC2) | không | stick/thẻ root; stick thứ hai gắn tay | bàn phím, chuột, ổ lưu trữ, adapter Ethernet |
| Tên trên mạng LAN (`esp32s31.local`, mDNS) | có | có | có |
| Reboot sau kernel panic hoặc treo (soft watchdog) | có | có | có |
| Log crash của lần boot trước (pstore) | có | có | có |
| LED RGB (`/sys/class/leds/rgb:status`) | không | GPIO60 | GPIO37 |
| GPIO, hardware RNG, HTTPS với `curl`, SSH (Dropbear, chỉ key) | có | có | có |
| I2C cho user space (`/dev/i2c-N`, `i2cdetect`, `i2cget`, `i2cset`) | không | `i2c-0` trên ESP_I2C (GPIO50/51) | `i2c-0`: touch và codec |

Lưu ý:

- Korvo-1 và Function-CoreBoard-1 không boot được nếu thiếu ổ đĩa root.
  Kernel sẽ đợi.
- Ghi flash image và disk image cùng một release: kernel nạp module từ
  ổ đĩa.
- `poweroff` đưa chip vào deep sleep. Chỉ nút reset mới khởi động lại.
- Linux chạy đơn nhân. Không dùng FPU (F không D) nên userspace là
  soft-float.
- Không có driver audio hay camera.

## Phần cứng đã test

Test trên Function-CoreBoard-1 với shield AMOLED CO5300 (bản
`coreboard1`), chip revision v0.0. Xem revision của board bằng
`python -m esptool --chip esp32s31 -p PORT chip-id`.

| Hạng mục | Kết quả |
| --- | --- |
| Boot từ microSD (khe shield, SDIO 4-bit 40 MHz) | đạt — đọc 13,2 MB/s, ghi 4,7 MB/s (`dd` 100 MB) |
| Boot từ USB stick, dual-boot (một thiết bị một lúc) | đạt |
| Console AMOLED 410x502, DMA | đạt — ~42 ms/frame, không lỗi |
| Banner + auto-login (prompt `esp32s31#`) | đạt |
| Wi-Fi station WPA2, DHCP tự nhận sau reboot | đạt |
| SSH chỉ key, tự nhập `.pub` từ FAT (cả USB lẫn SD) | đạt |
| Host key đổi sau khi ghi lại image, kiểm tra fingerprint | đạt |
| Bàn phím USB, touch (CST9217), app LVGL | chưa test |

Bản `esp32s31` và `korvo1` được test trên Korvo-1 như ở
[upstream](https://github.com/annoyedmilk/esp32-s31-linux#tested-hardware).

## Chân SD cho ESP32-S31 thường

Khe microSD trên shield đã nối sẵn các chân này. Với module ESP32-S31
thường, nối breakout microSD y hệt (SDMMC slot 0, 4-bit, 40 MHz):

<table>
<tr>
<td rowspan="10" valign="middle"><img src="docs/microsd-sdio-breakout-rbg.png" width="320" alt="Breakout microSD, chân SDIO"></td>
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
<tr><td>DET</td><td>— (không dùng; kernel tự dò thẻ)</td></tr>
</table>

Chân SPI của breakout (SO, SI, CS) dùng cho Arduino/ESP-IDF, không
dùng cho image Linux này. Bản `esp32s31` gốc boot từ flash, không có
SDMMC — muốn boot module thường từ SD thì bật SDMMC slot 0 trong DTS
như trong `esp32s31_coreboard1_amoled.dts` rồi build lại.

## Build từ source

Trên Linux (hoặc WSL2), với ESP-IDF ở `~/esp/esp-idf` đúng commit trong
`bootloader/esp-idf.version`, đã patch bằng `scripts/patch-esp-idf.sh`:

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

`flash.bin` ở `build/coreboard1/flash.bin`, disk image ở
`build/coreboard1/buildroot/sdcard.img`. Build full mất khoảng 45 phút.
`make help` liệt kê mọi target. Với macOS (Buildroot chạy trong
container) và các board khác, xem
[hướng dẫn build của upstream](https://github.com/annoyedmilk/esp32-s31-linux#build-from-source).

## Biên dịch chương trình của bạn

Một chương trình user-space thông thường — file `main.c` với `printf`,
đọc ghi file, socket, `/dev/i2c-0`... — không cần build lại Linux,
không cần kernel driver. Biên dịch chéo (cross-compile) trên PC, chép
file thực thi lên board rồi chạy như chương trình Linux bình thường.

Compiler có được sau khi build image từ source một lần (mục trên).
Buildroot để nó trong thư mục build:

```sh
build/br-output-coreboard1-amoled/host/bin/riscv32-buildroot-linux-musl-gcc -O2 -o hello main.c
scp hello root@<ip-board>:/root/
ssh root@<ip-board> 'chmod +x /root/hello && /root/hello'
```

Dùng đúng compiler này, đừng dùng `riscv64-linux-gnu-gcc` chung chung:
board là rv32, libc musl, userspace soft-float, nên file 64-bit glibc
sẽ không chạy được. Nếu bạn chỉ nạp image dựng sẵn thì chưa có
compiler — build từ source một lần để lấy nó.

Sau đó sửa chương trình chỉ là biên dịch lại rồi `scp` chép đè file cũ.
File nằm trong `/root` trên thiết bị boot nên tắt mở lại board vẫn còn,
chỉ mất khi ghi lại disk image từ đầu.

## Cập nhật

Từ v1.0.0, các release cùng major version giữ nguyên các giao diện sau:
output của lệnh `pinctrl`, dòng banner
`=== ESP32-S31 Linux / Buildroot ===`, tên trong `/etc/default/*`, và
bảng phân vùng của module. Để cập nhật, nạp `flash.bin` của release mới
và ghi disk image của nó (sẽ xóa file trên ổ đĩa, nên copy ra trước).

## Giấy phép

`LICENSE` (MIT) áp dụng cho build system, script và file rootfs. Các
file khác có header SPDX: `bootloader/` và nền tảng OpenSBI là
BSD-2-Clause, `bootloader/components/esp_hosted/` là Apache-2.0,
`linux/` và `br2-external/package/esp-hosted-linux/` là GPL-2.0.
Image của một release chứa chương trình của nhiều dự án khác: text giấy
phép của chúng ở `esp32s31-linux-VERSION-licenses.tar.xz` và source ở
`esp32s31-linux-VERSION-sources.tar` của cùng release đó.
