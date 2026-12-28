# Linux 4.4.302 for MediaTek MT8653 / MT85xx (ZTE ZXV10 B700V5)

Порт ядра **Linux 4.4.302** для приставки **ZTE ZXV10 B700V5** на SoC **MediaTek MT8653 (MT85xx)** (ARM1176JZF-S, ARMv6 + VFPv2, 512 МиБ DDR3, 256 МиБ NAND).

> **ВНИМАНИЕ!** Все действия с устройством вы выполняете на свой страх и риск.  
> **НИКОГДА не стирайте и не записывайте NAND по адресам ниже `0x00500000`** (`0x00000000..0x004fffff` — загрузчик, переменные U-Boot env и резервная область). В этом порте раздел `mtd0` всегда смонтирован только для чтения (**RO**).

## Статус оборудования

| Компонент | Статус | Примечание |
|-----------|--------|------------|
| CPU / RAM | Работает | Single-core ARM1176JZF-S (`ARMv6`, VFPv2), 512 МиБ DDR3 |
| UART (`ttyMT0`) | Работает | `115200 8N1` |
| Ethernet (`eth0`) | Работает | Star EMAC, постоянный MAC передаётся через `mt85xx_star_emac.macaddr=${ethaddr}` |
| USB Host (MUSB) | Работает | Все 3 контроллера MUSB (на плате распаяны 2 порта; проверены USB-флешки и USB Gigabit LAN) |
| NAND (256 МиБ) | Работает | 4 раздела (`mtd0` 5 МиБ RO, `mtd1` 6 МиБ kernel, `mtd2` 64 МиБ rootfs, `mtd3` 181 МиБ data) |
| GPIO и LED | Работает | 114 GPIO (CKGEN + PDWNC), 5 LED (`/sys/class/leds/b700v5:led1-gpio94`..`led5-gpio6`, на плате распаяны 4) |
| HDMI / видеодекодер | Не поддерживается | На MT8653 вывод HDMI/AV и декодер закрыты в проприетарном модуле `bdpdrv1.ko` под ядро 2.6.35 |

## Готовые образы (Releases)

