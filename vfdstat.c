/*
 * vfdstat — server status carousel for the io_node VFD (8 cells of 5x7, 40x7 px).
 *
 * Talks the io_node text protocol over TCP. One cell can hold either a character
 * (drawn by the node's own font via TP/T) or graphics (sent with F). Icons, sparklines
 * and gauges are drawn into the bitmap; text goes on top with TP.
 *
 * Usage:  vfdstat [config]        run the daemon (default /etc/vfdstat.conf)
 *         vfdstat --preview [cfg] render every screen once as ASCII and exit
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define NCELL 8
#define HIST 15          /* sparkline width: 3 cells x 5 px */
#define MAXDISK 8
#define MAXALERT 8

/* ------------------------------------------------------------------ config */

static struct {
    char host[64];
    int port;
    int dwell, clock_dwell, alert_dwell;
    int bright, bright_night, night_from, night_to;
    char iface[32];
    char screens[256];
    int ndisk;
    char disk_path[MAXDISK][128];
    char disk_label[MAXDISK][16];
    char falcon_host[64];
    int falcon_port;
    char falcon_path[96];
    char falcon_cgroup[192];
    char docker_sock[108];
    int temp_warn, disk_warn, ram_warn, co2_warn, pm25_warn;
    int hist_sec;
    int night_off;            /* 1 = filament off at night, 0 = only dim */
    int air_any;              /* accept any Qingping sensor */
    uint8_t air_mac[6];       /* as sent over the air: least significant byte first */
    int air_stale;            /* seconds without a packet before air screens hide */
    int clock12;              /* 1 = 12-hour clock with AM/PM */
    int noff;                 /* "off" schedule: display fully off in these windows */
    struct { uint8_t days; int from, to; } off[16];   /* days: bit = tm_wday (0 = Sunday) */
} cfg;

/* "mon-fri", "sat,sun", "daily", "weekdays", "weekends" -> bit mask of tm_wday */
static int parse_days(const char *s)
{
    static const char *dn[] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s", s);
    int mask = 0;
    for (char *sv, *t = strtok_r(tmp, ",", &sv); t; t = strtok_r(NULL, ",", &sv)) {
        if (!strcasecmp(t, "daily") || !strcasecmp(t, "all")) { mask |= 0x7F; continue; }
        if (!strcasecmp(t, "weekdays")) { mask |= 0x3E; continue; }
        if (!strcasecmp(t, "weekends")) { mask |= 0x41; continue; }
        int a = -1, b = -1;
        char *dash = strchr(t, '-');
        if (dash) *dash = 0;
        for (int i = 0; i < 7; i++) {
            if (!strncasecmp(t, dn[i], 3)) a = i;
            if (dash && !strncasecmp(dash + 1, dn[i], 3)) b = i;
        }
        if (a < 0 || (dash && b < 0)) return -1;
        if (!dash) b = a;
        for (int i = a;; i = (i + 1) % 7) {      /* ranges may wrap: fri-mon */
            mask |= 1 << i;
            if (i == b) break;
        }
    }
    return mask;
}

/* "<days> HH:MM-HH:MM" */
static int parse_off(const char *v)
{
    char days[64];
    int h1, m1, h2, m2;
    if (cfg.noff >= 16) return -1;
    if (sscanf(v, "%63s %d:%d-%d:%d", days, &h1, &m1, &h2, &m2) != 5) return -1;
    int mask = parse_days(days);
    if (mask <= 0 || h1 < 0 || h1 > 24 || h2 < 0 || h2 > 24 || m1 < 0 || m1 > 59 || m2 < 0 || m2 > 59) return -1;
    cfg.off[cfg.noff].days = mask;
    cfg.off[cfg.noff].from = h1 * 60 + m1;
    cfg.off[cfg.noff].to = h2 * 60 + m2;
    cfg.noff++;
    return 0;
}

