# ZTE ZXV10 B700V5 (MediaTek MT8653 / MT85xx) — Инструкция по установке Linux 4.4.302 и Debian 12

## 1. Структура папок

```text
B700v5-Linux-4.4-Release/
├── INSTALL.md                                  ← эта инструкция
├── 1_kernel_sources/                           ← пропатченные исходники ядра 4.4.302 + DTS + патчи
│   ├── linux-4.4.302-b700v5-patched.tar.xz     ← полный архив без потерь (для сборки в Linux/WSL2)
│   ├── linux-4.4.302/                          ← распакованное дерево исходников (HEAD = 7e806f08)
│   ├── dts/
│   │   ├── mt8653-zte-b700v5.dts               ← исходник Device Tree
│   │   └── mt8653-zte-b700v5.dtb               ← скомпилированный Device Tree
│   ├── patches/                                ← все 25 git-патчей (0001..0025)
│   ├── mt8653_b700v5_defconfig                 ← defconfig платформы
│   ├── config-4.4.302-b700v5                   ← полный рабочий .config
│   ├── initramfs_dev.txt                       ← таблица базовых /dev узлов
│   └── mk_b700v5_images.py                     ← упаковщик uImage и kernel1_4.4.img (ZTE Ufw\x88)
├── 2_kernel_and_base_rootfs/                   ← готовое ядро + встроенный базовый rootfs + DTS
│   ├── uImage                                  ← 4 041 032 Б (0x3da948) для U-Boot / mtd1
│   ├── kernel1_4.4.img                         ← 4 041 128 Б (0x3da9a8) с заголовком ZTE Ufw\x88
│   ├── zImage-dtb                              ← zImage + приклеенный DTB
│   ├── mt8653-zte-b700v5.dts                   ← исходник DTS
│   ├── mt8653-zte-b700v5.dtb                   ← скомпилированный DTB
│   ├── rootfs-busybox-dropbear.squashfs        ← отдельный squashfs базового rootfs (XZ)
│   ├── rootfs-busybox-dropbear.tar.gz          ← архив базового rootfs (BusyBox 1.36.1 + Dropbear)
│   ├── config-4.4.302-b700v5
│   ├── System.map
│   └── SHA256SUMS.txt
└── 3_debian_image/                             ← готовый Debian 12.15 Bookworm (armel, sysvinit-core)
    ├── debian-12-bookworm-armel-b700v5-usb.img     ← готовый образ 768 МиБ для записи на флешку
    ├── debian-12-bookworm-armel-b700v5-usb.img.xz  ← он же, сжатый XZ
    ├── debian-12-bookworm-armel-b700v5-rootfs.tar.gz ← архив настроенной ФС Debian (root:root)
    └── SHA256SUMS.txt
```

### Основные характеристики и доступы
- **Консоль UART (`ttyMT0`)**: `115200 8N1`
- **Логин / пароль**: `root` / `root` (и в Debian, и в аварийном initramfs)
- **Сеть (`eth0`)**: Star EMAC, постоянный MAC задаётся в U-Boot (`ethaddr=02:b7:00:05:00:01`) и передаётся через `mt85xx_star_emac.macaddr=${ethaddr}`.
- **SSH**:
  - В Debian 12: OpenSSH (порт `22`, `PermitRootLogin yes`, установлен `haveged` — пул энтропии готов за ~5 с).
  - В базовом BusyBox initramfs: Dropbear 2024.86 (порт `22`, без `haveged`, ожидание первого SSH-подключения после холодного старта ~60–80 с).
- **Светодиоды (`/sys/class/leds/`)**: `b700v5:led1-gpio94` (по умолчанию `heartbeat`), `led2-gpio95`, `led3-gpio88`, `led4-gpio4`, `led5-gpio6`.
- **USB-хост**: работают все 3 контроллера MUSB (порты на плате, проверены флешка и USB Gigabit LAN).

---

## 2. Правила безопасности и вход в U-Boot

> **ВАЖНО:** НИКОГДА не стирайте и не записывайте NAND по адресам ниже `0x00500000` (`0x00000000..0x004fffff` — загрузчик, env и резервная область, в Linux раздел `mtd0` всегда read-only).

1. Подключите USB-UART к приставке (`115200 8N1`).
2. Подайте питание и во время отсчёта `Hit any key to stop autoboot: 3` нажмите **`Ctrl+C`** + **`Enter`**.
3. Должно появиться приглашение `STB-BOOT #`.

### Разметка NAND (256 МиБ, сектор 128 КиБ)

| MTD | Имя | Смещение | Размер | Назначение |
|-----|-----|----------|--------|------------|
| `mtd0` | `bootloader_reserved` | `0x00000000` | `0x00500000` (5 МиБ) | Загрузчик + env + резерв (**всегда RO**) |
| `mtd1` | `kernel` | `0x00500000` | `0x00600000` (6 МиБ) | `uImage` (выровнен до `0x3e0000` = 4 063 232 Б) |
| `mtd2` | `rootfs` | `0x00b00000` | `0x04000000` (64 МиБ) | Свободно (под внешний rootfs) |
| `mtd3` | `data` | `0x04b00000` | `0x0b500000` (181 МиБ) | Свободно (пользовательские данные) |