Скомпилированные бинарники приложены в разделе **[Releases](https://github.com/Explorer9952/linux-4.4-mt8653-b700v5/releases)**:

- **`b700v5-linux-4.4.302-kernel-only.zip`** / **`uImage-kernel-only`** — чистое ядро Linux 4.4.302 + DTB (`CONFIG_INITRAMFS_SOURCE=""`, без встроенного rootfs).
- **`b700v5-linux-4.4.302-kernel-plus-rootfs.zip`** / **`uImage-kernel-plus-rootfs`** — ядро Linux 4.4.302 + встроенный базовый initramfs (**BusyBox 1.36.1 + Dropbear SSH + `udhcpc`** + двойной `/init` с автозагрузкой **Debian 12 armel** с `/dev/sda1`, логин/пароль: `root` / `root`).
- **`mt8653-zte-b700v5.dtb`** — скомпилированный Device Tree.
- **`SHA256SUMS-release.txt`** — контрольные суммы всех файлов релиза.

## Структура дополнений в репозитории (`b700v5/`)

- `b700v5/INSTALL.md` — подробная инструкция по прошивке, запуску Debian 12 с USB, аварийному режиму и откату на сток.
- `b700v5/mk_b700v5_images.py` — упаковщик `zImage + DTB` в `zImage-dtb`, `uImage` (для U-Boot) и `kernel1_4.4.img` (заголовок ZTE `Ufw\x88`).
- `b700v5/config-4.4.302-b700v5` — рабочий `.config` для сборки ядра со встроенным initramfs.
- `b700v5/config-4.4.302-b700v5-kernel-only` — рабочий `.config` для сборки чистого ядра без initramfs.
- `b700v5/initramfs_dev.txt` — список базовых `/dev`-узлов для `CONFIG_INITRAMFS_SOURCE`.

Device Tree находится в [`arch/arm/boot/dts/mt8653-zte-b700v5.dts`](arch/arm/boot/dts/mt8653-zte-b700v5.dts), defconfig — в [`arch/arm/configs/mt8653_b700v5_defconfig`](arch/arm/configs/mt8653_b700v5_defconfig).

## Сборка из исходников (Linux / WSL2)

> **Важно:** в дереве Linux 4.4 есть 12 пар файлов netfilter, различающихся только регистром букв (например, `xt_MARK.h` и `xt_mark.h`). Клонируйте и собирайте строго на регистрозависимой ФС (`ext4` в Linux / WSL2), не на Windows NTFS!

```sh
git clone https://github.com/Explorer9952/linux-4.4-mt8653-b700v5.git
cd linux-4.4-mt8653-b700v5

export ARCH=arm
export CROSS_COMPILE=/path/to/armv6-toolchain/bin/arm-linux-

# Вариант 1: чистое ядро без встроенного rootfs
cp b700v5/config-4.4.302-b700v5-kernel-only .config
# Вариант 2: со встроенным initramfs (укажите свой путь в CONFIG_INITRAMFS_SOURCE)
# cp b700v5/config-4.4.302-b700v5 .config
# или: make mt8653_b700v5_defconfig

make olddefconfig
make -j"$(nproc)" zImage mt8653-zte-b700v5.dtb

python3 b700v5/mk_b700v5_images.py \
    --zimage arch/arm/boot/zImage \
    --dtb arch/arm/boot/dts/mt8653-zte-b700v5.dtb \
    --outdir ../out
```

## Краткая инструкция по прошивке (U-Boot)

1. Подключитесь по UART (`115200 8N1`), подайте питание и остановите загрузку (`Ctrl+C` + `Enter`) до приглашения `STB-BOOT #`.
2. Прошейте `uImage` в `mtd1` (`0x00500000`, размер выравнен вверх до кратности `0x20000` — для `uImage-kernel-plus-rootfs` это `0x3e0000`):

```text
setenv stock_bootcmd safe
setenv stock_bootargs 'noinitrd root=/dev/mtdblock7 ro '

setenv ethaddr 02:b7:00:05:00:01
setenv ipaddr 192.168.100.222
setenv serverip 192.168.100.87
setenv autostart no
setenv verify yes

tftpboot 0x039fffc0 uImage-kernel-plus-rootfs
# При необходимости добейте хвост 0xff до кратности 0x20000 (пример для 4041032 Б = 0x3da948):
mw.b 0x03dda908 0xff 0x56b8

nand erase 0x500000 0x600000
nand write 0x039fffc0 0x500000 0x3e0000

setenv bootdelay 3
setenv bootcmd 'setenv bootargs console=ttyMT0,115200n8 mt85xx_star_emac.macaddr=${ethaddr}; nand read 0x039fffc0 0x500000 0x3e0000; bootm 0x039fffc0'
saveenv
reset
```

Полная инструкция (тестовый запуск по TFTP без прошивки, разметка NAND, установка Debian 12 на USB, аварийный режим `rescue=1` и откат на сток) — в [`b700v5/INSTALL.md`](b700v5/INSTALL.md).

## Разработка и патчи

Базовая ветка — Linux `4.4.302` (`0ec1a692`). Поверх неё наложены 25 коммитов портирования (`7e806f08`), включая:
- платформу `mach-mt85xx`, ARMv6 proc_info, UART `ttyMT0`, BIM+PDWNC IRQ, Timer0/t64;
- Ethernet Star EMAC + параметр `macaddr=`;
- защищённую разметку NAND (`mtd0` RO);
- драйвер GPIO `gpio-mt85xx.c` и 5 светодиодов;
- фиксы хост-контроллера MUSB USB (32-битный RMW, `0x690` FIFO width, PHY init, `busctl_offset`, эмуляция data toggle `RXTOG`/`TXTOG`, изоляция per-instance IO ops при мульти-инстанс инициализации и импульс VBUS).