static int parse_mac(const char *s, uint8_t out[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return -1;
    for (int i = 0; i < 6; i++) out[5 - i] = (uint8_t)v[i];
    return 0;
}

static void cfg_defaults(void)
{
    strcpy(cfg.host, "192.168.2.94");
    cfg.port = 3333;
    cfg.dwell = 4;
    cfg.clock_dwell = 6;
    cfg.alert_dwell = 2;
    cfg.bright = 160;
    cfg.bright_night = 8;
    cfg.night_from = 23;
    cfg.night_to = 7;
    strcpy(cfg.iface, "wlan0");
    strcpy(cfg.screens, "clock,date,air,cpu,temp,ram,rx,tx,disks,falcon,docker,uptime,wifi");
    const char *dp[] = { "/", "/var/lib/falcon", "/mnt/matrix", "/mnt/backup" };
    const char *dl[] = { "SD", "FAL", "MTX", "BAK" };
    cfg.ndisk = 4;
    for (int i = 0; i < 4; i++) {
        strcpy(cfg.disk_path[i], dp[i]);
        strcpy(cfg.disk_label[i], dl[i]);
    }
    strcpy(cfg.falcon_host, "127.0.0.1");
    cfg.falcon_port = 5080;
    strcpy(cfg.falcon_path, "/health");
    strcpy(cfg.falcon_cgroup, "/sys/fs/cgroup/system.slice/falcon.service");
    strcpy(cfg.docker_sock, "/var/run/docker.sock");
    cfg.temp_warn = 75;
    cfg.disk_warn = 90;
    cfg.ram_warn = 95;
    cfg.co2_warn = 1200;
    cfg.pm25_warn = 35;
    cfg.hist_sec = 4;
    cfg.night_off = 1;
    cfg.air_any = 1;
    cfg.air_stale = 600;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

#define CPY(dst, src) snprintf(dst, sizeof dst, "%s", src)

static void cfg_load(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "config %s not found, using defaults\n", path);
        return;
    }
    char line[512];
    int disks_reset = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if (!strcmp(k, "host")) CPY(cfg.host, v);
        else if (!strcmp(k, "port")) cfg.port = atoi(v);
        else if (!strcmp(k, "dwell")) cfg.dwell = atoi(v);
        else if (!strcmp(k, "clock_dwell")) cfg.clock_dwell = atoi(v);
        else if (!strcmp(k, "alert_dwell")) cfg.alert_dwell = atoi(v);
        else if (!strcmp(k, "bright")) cfg.bright = atoi(v);
        else if (!strcmp(k, "bright_night")) cfg.bright_night = atoi(v);
        else if (!strcmp(k, "night_from")) cfg.night_from = atoi(v);
        else if (!strcmp(k, "night_to")) cfg.night_to = atoi(v);
        else if (!strcmp(k, "iface")) CPY(cfg.iface, v);
        else if (!strcmp(k, "screens")) CPY(cfg.screens, v);
        else if (!strcmp(k, "falcon_host")) CPY(cfg.falcon_host, v);
        else if (!strcmp(k, "falcon_port")) cfg.falcon_port = atoi(v);
        else if (!strcmp(k, "falcon_path")) CPY(cfg.falcon_path, v);
        else if (!strcmp(k, "falcon_cgroup")) CPY(cfg.falcon_cgroup, v);
        else if (!strcmp(k, "docker_sock")) CPY(cfg.docker_sock, v);
        else if (!strcmp(k, "temp_warn")) cfg.temp_warn = atoi(v);
        else if (!strcmp(k, "disk_warn")) cfg.disk_warn = atoi(v);
        else if (!strcmp(k, "ram_warn")) cfg.ram_warn = atoi(v);
        else if (!strcmp(k, "hist_sec")) cfg.hist_sec = atoi(v);
        else if (!strcmp(k, "co2_warn")) cfg.co2_warn = atoi(v);
        else if (!strcmp(k, "pm25_warn")) cfg.pm25_warn = atoi(v);
        else if (!strcmp(k, "air_stale")) cfg.air_stale = atoi(v);
        else if (!strcmp(k, "clock")) {
            if (!strcmp(v, "12")) cfg.clock12 = 1;
            else if (!strcmp(v, "24")) cfg.clock12 = 0;
            else fprintf(stderr, "config: clock must be 12 or 24\n");
        } else if (!strcmp(k, "off")) {
            if (parse_off(v)) fprintf(stderr, "config: bad off '%s' (example: off = mon-fri 06:00-16:00)\n", v);
        }
        else if (!strcmp(k, "night_mode")) {
            if (!strcmp(v, "off")) cfg.night_off = 1;
            else if (!strcmp(v, "dim")) cfg.night_off = 0;
            else fprintf(stderr, "config: night_mode must be 'off' or 'dim'\n");
        } else if (!strcmp(k, "air_mac")) {
            if (!*v || !strcmp(v, "any")) cfg.air_any = 1;
            else if (parse_mac(v, cfg.air_mac) == 0) cfg.air_any = 0;
            else fprintf(stderr, "config: bad air_mac '%s'\n", v);
        }
        else if (!strcmp(k, "disk")) {           /* disk = /path:LABEL */
            if (!disks_reset) { cfg.ndisk = 0; disks_reset = 1; }
            if (cfg.ndisk >= MAXDISK) continue;
            char *c = strrchr(v, ':');
            const char *lab = "DSK";
            if (c) { *c = 0; lab = c + 1; }
            CPY(cfg.disk_path[cfg.ndisk], v);
            CPY(cfg.disk_label[cfg.ndisk], lab);
            cfg.ndisk++;
        } else fprintf(stderr, "config: unknown key '%s'\n", k);
    }
    fclose(f);
    if (cfg.dwell < 1) cfg.dwell = 1;
    if (cfg.clock_dwell < 1) cfg.clock_dwell = 1;
    if (cfg.alert_dwell < 1) cfg.alert_dwell = 1;
    if (cfg.hist_sec < 1) cfg.hist_sec = 1;
}

/* ------------------------------------------------------------------ time */

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ------------------------------------------------------------------ frame */

/* A cell with cell[i][0] == 0 is graphics (pixels in bm); otherwise it holds one
 * UTF-8 character drawn by the node. A space is never stored as text: it is an
 * empty graphics cell, so TP never needs leading/trailing spaces. */
typedef struct {
    uint8_t bm[35];
    char cell[NCELL][5];
} Frame;

static void px(Frame *f, int x, int y, int on)
{
    if (x < 0 || x >= 40 || y < 0 || y >= 7) return;
    uint8_t m = 0x80 >> (x % 8);
    if (on) f->bm[y * 5 + x / 8] |= m;
    else f->bm[y * 5 + x / 8] &= ~m;
}

static int getpx(const Frame *f, int x, int y)
{
    return (f->bm[y * 5 + x / 8] >> (7 - x % 8)) & 1;
}

static void clear_cell(Frame *f, int d)
{
    f->cell[d][0] = 0;
    for (int y = 0; y < 7; y++)
        for (int c = 0; c < 5; c++) px(f, d * 5 + c, y, 0);
}

