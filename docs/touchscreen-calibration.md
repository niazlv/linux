# 3DS Linux — тачскрин: калибровка + оверлей отпечатков

## Что изменено
Один файл: `kernel/drivers/platform/nintendo3ds/tsc/touch.c`
(экранная клавиатура и тач целиком живут в этом драйвере ядра — не в userspace).

### Исправлен корень проблемы «нажатия не совпадают»
Старый код делал `screen = raw * 320/4095` и **игнорировал** DT-свойства
`touchscreen-swapped-x-y` / `touchscreen-inverted-y`. Теперь:
- координаты проходят через афинную калибровку `touch_raw_to_screen()`
  (min/max по каждой сырой оси + swap + invert);
- swap/invert берутся из device tree в `probe` (наконец-то применяются);
- все коэффициенты — writable `module_param`, меняются в рантайме без пересборки.

### Добавлен режим калибровки/диагностики (как «показывать касания» в Android)
Прячет клавиатуру, рисует мишени по углам+центру, живой курсор-кружок,
цветной трейл линиями, вверху — числа `raw`/`scr` и захваченные `cap` min/max.
Пока водишь стилусом — драйвер сам ловит крайние сырые значения.

## Параметры (sysfs)
`/sys/module/ctr_touch/parameters/`
- `calib`        — 1: войти в режим калибровки; 0: выйти (и **применить** захват)
- `cal_apply`    — запись 1: применить текущий захват в cal_* немедленно
- `cal_x_min/max`, `cal_y_min/max` — сырые границы АЦП по осям
- `cal_swap_xy`, `cal_invert_x`, `cal_invert_y` — ориентация

Их же можно задать в cmdline загрузчика: `ctr_touch.calib=1`, `ctr_touch.cal_invert_x=1` и т.д.

## Как калибровать (на железе)
```sh
echo 1 > /sys/module/ctr_touch/parameters/calib   # клавиатура скрыта, видны мишени
# стилусом медленно проведи во ВСЕ 4 угла и по краям (драйвер ловит min/max)
echo 0 > /sys/module/ctr_touch/parameters/calib   # выход + авто-применение захвата
# проверь клавиатуру. Если оси перепутаны/зеркальны — поправь ориентацию:
echo 1 > /sys/module/ctr_touch/parameters/cal_invert_x    # пример
cat /sys/module/ctr_touch/parameters/cal_x_min            # посмотреть текущее
```
Чтобы сохранить между перезагрузками — либо пропиши найденные значения в
cmdline загрузчика (`firm_linux_loader`), либо в init-скрипт rootfs
(`echo ... > /sys/module/ctr_touch/parameters/...` при старте).

## Сборка (Docker, проверено — собирает zImage начисто)
Для `zImage` нужен только arm(32) кросс-gcc; musl/bootlin-тулчейн и rootfs.cpio.gz НЕ нужны
(initramfs не вшит, rootfs грузит загрузчик отдельно). Образ `Dockerfile` рядом.
```sh
cd 3ds-linux
docker build -t 3dslinux-build .
# ВАЖНО: поднять лимит дескрипторов, иначе параллельная сборка падает с
# "Too many open files" (дефолт Docker Desktop на macOS слишком мал)
docker run --rm --ulimit nofile=1048576:1048576 -v "$PWD/kernel:/src" 3dslinux-build \
    bash -c "make nintendo3ds_defconfig && make -j\$(nproc) zImage"
# результат: kernel/arch/arm/boot/zImage
```
На SD: заменить `zImage` этим файлом. DTB (`nintendo3ds_ctr.dtb` для old 3DS) менять не нужно —
драйвер уже читает существующие DT-свойства. firm_linux_loader и arm9linuxfw.bin трогать не надо.

Собранный образ этой правки уже лежит в `3ds-linux/zImage-touch-calib`.

## Проверить на живой консоли
- Клавиша должна срабатывать там, куда реально тыкаешь (не «мимо»).
- `dmesg | grep 3dstsc` покажет строку `calibration applied: x[..] y[..] ...` после выхода из calib.