---

## 3. Вариант А — Прошивка готового ядра + базового rootfs (`2_kernel_and_base_rootfs`)

Файл `uImage` уже содержит встроенный initramfs (BusyBox 1.36.1 + Dropbear SSH + `udhcpc` + двойной `/init`, который автоматически запускает Debian с `/dev/sda1`, если флешка подключена).

### 3.1. Проверка запуска в RAM по TFTP (без прошивки)
Поднимите TFTP-сервер на ПК (например, IP ПК `192.168.100.87`) с корневой папкой `2_kernel_and_base_rootfs/`. В `STB-BOOT #`:

```text
setenv ethaddr 02:b7:00:05:00:01
setenv ipaddr 192.168.100.222
setenv serverip 192.168.100.87
setenv autostart no
setenv verify yes
setenv bootargs 'console=ttyMT0,115200n8 mt85xx_star_emac.macaddr=02:b7:00:05:00:01 rescue=1'
tftpboot 0x039fffc0 uImage
bootm 0x039fffc0
```
Ожидаемый размер `tftpboot`: `4041032 (3da948 hex)`.

### 3.2. Постоянная прошивка в `mtd1` (`0x00500000`) и фиксация MAC
В `STB-BOOT #` (если ещё не сохраняли резервные копии стоковых переменных, сохраните их):

```text
setenv stock_bootcmd safe
setenv stock_bootargs 'noinitrd root=/dev/mtdblock7 ro '

setenv ethaddr 02:b7:00:05:00:01
setenv ipaddr 192.168.100.222
setenv serverip 192.168.100.87
setenv autostart no
setenv verify yes

tftpboot 0x039fffc0 uImage
mw.b 0x03dda908 0xff 0x56b8

nand erase 0x500000 0x600000
nand write 0x039fffc0 0x500000 0x3e0000

mw.b 0x039fffc0 0 0x100
nand read 0x039fffc0 0x500000 0x3e0000
md.b 0x039fffc0 10

setenv bootdelay 3
setenv bootcmd 'setenv bootargs console=ttyMT0,115200n8 mt85xx_star_emac.macaddr=${ethaddr}; nand read 0x039fffc0 0x500000 0x3e0000; bootm 0x039fffc0'
saveenv
reset
```
*Примечание:* `md.b 0x039fffc0 10` должен начинаться с `27 05 19 56` (магия `uImage`). Свой `uImage` другого размера выравнивайте вверх до кратности `0x20000` (128 КиБ).

---

## 4. Вариант Б — Установка Debian 12 Bookworm (`armel`) на USB-флешку (`3_debian_image`)

Сначала прошейте ядро из **Варианта А** (пункт 3.2). Встроенный `/init` автоматически ищет `/dev/sda1`, проверяет `/sbin/init` и `/etc/debian_version` и делает `switch_root`.

### Способ Б1 — Запись готового `.img` образа (проще всего)
1. **Windows**: запишите `3_debian_image/debian-12-bookworm-armel-b700v5-usb.img` на USB-флешку (от 1 ГБ) через **Rufus**, **BalenaEtcher** или **Win32DiskImager**.  
   *(Если используете `.img.xz`, предварительно распакуйте или выберите прямо в BalenaEtcher.)*
2. **Linux / WSL2**:
   ```sh
   sudo dd if=debian-12-bookworm-armel-b700v5-usb.img of=/dev/sdX bs=4M status=progress conv=fsync
   # или напрямую из .xz:
   xzcat debian-12-bookworm-armel-b700v5-usb.img.xz | sudo dd of=/dev/sdX bs=4M status=progress conv=fsync
   ```
   *(Осторожно проверьте букву диска `/dev/sdX`!)*
3. Вставьте флешку в B700V5 и включите питание — плата сама загрузит Debian 12 (`b700v5-debian login:`).
4. **Расширение раздела на всю флешку** (по умолчанию образ занимает 768 МиБ). На приставке по SSH:
   ```sh
   fdisk /dev/sda
   # Команды: p (посмотреть Start сектор sda1, обычно 2048), d, n, p, 1, <Start>, Enter (до конца), w
   resize2fs /dev/sda1
   df -h /
   ```
   *(Если `fdisk` попросит перезагрузку — выполните `reboot`, затем `resize2fs /dev/sda1`.)*

### Способ Б2 — Ручная распаковка архива `debian-12-bookworm-armel-b700v5-rootfs.tar.gz`
Подходит, если нужно сразу разметить флешку целиком (в том числе из самого Debian/Linux или аварийного BusyBox):

