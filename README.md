**English** | [Русский](README.ru.md)

# vfdstat

A C daemon that shows the status of a Linux server on the
[io_node](https://github.com/Kensi-XM/io_node) VFD display
(Futaba 8-MD-06INKM: 8 cells of 5×7, 40×7 pixels) over TCP.

No dependencies besides libc. Data comes straight from `/proc`, `statvfs`, cgroups,
the Docker API and Bluetooth (HCI monitor); no external programs are started.
About 1.5 MB RAM and under 1% CPU on an Amlogic S905X.

## Screens

A carousel, a few seconds per screen. Icons, sparklines and gauges are drawn as a bitmap (`F`),
and the node draws text on top of it (`TP`).

| Screen | Example |
|---|---|
| `clock` | `15:48:07` or ` 3:48 PM` |
| `date` | `SA 28.11` |
| `air_temp`, `humidity`, `co2`, `pm` | house icon `20.4°C`, drop `47%` + graph, `CO2  605` + gauge, `PM2.5  2` / `PM10  2` |
| `cpu`, `temp`, `ram` | icon + `12%` / `42°C` + one-minute graph |
| `rx`, `tx` | arrow + `1.2M` + graph |
| `disks` | `SD  77%` + vertical gauge, one screen per disk |
| `falcon` | ✓/✗ `FALCON`, then `FAL 194M` |
| `docker` | `DOCK 5/5` |
| `uptime` | `3d 17h` |
| `wifi` | signal bars + `-62dBm` |

Alerts (a blinking `!` between screens): Falcon not answering, containers not running,
overheating, low disk space, low memory, CO2 or PM2.5 above the threshold.

Air data comes from the BLE advertisements of a Qingping sensor (UUID 0xFDCD).
The daemon only listens on the HCI monitor channel (like `btmon`) and sends nothing
to the adapter, so packets arrive while another program (here Falcon) scans through BlueZ.

`falcon` is the author's home dashboard; drop it from `screens` if you don't run it.

## Build and install

```sh
make
sudo make install          # /usr/local/bin, /etc/vfdstat.conf (if missing), systemd unit
sudo systemctl enable --now vfdstat
```

Updating a server where the repository is cloned to `/opt/vfdstat/src`:
`sudo vfdstat-update` pulls new commits, builds, installs and restarts the service
(`-f` rebuilds without new commits). `/etc/vfdstat.conf` is left untouched.

Without a display: `vfdstat --preview /etc/vfdstat.conf` prints every screen as ASCII art.

The service runs as a `DynamicUser` with the `docker` group (container count) and
`CAP_NET_RAW` (Bluetooth); it does not need root.

## Configuration

Everything is in `/etc/vfdstat.conf`; run `systemctl restart vfdstat` after editing. The main keys:

```ini
host = 192.168.1.50          # io_node address
screens = clock,date,air,cpu,temp,ram,rx,tx,disks,falcon,docker,uptime,wifi
clock = 24                   # or 12
bright = 160                 # 0..255
night_from = 23              # at night: night_mode = off (filament off) or dim (bright_night)
night_to = 7
night_mode = off
off = mon-fri 06:00-16:00    # fully off in these windows; add as many lines as needed
disk = /:SD                  # path:LABEL, label up to 3 characters
air_mac = any                # or the sensor MAC, AA:BB:CC:DD:EE:FF
```

All keys with comments are in [vfdstat.conf](vfdstat.conf).

## Protocol

The node takes text commands on TCP port 3333, one line per command:
`T`, `TP`, `F <70 hex>`, `B`, `PWR`, `PING`. Every command gets an `OK` or `ERR` reply,
and asynchronous events arrive as `E ...` lines. The daemon reconnects by itself and
resends the whole state after `E sys boot`. Full description:
[io_node protocol](https://github.com/Kensi-XM/io_node/blob/main/docs/PROTOCOL.md).