static int u8len(unsigned char c)
{
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static int u8count(const char *s)
{
    int n = 0;
    while (*s) { s += u8len((unsigned char)*s); n++; }
    return n;
}

/* Put text into cells [col, col+width), left or right aligned, clearing the area. */
static void put_text(Frame *f, int col, int width, const char *s, int right)
{
    for (int i = col; i < col + width && i < NCELL; i++) clear_cell(f, i);
    int n = u8count(s);
    if (n > width) n = width;
    int d = right ? col + width - n : col;
    for (int i = 0; i < n && *s; i++, d++) {
        int l = u8len((unsigned char)*s);
        if (!(l == 1 && *s == ' ') && d < NCELL) {
            memcpy(f->cell[d], s, l);
            f->cell[d][l] = 0;
        }
        s += l;
    }
}

/* icons: 7 rows, 5 bits each, 0x10 = leftmost pixel */
static const uint8_t IC_CPU[7]   = { 0x0A, 0x1F, 0x11, 0x15, 0x11, 0x1F, 0x0A };
static const uint8_t IC_TEMP[7]  = { 0x04, 0x0A, 0x0A, 0x0E, 0x0E, 0x1F, 0x0E };
static const uint8_t IC_RAM[7]   = { 0x00, 0x1F, 0x15, 0x15, 0x1F, 0x15, 0x00 };
static const uint8_t IC_DOWN[7]  = { 0x04, 0x04, 0x04, 0x15, 0x0E, 0x04, 0x1F };
static const uint8_t IC_UP[7]    = { 0x04, 0x0E, 0x15, 0x04, 0x04, 0x04, 0x1F };
static const uint8_t IC_HOUR[7]  = { 0x1F, 0x11, 0x0A, 0x04, 0x0E, 0x1F, 0x1F };
static const uint8_t IC_OK[7]    = { 0x00, 0x01, 0x01, 0x02, 0x14, 0x08, 0x00 };
static const uint8_t IC_FAIL[7]  = { 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x00 };
static const uint8_t IC_ALERT[7] = { 0x1B, 0x1B, 0x1B, 0x1B, 0x1F, 0x1B, 0x1F };
static const uint8_t IC_HOUSE[7] = { 0x04, 0x0E, 0x1F, 0x11, 0x11, 0x15, 0x1F };
static const uint8_t IC_DROP[7]  = { 0x04, 0x04, 0x0A, 0x0A, 0x11, 0x11, 0x0E };

static void icon(Frame *f, int d, const uint8_t ic[7])
{
    clear_cell(f, d);
    for (int y = 0; y < 7; y++)
        for (int c = 0; c < 5; c++)
            if (ic[y] & (0x10 >> c)) px(f, d * 5 + c, y, 1);
}

/* Area sparkline over cells [d0, d0+3): n valid samples, values already 0..1. */
static void spark(Frame *f, int d0, const float *h, int n)
{
    for (int i = 0; i < 3; i++) clear_cell(f, d0 + i);
    for (int i = 0; i < HIST; i++) {
        int idx = i - (HIST - n);        /* right-align: newest sample at the right */
        if (idx < 0) continue;
        float v = h[HIST - n + idx];
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        int hgt = (int)(v * 6 + 0.5f) + 1;
        for (int y = 7 - hgt; y < 7; y++) px(f, d0 * 5 + i, y, 1);
    }
}

/* Vertical gauge with outline in one cell, frac 0..1. */
static void vgauge(Frame *f, int d, double frac)
{
    clear_cell(f, d);
    int x = d * 5;
    for (int y = 0; y < 7; y++) { px(f, x, y, 1); px(f, x + 4, y, 1); }
    for (int c = 1; c < 4; c++) { px(f, x + c, 0, 1); px(f, x + c, 6, 1); }
    int h = (int)(frac * 5 + 0.5);
    if (frac > 0 && h == 0) h = 1;
    if (h > 5) h = 5;
    for (int y = 6 - h; y < 6; y++)
        for (int c = 1; c < 4; c++) px(f, x + c, y, 1);
}

/* Signal bars: 3 bars of height 3/5/7, lit by level 0..3 (unlit bars show a dot). */
static void bars(Frame *f, int d, int level)
{
    clear_cell(f, d);
    const int hs[3] = { 3, 5, 7 };
    for (int b = 0; b < 3; b++) {
        int h = b < level ? hs[b] : 1;
        for (int y = 7 - h; y < 7; y++) px(f, d * 5 + b * 2, y, 1);
    }
}

/* ------------------------------------------------------------------ stats */

static struct {
    double cpu, ram, temp, rx, tx, uptime;
    int have_temp, have_net, have_rssi, rssi;
    double disk[MAXDISK];
    int disk_ok[MAXDISK];
    int falcon_up;            /* -1 unknown */
    long long falcon_mem;     /* bytes, -1 unknown */
    int dk_run, dk_all;       /* -1 unknown */
    float h_cpu[HIST], h_temp[HIST], h_ram[HIST], h_rx[HIST], h_tx[HIST];
    int hn;
    double acc_cpu, acc_temp, acc_ram, acc_rx, acc_tx;
    int acc_n;
    /* Qingping air sensor; *_t = monotonic ms of the last value, 0 = never */
    double air_temp, air_hum;
    int co2, pm25, pm10, air_bat, air_rssi;
    long long th_t, co2_t, pm_t;
    float h_hum[HIST], h_co2[HIST];
    int hn_hum, hn_co2;
} st = { .falcon_up = -1, .falcon_mem = -1, .dk_run = -1, .dk_all = -1 };

static long long now_ms(void);

static int air_fresh(long long t)
{
    return t && now_ms() - t < cfg.air_stale * 1000LL;
}

static int read_file(const char *p, char *buf, size_t cap)
{
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    return (int)n;
}

static void sample(void)
{
    static unsigned long long p_busy, p_total, p_rx, p_tx;
    static long long p_t;
    static int primed;
    char buf[8192];
    long long t = now_ms();

    if (read_file("/proc/stat", buf, sizeof buf) > 0) {
        unsigned long long v[8] = { 0 };
        sscanf(buf, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
        unsigned long long total = 0;
        for (int i = 0; i < 8; i++) total += v[i];
        unsigned long long busy = total - v[3] - v[4];
        if (primed && total > p_total)
            st.cpu = 100.0 * (double)(busy - p_busy) / (double)(total - p_total);
        p_busy = busy;
        p_total = total;
    }

    if (read_file("/proc/meminfo", buf, sizeof buf) > 0) {
        long long tot = 0, av = 0;
        char *p = strstr(buf, "MemTotal:");
        if (p) sscanf(p + 9, "%lld", &tot);
        p = strstr(buf, "MemAvailable:");
        if (p) sscanf(p + 13, "%lld", &av);
        if (tot > 0) st.ram = 100.0 * (double)(tot - av) / (double)tot;
    }

    if (read_file("/sys/class/thermal/thermal_zone0/temp", buf, sizeof buf) > 0) {
        st.temp = atof(buf) / 1000.0;
        st.have_temp = 1;
    }

    if (read_file("/proc/uptime", buf, sizeof buf) > 0) st.uptime = atof(buf);

    st.have_net = 0;
    if (read_file("/proc/net/dev", buf, sizeof buf) > 0) {
        char key[40];
        snprintf(key, sizeof key, "%s:", cfg.iface);
        char *p = buf;
        while ((p = strstr(p, key))) {
            if (p == buf || p[-1] == ' ' || p[-1] == '\n') break;
            p++;
        }
        if (p) {
            unsigned long long rx = 0, tx = 0, skip;
            sscanf(p + strlen(key), "%llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &rx, &skip, &skip, &skip, &skip, &skip, &skip, &skip, &tx);
            if (primed && t > p_t && rx >= p_rx && tx >= p_tx) {
                double dt = (t - p_t) / 1000.0;
                st.rx = (rx - p_rx) / dt;
                st.tx = (tx - p_tx) / dt;
            }
            p_rx = rx;
            p_tx = tx;
            st.have_net = 1;
        }
    }

    st.have_rssi = 0;
    if (read_file("/proc/net/wireless", buf, sizeof buf) > 0) {
        char *p = strstr(buf, cfg.iface);
        if (p) {
            float link, level;
            char *c = strchr(p, ':');
            if (c && sscanf(c + 1, " %*x %f %f", &link, &level) == 2) {
                st.rssi = (int)level;
                st.have_rssi = 1;
            }
        }
    }

    p_t = t;
    if (primed) {
        st.acc_cpu += st.cpu;
        st.acc_ram += st.ram;
        st.acc_temp += st.temp;
        st.acc_rx += st.rx;
        st.acc_tx += st.tx;
        st.acc_n++;
    }
    primed = 1;
}

static void push(float *h, float v)
{
    memmove(h, h + 1, (HIST - 1) * sizeof *h);
    h[HIST - 1] = v;
}

static void push_history(void)
{
    if (!st.acc_n) return;
    double n = st.acc_n;
    push(st.h_cpu, st.acc_cpu / n);
    push(st.h_ram, st.acc_ram / n);
    push(st.h_temp, st.acc_temp / n);
    push(st.h_rx, st.acc_rx / n);
    push(st.h_tx, st.acc_tx / n);
    if (st.hn < HIST) st.hn++;
    st.acc_cpu = st.acc_ram = st.acc_temp = st.acc_rx = st.acc_tx = 0;
    st.acc_n = 0;
    if (air_fresh(st.th_t)) { push(st.h_hum, st.air_hum); if (st.hn_hum < HIST) st.hn_hum++; }
    if (air_fresh(st.co2_t)) { push(st.h_co2, st.co2); if (st.hn_co2 < HIST) st.hn_co2++; }
}

/* ------------------------------------------------------------------ BLE air sensor
 *
 * Passive: we open the kernel's HCI monitor channel (what btmon uses) and look at the
 * advertising reports that the controller already delivers to BlueZ because Falcon is
 * scanning. Nothing is sent to the adapter, so Falcon is not disturbed. Needs CAP_NET_RAW.
 *
 * Qingping service data (UUID 0xFDCD): [flags][product id][MAC x6 reversed] then
 * records [type][len][value]: 0x01 temp int16/10 + hum uint16/10, 0x02 battery %,
 * 0x12 PM2.5 + PM10 uint16, 0x13 CO2 uint16. Little-endian.
 */

#define BT_AF 31            /* AF_BLUETOOTH */
#define BT_HCI 1            /* BTPROTO_HCI */
#define HCI_DEV_NONE 0xffff
#define HCI_CHANNEL_MONITOR 2
#define HCI_MON_EVENT_PKT 3

struct sockaddr_hci_ { sa_family_t family; unsigned short dev, channel; };

static int blefd = -1;

static int ble_open(void)
{
    int fd = socket(BT_AF, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BT_HCI);
    if (fd < 0) { fprintf(stderr, "air: no bluetooth socket (%s)\n", strerror(errno)); return -1; }
    struct sockaddr_hci_ a = { BT_AF, HCI_DEV_NONE, HCI_CHANNEL_MONITOR };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        fprintf(stderr, "air: cannot open HCI monitor (%s), air screens disabled\n", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static unsigned u16le(const uint8_t *p) { return p[0] | p[1] << 8; }

static void qingping(const uint8_t *d, int n, int rssi)
{
    long long t = now_ms();
    for (int i = 8; i + 2 <= n;) {
        int type = d[i], len = d[i + 1];
        const uint8_t *v = d + i + 2;
        if (i + 2 + len > n) break;
        if (type == 0x01 && len == 4) {
            st.air_temp = (int16_t)u16le(v) / 10.0;
            st.air_hum = u16le(v + 2) / 10.0;
            st.th_t = t;
        } else if (type == 0x02 && len == 1) st.air_bat = v[0];
        else if (type == 0x12 && len == 4) { st.pm25 = u16le(v); st.pm10 = u16le(v + 2); st.pm_t = t; }
        else if (type == 0x13 && len == 2) { st.co2 = u16le(v); st.co2_t = t; }
        i += 2 + len;
    }
    st.air_rssi = rssi;
}

static void ble_adv(const uint8_t *addr, const uint8_t *ad, int n, int rssi)
{
    if (!cfg.air_any && memcmp(addr, cfg.air_mac, 6)) return;
    for (int i = 0; i + 1 < n;) {
        int len = ad[i];
        if (!len || i + 1 + len > n) break;
        /* 0x16 = Service Data, 16-bit UUID 0xFDCD */
        if (ad[i + 1] == 0x16 && len >= 3 && ad[i + 2] == 0xCD && ad[i + 3] == 0xFD)
            qingping(ad + i + 4, len - 3, rssi);
        i += 1 + len;
    }
}

static void ble_packet(const uint8_t *pk, int n)
{
    if (n < 6 + 3 || u16le(pk) != HCI_MON_EVENT_PKT) return;
    const uint8_t *e = pk + 6, *end = pk + n;
    if (e[0] != 0x3E) return;                    /* LE Meta event */
    int sub = e[2];
    const uint8_t *p = e + 4;                    /* after subevent + num_reports */
    int num = e[3];
    for (int r = 0; r < num; r++) {
        if (sub == 0x02) {                       /* LE Advertising Report */
            if (p + 9 > end) return;
            int dl = p[8];
            if (p + 9 + dl + 1 > end) return;
            ble_adv(p + 2, p + 9, dl, (int8_t)p[9 + dl]);
            p += 9 + dl + 1;
        } else if (sub == 0x0D) {                /* LE Extended Advertising Report */
            if (p + 24 > end) return;
            int dl = p[23];
            if (p + 24 + dl > end) return;
            ble_adv(p + 3, p + 24, dl, (int8_t)p[13]);
            p += 24 + dl;
        } else return;
    }
}

static void ble_drain(void)
{
    uint8_t pk[1100];
    if (blefd < 0) return;
    for (;;) {
        ssize_t n = recv(blefd, pk, sizeof pk, MSG_DONTWAIT);
        if (n <= 0) {
            if (n < 0 && errno != EAGAIN && errno != EINTR) { close(blefd); blefd = -1; }
            return;
        }
        ble_packet(pk, (int)n);
    }
}

static int set_timeouts(int fd, int ms)
{
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

/* Connect with timeout; returns a blocking fd or -1. */
static int tcp_connect(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res, *ai;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(host, ps, &hints, &res)) return -1;
    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) continue;
        int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS) {
            struct pollfd p = { fd, POLLOUT, 0 };
            int err = 0;
            socklen_t l = sizeof err;
            if (poll(&p, 1, timeout_ms) == 1 && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) && !err)
                r = 0;
        }
        if (r == 0) {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* Falcon: HTTP answer (anything below 500) on the local Kestrel port = up. */
static void probe_falcon(void)
{
    char buf[256];
    int up = 0;
    int fd = tcp_connect(cfg.falcon_host, cfg.falcon_port, 1000);
    if (fd >= 0) {
        set_timeouts(fd, 1500);
        int n = snprintf(buf, sizeof buf, "GET %s HTTP/1.0\r\nHost: localhost\r\n\r\n", cfg.falcon_path);
        if (send(fd, buf, n, MSG_NOSIGNAL) == n) {
            ssize_t k = recv(fd, buf, sizeof buf - 1, 0);
            if (k >= 12) {
                buf[k] = 0;
                up = !strncmp(buf, "HTTP/1.", 7) && buf[9] >= '1' && buf[9] <= '4';
            }
        }
        close(fd);
    }
    st.falcon_up = up;

    char p[256];
    snprintf(p, sizeof p, "%s/memory.current", cfg.falcon_cgroup);
    st.falcon_mem = read_file(p, buf, sizeof buf) > 0 ? atoll(buf) : -1;
}

/* Docker: count running/all containers through the API socket. */
static void probe_docker(void)
{
    static char body[256 * 1024];
    st.dk_run = st.dk_all = -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    CPY(a.sun_path, cfg.docker_sock);
    set_timeouts(fd, 2000);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return; }
    const char *rq = "GET /containers/json?all=1 HTTP/1.0\r\nHost: docker\r\n\r\n";
    if (send(fd, rq, strlen(rq), MSG_NOSIGNAL) < 0) { close(fd); return; }
    size_t len = 0;
    ssize_t k;
    while (len < sizeof body - 1 && (k = recv(fd, body + len, sizeof body - 1 - len, 0)) > 0) len += k;
    close(fd);
    body[len] = 0;
    if (strncmp(body, "HTTP/1.", 7) || body[9] != '2') return;
    int run = 0, all = 0;
    for (char *p = body; (p = strstr(p, "\"State\":\"")); p += 9) {
        all++;
        if (!strncmp(p + 9, "running\"", 8)) run++;
    }
    st.dk_run = run;
    st.dk_all = all;
}

static void probe_disks(void)
{
    for (int i = 0; i < cfg.ndisk; i++) {
        struct statvfs v;
        st.disk_ok[i] = 0;
        if (statvfs(cfg.disk_path[i], &v) == 0 && v.f_blocks) {
            double used = (double)(v.f_blocks - v.f_bfree);
            double avail = used + (double)v.f_bavail;
            st.disk[i] = avail > 0 ? 100.0 * used / avail : 0;
            st.disk_ok[i] = 1;
        }
    }
}

/* ------------------------------------------------------------------ alerts */

static char alerts[MAXALERT][32];
static int nalerts;

static void add_alert(const char *fmt, ...)
{
    if (nalerts >= MAXALERT) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(alerts[nalerts++], sizeof alerts[0], fmt, ap);
    va_end(ap);
}

static void collect_alerts(void)
{
    nalerts = 0;
    if (st.falcon_up == 0) add_alert("FAL OFF");
    if (st.dk_all > 0 && st.dk_run < st.dk_all) add_alert("DCK %d/%d", st.dk_run, st.dk_all);
    if (st.have_temp && st.temp >= cfg.temp_warn) add_alert("CPU %d°C", (int)st.temp);
    if (st.ram >= cfg.ram_warn) add_alert("RAM %d%%", (int)st.ram);
    if (air_fresh(st.co2_t) && st.co2 >= cfg.co2_warn) add_alert("CO2 %d", st.co2);
    if (air_fresh(st.pm_t) && st.pm25 >= cfg.pm25_warn) add_alert("PM2.5 %d", st.pm25);
    for (int i = 0; i < cfg.ndisk; i++)
        if (st.disk_ok[i] && st.disk[i] >= cfg.disk_warn) add_alert("%s %d%%", cfg.disk_label[i], (int)st.disk[i]);
}

/* ------------------------------------------------------------------ screens */

enum { S_CLOCK, S_DATE, S_CPU, S_TEMP, S_RAM, S_RX, S_TX, S_DISK, S_FALCON, S_DOCKER, S_UPTIME, S_WIFI,
       S_AIRT, S_HUM, S_CO2, S_PM, S_ALERT };

/* indexed by the enum above */
static const char *screen_names[] = { "clock", "date", "cpu", "temp", "ram", "rx", "tx", "disks",
                                      "falcon", "docker", "uptime", "wifi",
                                      "air_temp", "humidity", "co2", "pm", "alert" };

typedef struct { int type, arg; } Screen;
static Screen screens[48];
static int nscreens;

static void build_screens(void)
{
    char tmp[256];
    CPY(tmp, cfg.screens);
    nscreens = 0;
    for (char *sv, *t = strtok_r(tmp, ", ", &sv); t; t = strtok_r(NULL, ", ", &sv)) {
        if (!strcmp(t, "air")) {           /* shortcut for all four air screens */
            for (int k = S_AIRT; k <= S_PM && nscreens < 48; k++) screens[nscreens++] = (Screen){ k, 0 };
            continue;
        }
        int type = -1;
        for (int i = 0; i < S_ALERT; i++)
            if (!strcmp(t, screen_names[i])) type = i;
        if (type < 0) { fprintf(stderr, "config: unknown screen '%s'\n", t); continue; }
        if (type == S_DISK) {
            for (int i = 0; i < cfg.ndisk && nscreens < 48; i++) screens[nscreens++] = (Screen){ S_DISK, i };
        } else if (nscreens < 48) screens[nscreens++] = (Screen){ type, 0 };
    }
    if (!nscreens) screens[nscreens++] = (Screen){ S_CLOCK, 0 };
}

static int screen_available(const Screen *s)
{
    switch (s->type) {
    case S_TEMP: return st.have_temp;
    case S_RX: case S_TX: return st.have_net;
    case S_DISK: return st.disk_ok[s->arg];
    case S_FALCON: return st.falcon_up >= 0;
    case S_DOCKER: return st.dk_all >= 0;
    case S_WIFI: return st.have_rssi;
    case S_AIRT: case S_HUM: return air_fresh(st.th_t);
    case S_CO2: return air_fresh(st.co2_t);
    case S_PM: return air_fresh(st.pm_t);
    default: return 1;
    }
}

static int screen_dwell(const Screen *s)
{
    if (s->type == S_CLOCK) return cfg.clock_dwell;
    if (s->type == S_DATE || s->type == S_DISK) return cfg.dwell > 3 ? 3 : cfg.dwell;
    return cfg.dwell;
}

/* 4-character rate: 999B 9.9K 999K 9.9M 999M 9.9G */
static void fmt_rate(char *o, size_t n, double b)
{
    const char *u = "BKMG";
    int i = 0;
    while (b >= 999.5 && i < 3) { b /= 1024; i++; }
    if (i > 0 && b < 9.95) snprintf(o, n, "%.1f%c", b, u[i]);
    else snprintf(o, n, "%d%c", (int)(b + 0.5), u[i]);
}

static void norm_fixed(const float *h, float *o, float lo, float hi)
{
    for (int i = 0; i < HIST; i++) o[i] = (h[i] - lo) / (hi - lo);
}

static void norm_auto(const float *h, int n, float *o, float minrange, int zero_based)
{
    float lo = 1e30f, hi = -1e30f;
    for (int i = HIST - n; i < HIST; i++) {
        if (h[i] < lo) lo = h[i];
        if (h[i] > hi) hi = h[i];
    }
    if (zero_based) lo = 0;
    if (hi - lo < minrange) {
        float c = zero_based ? minrange / 2 : (hi + lo) / 2;
        lo = c - minrange / 2;
        hi = c + minrange / 2;
    }
    norm_fixed(h, o, lo, hi);
}

static void render(const Screen *s, Frame *f, long long t, int alert_i)
{
    char b[32];
    float nh[HIST];
    memset(f, 0, sizeof *f);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);

    switch (s->type) {
    case S_CLOCK:
        /* 24h "15:48:07", 12h " 3:48 PM" (no room for seconds in 8 cells) */
        strftime(b, sizeof b, cfg.clock12 ? "%l:%M %p" : "%H:%M:%S", &tm);
        put_text(f, 0, 8, b, 0);
        break;
    case S_DATE: {
        static const char *wd[] = { "SU", "MO", "TU", "WE", "TH", "FR", "SA" };
        snprintf(b, sizeof b, "%s %02d.%02d", wd[tm.tm_wday], tm.tm_mday, tm.tm_mon + 1);
        put_text(f, 0, 8, b, 0);
        break;
    }
    case S_CPU:
        icon(f, 0, IC_CPU);
        snprintf(b, sizeof b, "%d%%", (int)(st.cpu + 0.5));
        put_text(f, 1, 4, b, 1);
        norm_fixed(st.h_cpu, nh, 0, 100);
        spark(f, 5, nh, st.hn);
        break;
    case S_TEMP:
        icon(f, 0, IC_TEMP);
        snprintf(b, sizeof b, "%d°C", (int)(st.temp + 0.5));
        put_text(f, 1, 4, b, 1);
        norm_auto(st.h_temp, st.hn, nh, 6, 0);
        spark(f, 5, nh, st.hn);
        break;
    case S_RAM:
        icon(f, 0, IC_RAM);
        snprintf(b, sizeof b, "%d%%", (int)(st.ram + 0.5));
        put_text(f, 1, 4, b, 1);
        norm_fixed(st.h_ram, nh, 0, 100);
        spark(f, 5, nh, st.hn);
        break;
    case S_RX:
    case S_TX: {
        int rx = s->type == S_RX;
        icon(f, 0, rx ? IC_DOWN : IC_UP);
        fmt_rate(b, sizeof b, rx ? st.rx : st.tx);
        put_text(f, 1, 4, b, 1);
        norm_auto(rx ? st.h_rx : st.h_tx, st.hn, nh, 2048, 1);
        spark(f, 5, nh, st.hn);
        break;
    }
    case S_DISK:
        put_text(f, 0, 3, cfg.disk_label[s->arg], 0);
        snprintf(b, sizeof b, "%d%%", (int)(st.disk[s->arg] + 0.5));
        put_text(f, 3, 4, b, 1);
        vgauge(f, 7, st.disk[s->arg] / 100.0);
        break;
    case S_FALCON:
        icon(f, 0, st.falcon_up ? IC_OK : IC_FAIL);
        /* first half of the dwell: name, second half: memory of the service */
        if (st.falcon_mem >= 0 && (t / 1000) % cfg.dwell >= (cfg.dwell + 1) / 2) {
            put_text(f, 1, 3, "FAL", 0);
            fmt_rate(b, sizeof b, (double)st.falcon_mem);
            put_text(f, 4, 4, b, 1);
        } else put_text(f, 1, 7, "FALCON", 0);
        break;
    case S_DOCKER:
        put_text(f, 0, 4, "DOCK", 0);
        snprintf(b, sizeof b, "%d/%d", st.dk_run, st.dk_all);
        put_text(f, 4, 4, b, 1);
        break;
    case S_UPTIME: {
        long u = (long)st.uptime;
        icon(f, 0, IC_HOUR);
        if (u >= 86400) snprintf(b, sizeof b, "%ldd %ldh", u / 86400, u % 86400 / 3600);
        else snprintf(b, sizeof b, "%ldh %02ldm", u / 3600, u % 3600 / 60);
        put_text(f, 1, 7, b, 0);
        break;
    }
    case S_WIFI: {
        int lvl = st.rssi >= -60 ? 3 : st.rssi >= -70 ? 2 : st.rssi >= -80 ? 1 : 0;
        bars(f, 0, lvl);
        snprintf(b, sizeof b, "%ddBm", st.rssi);
        put_text(f, 1, 7, b, 1);
        break;
    }
    case S_AIRT:
        icon(f, 0, IC_HOUSE);
        snprintf(b, sizeof b, "%.1f°C", st.air_temp);
        put_text(f, 1, 7, b, 1);
        break;
    case S_HUM:
        icon(f, 0, IC_DROP);
        snprintf(b, sizeof b, "%d%%", (int)(st.air_hum + 0.5));
        put_text(f, 1, 4, b, 1);
        norm_auto(st.h_hum, st.hn_hum, nh, 10, 0);
        spark(f, 5, nh, st.hn_hum);
        break;
    case S_CO2:
        /* CO2 + ppm + gauge from 400 (outdoor air) to 2000 ppm */
        put_text(f, 0, 3, "CO2", 0);
        snprintf(b, sizeof b, "%d", st.co2);
        put_text(f, 3, 4, b, 1);
        vgauge(f, 7, (st.co2 - 400) / 1600.0 < 0 ? 0 : (st.co2 - 400) / 1600.0);
        break;
    case S_PM:
        /* first half PM2.5, second half PM10 */
        if ((t / 1000) % cfg.dwell >= (cfg.dwell + 1) / 2) {
            put_text(f, 0, 4, "PM10", 0);
            snprintf(b, sizeof b, "%d", st.pm10);
        } else {
            put_text(f, 0, 5, "PM2.5", 0);
            snprintf(b, sizeof b, "%d", st.pm25);
        }
        put_text(f, 5, 3, b, 1);
        break;
    case S_ALERT:
        if ((t / 400) % 2) icon(f, 0, IC_ALERT);
        else clear_cell(f, 0);
        put_text(f, 1, 7, alerts[alert_i], 0);
        break;
    }
}

/* ------------------------------------------------------------------ node link */

static int nfd = -1;
static char rbuf[2048];
static int rlen;
static Frame last;
static int last_valid, cur_bright = -1, cur_pwr = -1;
static long long last_tx;
static volatile sig_atomic_t running = 1;

static void node_close(void)
{
    if (nfd >= 0) close(nfd);
    nfd = -1;
    rlen = 0;
    last_valid = 0;
    cur_bright = -1;
    cur_pwr = -1;
}

static void handle_event(const char *l)
{
    fprintf(stderr, "node: %s\n", l);
    if (!strncmp(l, "E sys boot", 10)) { last_valid = 0; cur_bright = -1; cur_pwr = -1; }
}

/* 1 = line, 0 = timeout, -1 = error */
static int read_line(char *out, int cap, int timeout_ms)
{
    for (;;) {
        char *nl = memchr(rbuf, '\n', rlen);
        if (nl) {
            int n = nl - rbuf, m = n;
            if (m > 0 && rbuf[m - 1] == '\r') m--;
            if (m >= cap) m = cap - 1;
            memcpy(out, rbuf, m);
            out[m] = 0;
            memmove(rbuf, nl + 1, rlen - n - 1);
            rlen -= n + 1;
            return 1;
        }
        if (rlen == (int)sizeof rbuf) rlen = 0;
        struct pollfd p = { nfd, POLLIN, 0 };
        int r = poll(&p, 1, timeout_ms);
        if (r < 0) { if (errno == EINTR) return 0; return -1; }
        if (r == 0) return 0;
        ssize_t k = recv(nfd, rbuf + rlen, sizeof rbuf - rlen, 0);
        if (k <= 0) return -1;
        rlen += k;
    }
}

/* Send one command, wait for its reply. 0 = OK, 1 = ERR, -1 = link lost. */
static int node_cmd(const char *fmt, ...)
{
    if (nfd < 0) return -1;
    char line[300], in[300];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0 || n > 255) return 1;
    line[n++] = '\n';
    if (send(nfd, line, n, MSG_NOSIGNAL) != n) { fprintf(stderr, "node: send failed\n"); node_close(); return -1; }
    last_tx = now_ms();
    long long deadline = last_tx + 2000;
    for (;;) {
        long long rem = deadline - now_ms();
        if (rem <= 0) { fprintf(stderr, "node: reply timeout\n"); node_close(); return -1; }
        int r = read_line(in, sizeof in, (int)rem);
        if (r < 0) { fprintf(stderr, "node: connection lost\n"); node_close(); return -1; }
        if (r == 0) continue;
        if (!strncmp(in, "E ", 2)) { handle_event(in); continue; }
        if (!strncmp(in, "OK", 2)) return 0;
        if (!strncmp(in, "ERR", 3)) {
            line[n - 1] = 0;
            fprintf(stderr, "node: '%.40s' -> %s\n", line, in);
            return 1;
        }
    }
}

static int node_connect(void)
{
    nfd = tcp_connect(cfg.host, cfg.port, 3000);
    if (nfd < 0) return -1;
    int one = 1, idle = 10, intvl = 5, cnt = 3;
    setsockopt(nfd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    setsockopt(nfd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(nfd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
    setsockopt(nfd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
    setsockopt(nfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    set_timeouts(nfd, 2000);
    rlen = 0;
    last_valid = 0;
    cur_bright = -1;
    cur_pwr = -1;
    if (node_cmd("PING") != 0) { node_close(); return -1; }
    fprintf(stderr, "node: connected to %s:%d\n", cfg.host, cfg.port);
    return 0;
}

static int gfx_mask(const Frame *f)
{
    int m = 0;
    for (int i = 0; i < NCELL; i++)
        if (!f->cell[i][0]) m |= 1 << i;
    return m;
}

static void masked_bm(const Frame *f, uint8_t o[35])
{
    Frame c = *f;
    for (int i = 0; i < NCELL; i++)
        if (c.cell[i][0]) { char k[5]; memcpy(k, c.cell[i], 5); clear_cell(&c, i); memcpy(c.cell[i], k, 5); }
    memcpy(o, c.bm, 35);
}

/* Send the text cells [a, b] (all non-space) with one TP. */
static int send_run(const Frame *f, int a, int b)
{
    char s[64] = "";
    for (int i = a; i <= b; i++) strcat(s, f->cell[i]);
    return node_cmd("TP %d 0 %s", a, s);
}

static int send_frame(const Frame *f)
{
    uint8_t na[35], la[35];
    masked_bm(f, na);
    int full = !last_valid || gfx_mask(f) != gfx_mask(&last);
    if (!full) { masked_bm(&last, la); full = memcmp(na, la, 35) != 0; }
    int rc = 0;
    if (full) {
        char hex[71];
        for (int i = 0; i < 35; i++) sprintf(hex + i * 2, "%02X", na[i]);
        rc |= node_cmd("F %s", hex);
    }
    for (int i = 0; i < NCELL && nfd >= 0;) {
        if (!f->cell[i][0]) { i++; continue; }
        int j = i;
        while (j + 1 < NCELL && f->cell[j + 1][0]) j++;
        int a = i, b = j;
        if (!full) {        /* only the changed part of the run */
            while (a <= j && !strcmp(f->cell[a], last.cell[a])) a++;
            while (b >= a && !strcmp(f->cell[b], last.cell[b])) b--;
        }
        if (a <= b) rc |= send_run(f, a, b);
        i = j + 1;
    }
    if (nfd < 0) return -1;
    last = *f;
    last_valid = rc == 0;     /* after an ERR repaint everything next time */
    return 0;
}

static int is_night(void)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int h = tm.tm_hour;
    if (cfg.night_from == cfg.night_to) return 0;
    if (cfg.night_from < cfg.night_to) return h >= cfg.night_from && h < cfg.night_to;
    return h >= cfg.night_from || h < cfg.night_to;
}

/* Inside one of the "off" windows? A window past midnight belongs to its start day. */
static int is_sched_off(void)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int m = tm.tm_hour * 60 + tm.tm_min, d = tm.tm_wday, pd = (d + 6) % 7;
    for (int i = 0; i < cfg.noff; i++) {
        int a = cfg.off[i].from, b = cfg.off[i].to, days = cfg.off[i].days;
        if (a < b) { if ((days >> d & 1) && m >= a && m < b) return 1; }
        else if (a > b) {
            if ((days >> d & 1) && m >= a) return 1;
            if ((days >> pd & 1) && m < b) return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ preview */

static void print_frame(const char *name, const Frame *f)
{
    printf("[%s]\n", name);
    for (int y = 0; y < 7; y++) {
        for (int d = 0; d < NCELL; d++) {
            if (f->cell[d][0]) {
                if (y == 3) printf("  %s  ", f->cell[d]);
                else printf("     ");
            } else
                for (int c = 0; c < 5; c++) putchar(getpx(f, d * 5 + c, y) ? '#' : '.');
            putchar(' ');
        }
        putchar('\n');
    }
}

static void preview(void)
{
    Frame f;
    sample();
    blefd = ble_open();
    for (int i = 0; i < HIST; i++) {     /* fake a short history to show sparklines */
        usleep(200000);
        ble_drain();
        sample();
        push_history();
    }
    for (int i = 0; i < 100 && blefd >= 0 && !(st.th_t && st.co2_t && st.pm_t); i++) {
        usleep(200000);                  /* wait up to 20 s for the air sensor */
        ble_drain();
    }
    if (st.th_t) printf("air: %.1f C  %.1f %%  CO2 %d  PM2.5 %d  PM10 %d  bat %d%%  rssi %d\n",
                        st.air_temp, st.air_hum, st.co2, st.pm25, st.pm10, st.air_bat, st.air_rssi);
    else printf("air: no packets from the sensor\n");
    printf("clock: %sh, off windows: %d, display now: %s\n", cfg.clock12 ? "12" : "24", cfg.noff,
           is_sched_off() ? "off (schedule)" : is_night() && cfg.night_off ? "off (night)" : "on");
    probe_disks();
    probe_falcon();
    probe_docker();
    collect_alerts();
    for (int i = 0; i < nscreens; i++) {
        int ok = screen_available(&screens[i]);
        render(&screens[i], &f, 0, 0);
        char n[48];
        snprintf(n, sizeof n, "%s%s", screen_names[screens[i].type], ok ? "" : " (skipped: no data)");
        print_frame(n, &f);
    }
    add_alert("FAL OFF");
    Screen a = { S_ALERT, 0 };
    render(&a, &f, 400, 0);
    print_frame("alert (example)", &f);
}

/* ------------------------------------------------------------------ main */

static void on_signal(int s) { (void)s; running = 0; }

int main(int argc, char **argv)
{
    int prev = 0;
    const char *conf = "/etc/vfdstat.conf";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--preview")) prev = 1;
        else conf = argv[i];
    }
    cfg_defaults();
    cfg_load(conf);
    build_screens();
    if (prev) { preview(); return 0; }

    setvbuf(stderr, NULL, _IOLBF, 0);
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    long long t = now_ms();
    long long next_sample = t, next_slow = t, next_hist = t + cfg.hist_sec * 1000LL;
    long long next_conn = t, screen_end = 0;
    int backoff = 1, cur = -1, in_alert = 0, alert_i = 0;
    char line[300];

    blefd = ble_open();
    sample();
    while (running) {
        t = now_ms();
        if (t >= next_sample) { sample(); next_sample += 1000; if (next_sample < t) next_sample = t + 1000; }
        if (t >= next_hist) { push_history(); next_hist = t + cfg.hist_sec * 1000LL; }
        if (t >= next_slow) {
            probe_disks();
            probe_falcon();
            probe_docker();
            next_slow = t + 10000;
        }
        collect_alerts();

        if (nfd < 0 && t >= next_conn) {
            if (node_connect() == 0) backoff = 1;
            else {
                fprintf(stderr, "node: connect to %s:%d failed, retry in %ds\n", cfg.host, cfg.port, backoff);
                next_conn = t + backoff * 1000LL;
                backoff = backoff < 30 ? backoff * 2 : 30;
            }
        }

        /* carousel: after every regular screen show the active alerts, if any */
        if (t >= screen_end) {
            if (!in_alert && nalerts > 0 && cur >= 0) { in_alert = 1; alert_i = 0; }
            else if (in_alert && alert_i + 1 < nalerts) alert_i++;
            else {
                in_alert = 0;
                for (int k = 0; k < nscreens; k++) {
                    cur = (cur + 1) % nscreens;
                    if (screen_available(&screens[cur])) break;
                }
            }
            screen_end = t + 1000LL * (in_alert ? cfg.alert_dwell : screen_dwell(&screens[cur]));
        }
        if (in_alert && alert_i >= nalerts) { in_alert = 0; screen_end = t; continue; }

        if (nfd >= 0) {
            int night = is_night();
            int sched = is_sched_off();
            int pwr = !(night && cfg.night_off) && !sched;
            if (pwr != cur_pwr && node_cmd("PWR %d", pwr) == 0) {
                fprintf(stderr, "display power %s\n", pwr ? "on" : sched ? "off (schedule)" : "off (night)");
                cur_pwr = pwr;
            }
            int b = night ? cfg.bright_night : cfg.bright;
            if (nfd >= 0 && b != cur_bright && node_cmd("B %d", b) == 0) cur_bright = b;
        }
        if (nfd >= 0 && cur_pwr != 0) {
            Frame f;
            Screen al = { S_ALERT, 0 };
            render(in_alert ? &al : &screens[cur], &f, t, alert_i);
            send_frame(&f);
        }
        if (nfd >= 0 && now_ms() - last_tx > 10000) node_cmd("PING");

        /* idle until the next quarter second, picking up node events and BLE packets */
        ble_drain();
        long long wake = (now_ms() / 250 + 1) * 250;
        while (running) {
            long long rem = wake - now_ms();
            if (rem <= 0) break;
            struct pollfd p[2];
            int np = 0, ni = -1, bi = -1;
            if (nfd >= 0) { p[np] = (struct pollfd){ nfd, POLLIN, 0 }; ni = np++; }
            if (blefd >= 0) { p[np] = (struct pollfd){ blefd, POLLIN, 0 }; bi = np++; }
            if (!np) { usleep(rem * 1000); break; }
            if (poll(p, np, (int)rem) <= 0) continue;
            if (bi >= 0 && p[bi].revents) ble_drain();
            if (ni >= 0 && p[ni].revents) {
                int r;
                while ((r = read_line(line, sizeof line, 0)) > 0)
                    if (!strncmp(line, "E ", 2)) handle_event(line);
                if (r < 0) { fprintf(stderr, "node: connection lost\n"); node_close(); }
            }
        }
    }

    if (nfd >= 0) {
        node_cmd("T OFFLINE");
        node_close();
    }
    return 0;
}