```sh
# 1. Создать один Linux-раздел (тип 83) на /dev/sda1
fdisk /dev/sda   # o, n, p, 1, Enter, Enter, t, 83, w

# 2. Отформатировать с флагами, совместимыми с ядром Linux 4.4!
#    (на BusyBox можно просто: mke2fs -F -L debian-root /dev/sda1)
mkfs.ext4 -O ^64bit,^metadata_csum,^orphan_file -L debian-root /dev/sda1

# 3. Смонтировать и распаковать (с сохранением прав и владельцев)
mkdir -p /mnt/debian
mount /dev/sda1 /mnt/debian
tar --numeric-owner -xzf debian-12-bookworm-armel-b700v5-rootfs.tar.gz -C /mnt/debian
sync
umount /mnt/debian
```

### После первого входа в Debian (`ssh root@<IP>`, пароль `root`)
- **Установка времени** (на плате нет батарейки RTC — после отключения питания дата сбрасывается на `1970-01-01`, из-за чего `apt-get update` ругается на срок действия Release-файлов):
  ```sh
  date -u -s '2026-12-28 00:00:00'
  apt-get update
  apt-get install -y fake-hwclock ntp   # или htpdate для автосинхронизации по HTTP
  ```
- **Смена пароля**: `passwd`
- **Управление светодиодами**:
  ```sh
  echo 1 > /sys/class/leds/b700v5:led2-gpio95/brightness
  echo 0 > /sys/class/leds/b700v5:led2-gpio95/brightness
  echo heartbeat > /sys/class/leds/b700v5:led3-gpio88/trigger
  echo none > /sys/class/leds/b700v5:led1-gpio94/trigger
  ```
- **Примечание про `dpkg --audit`**: из-за первичного bootstrap на хосте через `dpkg-deb` у части базовых пакетов могут отсутствовать старые `.list`-файлы. На работу системы и `apt` это не влияет.

---

## 5. Вариант В — Сборка ядра и DTS из исходников (`1_kernel_sources`)

> **Важно для Windows/NTFS:** в исходниках Linux 4.4 есть 12 пар файлов netfilter, различающихся только регистром букв (например `xt_MARK.h` и `xt_mark.h`). На NTFS такие имена накладываются друг на друга, поэтому для сборки распаковывайте **`linux-4.4.302-b700v5-patched.tar.xz`** внутри Linux / WSL2 (на ext4)!

```sh
# 1. Распаковка в Linux / WSL2
tar -xJf linux-4.4.302-b700v5-patched.tar.xz
cd linux-4.4.302-b700v5

# 2. Задать ARMv6 cross-toolchain (например gcc 7.3.0 arm-linux- / arm-buildroot-linux-gnueabi-)
export ARCH=arm
export CROSS_COMPILE=/path/to/toolchain/bin/arm-linux-

# 3. Конфигурация (готовый .config или defconfig)
cp ../config-4.4.302-b700v5 .config
# или: make mt8653_b700v5_defconfig
make olddefconfig

# 4. (Опционально) Встроить базовый rootfs как initramfs:
#    в .config укажите CONFIG_INITRAMFS_SOURCE="/путь/к/rootfs /путь/к/initramfs_dev.txt"
#    и при необходимости распакуйте 2_kernel_and_base_rootfs/rootfs-busybox-dropbear.tar.gz

# 5. Сборка ядра и DTS
make -j"$(nproc)" zImage mt8653-zte-b700v5.dtb

# 6. Упаковка в uImage (для U-Boot) и kernel1_4.4.img (с заголовком ZTE)
python3 ../mk_b700v5_images.py \
    --zimage arch/arm/boot/zImage \
    --dtb arch/arm/boot/dts/mt8653-zte-b700v5.dtb \
    --outdir ../out
```

### Пересборка только DTS
```sh
# После правки arch/arm/boot/dts/mt8653-zte-b700v5.dts:
make ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" mt8653-zte-b700v5.dtb
python3 ../mk_b700v5_images.py \
    --zimage arch/arm/boot/zImage \
    --dtb arch/arm/boot/dts/mt8653-zte-b700v5.dtb \
    --outdir ../out
```
Или вручную через `dtc`:
```sh
dtc -I dts -O dtb -o mt8653-zte-b700v5.dtb mt8653-zte-b700v5.dts
```

---

## 6. Аварийный режим и откат на стоковую прошивку

- **Загрузить встроенный BusyBox + Dropbear SSH (не трогая флешку)**:
  - Просто выньте USB-флешку и включите питание — через 6 с сработает автоматический fallback.
  - Либо в `STB-BOOT #`:
    ```text
    setenv bootargs console=ttyMT0,115200n8 mt85xx_star_emac.macaddr=${ethaddr} rescue=1
    nand read 0x039fffc0 0x500000 0x3e0000; bootm 0x039fffc0
    ```
- **Вернуться на стоковую прошивку**:
  ```text
  setenv bootcmd safe
  setenv bootargs 'noinitrd root=/dev/mtdblock7 ro '
  saveenv
  reset
  ```
- **Проверка целостности файлов**:
  ```sh
  cd 2_kernel_and_base_rootfs && sha256sum -c SHA256SUMS.txt
  cd ../3_debian_image && sha256sum -c SHA256SUMS.txt
  ```
