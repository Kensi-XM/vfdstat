[English](README.md) | **Русский**

# vfdstat

Демон на C, который показывает статус Linux-сервера на VFD-дисплее
[io_node](https://github.com/Kensi-XM/io_node) (Futaba 8-MD-06INKM: 8 знакомест 5×7,
40×7 пикселей) по TCP.

Без зависимостей: только libc. Данные берёт напрямую из `/proc`, `statvfs`, cgroup,
Docker API и Bluetooth (HCI monitor), внешние программы не запускает. ~1.5 МБ RAM, <1% CPU
на Amlogic S905X.

## Экраны

Карусель, каждый экран несколько секунд. Иконки, графики и шкалы рисуются картинкой (`F`),
текст выводит сам узел (`TP`) поверх неё.

| Экран | Пример |
|---|---|
| `clock` | `15:48:07` или ` 3:48 PM` |
| `date` | `SA 28.11` |
| `air_temp`, `humidity`, `co2`, `pm` | значок дома `20.4°C`, капля `47%` + график, `CO2  605` + шкала, `PM2.5  2` / `PM10  2` |
| `cpu`, `temp`, `ram` | иконка + `12%` / `42°C` + график за минуту |
| `rx`, `tx` | стрелка + `1.2M` + график |
| `disks` | `SD  77%` + вертикальная шкала, по экрану на диск |
| `falcon` | ✓/✗ `FALCON`, затем `FAL 194M` |
| `docker` | `DOCK 5/5` |
| `uptime` | `3d 17h` |
| `wifi` | полоски сигнала + `-62dBm` |

Тревоги (мигающий `!` между экранами): Falcon не отвечает, не все контейнеры запущены,
перегрев, мало места, мало памяти, CO2 и PM2.5 выше порога.

Данные о воздухе берутся из рекламных BLE-пакетов датчика Qingping (UUID 0xFDCD).
Демон только слушает канал HCI monitor (как `btmon`) и ничего не отправляет адаптеру.
Пакеты приходят, пока кто-то другой (здесь Falcon) сканирует через BlueZ.

`falcon` — домашний дашборд автора; если его у вас нет, уберите экран из `screens`.

## Сборка и установка

```sh
make
sudo make install          # /usr/local/bin, /etc/vfdstat.conf (если его ещё нет), systemd unit
sudo systemctl enable --now vfdstat
```

Обновление на сервере, где репозиторий склонирован в `/opt/vfdstat/src`:
`sudo vfdstat-update` подтягивает новые коммиты, собирает, устанавливает и перезапускает
сервис (`-f` пересобирает без новых коммитов). Конфиг `/etc/vfdstat.conf` при этом не трогается.

Проверить без дисплея: `vfdstat --preview /etc/vfdstat.conf` выводит все экраны ASCII-картинкой.

Сервис работает под `DynamicUser` с группой `docker` (счётчик контейнеров) и `CAP_NET_RAW`
(Bluetooth); root ему не нужен.

## Настройка

Всё в `/etc/vfdstat.conf`, после правки нужен `systemctl restart vfdstat`. Основное:

```ini
host = 192.168.1.50          # адрес узла io_node
screens = clock,date,air,cpu,temp,ram,rx,tx,disks,falcon,docker,uptime,wifi
clock = 24                   # или 12
bright = 160                 # 0..255
night_from = 23              # ночью: night_mode = off (накал выключен) или dim (bright_night)
night_to = 7
night_mode = off
off = mon-fri 06:00-16:00    # полностью выключать в эти окна; строк может быть несколько
disk = /:SD                  # путь:метка, метка до 3 символов
air_mac = any                # или MAC датчика, AA:BB:CC:DD:EE:FF
```

Все параметры с комментариями есть в [vfdstat.conf](vfdstat.conf).

## Протокол

Узел принимает текстовые команды по TCP-порту 3333, по одной строке на команду:
`T`, `TP`, `F <70 hex>`, `B`, `PWR`, `PING`. На каждую команду приходит ответ `OK` или `ERR`.
Асинхронные события приходят строками `E ...`. Демон переподключается сам, а после
`E sys boot` заново отправляет всё состояние. Полное описание:
[протокол io_node](https://github.com/Kensi-XM/io_node/blob/main/docs/PROTOCOL.ru.md).
