// Serial interface COM1: transparent forwarding over MQTT (see serial.h).
#include "serial.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/serial.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define REOPEN_MS   2000
#define WRITE_MS    2000

static struct {
    pthread_mutex_t lock;        // everything below
    pthread_mutex_t tx_lock;     // one transmit at a time
    pthread_t       thread;
    volatile int    stop;
    int             running;
    const gw_config_t *cfg;
    int             fd;
    uint32_t        baud;
    char            format[4];
    uint32_t        gap_ms;
    int             mode_want;                // SERIAL_MODE_* to apply, UNKNOWN = leave the firmware setting
    int             mode_now;                 // as read back from the driver
    int             modes;                    // supported modes (bits)
    struct serial_rs485 rs485_on;             // RS-485 settings seen while RS-485 was on (re-used)
    int             have_rs485_on;
    uint64_t        tx_count, rx_count, frame_count, dropped, err_base;
    uint8_t         cur[SERIAL_BUF];          // frame being received
    size_t          cur_len;
    int64_t         last_rx_ms;
    uint8_t         q[SERIAL_QUEUE][SERIAL_BUF];   // complete frames, oldest at q_head
    uint16_t        q_len[SERIAL_QUEUE];
    size_t          q_head, q_count;
} sp = { .lock = PTHREAD_MUTEX_INITIALIZER, .tx_lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1 };

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------
static const struct { long baud; speed_t code; } bauds[] = {
    { 300, B300 }, { 600, B600 }, { 1200, B1200 }, { 2400, B2400 }, { 4800, B4800 }, { 9600, B9600 },
    { 19200, B19200 }, { 38400, B38400 }, { 57600, B57600 }, { 115200, B115200 }, { 230400, B230400 },
    { 460800, B460800 }, { 921600, B921600 },
};
#define NBAUDS (sizeof(bauds) / sizeof(bauds[0]))

// What the driver of this controller accepts (probed at every open, see probe_options).
// 0 = not probed yet: then every value of the lists above is allowed.
static uint32_t opt_bauds;                      // bit i = bauds[i]
static uint16_t opt_bits;                       // bit n = n data bits (5..8)
static uint8_t  opt_parity, opt_stop;          // bit 0/1/2 = N/E/O; bit 1/2 = stop bits

int serial_valid_baud(long baud)
{
    for (size_t i = 0; i < NBAUDS; ++i)
        if (bauds[i].baud == baud)
            return (opt_bauds == 0 || (opt_bauds & (1u << i))) ? 0 : -1;
    return -1;
}

size_t serial_baud_list(long *out, size_t cap)
{
    size_t n = 0;
    for (size_t i = 0; i < NBAUDS && n < cap; ++i)
        if (opt_bauds & (1u << i))
            out[n++] = bauds[i].baud;
    return n;
}

void serial_format_options(uint16_t *bits, uint8_t *parity, uint8_t *stop)
{
    *bits = opt_bits;
    *parity = opt_parity;
    *stop = opt_stop;
}

// Which settings does the driver accept? Each one is set and read back; the original
// settings are restored afterwards (lock held, port open, before apply_termios).
static void probe_options(void)
{
    struct termios orig, t, r;
    if (tcgetattr(sp.fd, &orig) != 0)
        return;
    uint32_t b = 0;
    for (size_t i = 0; i < NBAUDS; ++i) {
        t = orig;
        cfsetispeed(&t, bauds[i].code);
        cfsetospeed(&t, bauds[i].code);
        if (tcsetattr(sp.fd, TCSANOW, &t) == 0 && tcgetattr(sp.fd, &r) == 0 && cfgetospeed(&r) == bauds[i].code)
            b |= 1u << i;
    }
    static const tcflag_t cs[] = { CS5, CS6, CS7, CS8 };
    uint16_t bits = 0;
    uint8_t par = 0, stop = 0;
    for (int n = 5; n <= 8; ++n) {
        t = orig;
        t.c_cflag = (t.c_cflag & ~CSIZE) | cs[n - 5];
        if (tcsetattr(sp.fd, TCSANOW, &t) == 0 && tcgetattr(sp.fd, &r) == 0 && (r.c_cflag & CSIZE) == cs[n - 5])
            bits |= (uint16_t)(1u << n);
    }
    static const tcflag_t pf[] = { 0, PARENB, PARENB | PARODD };      // N, E, O
    for (int i = 0; i < 3; ++i) {
        t = orig;
        t.c_cflag = (t.c_cflag & ~(PARENB | PARODD)) | pf[i];
        if (tcsetattr(sp.fd, TCSANOW, &t) == 0 && tcgetattr(sp.fd, &r) == 0 && (r.c_cflag & (PARENB | PARODD)) == pf[i])
            par |= (uint8_t)(1u << i);
    }
    for (int s = 1; s <= 2; ++s) {
        t = orig;
        t.c_cflag = (t.c_cflag & ~CSTOPB) | (s == 2 ? CSTOPB : 0);
        if (tcsetattr(sp.fd, TCSANOW, &t) == 0 && tcgetattr(sp.fd, &r) == 0 && ((r.c_cflag & CSTOPB) != 0) == (s == 2))
            stop |= (uint8_t)(1u << s);
    }
    tcsetattr(sp.fd, TCSANOW, &orig);
    opt_bauds = b;
    opt_bits = bits;
    opt_parity = par;
    opt_stop = stop;
}

// "8E1": data bits 5..8, parity N/E/O, stop bits 1/2 (and what the driver accepts)
int serial_valid_format(const char *f, size_t n)
{
    if (n != 3 || f[0] < '5' || f[0] > '8' || !strchr("NEO", f[1]) || (f[2] != '1' && f[2] != '2'))
        return -1;
    const int pi = f[1] == 'N' ? 0 : f[1] == 'E' ? 1 : 2;
    if ((opt_bits && !(opt_bits & (1u << (f[0] - '0')))) || (opt_parity && !(opt_parity & (1u << pi))) ||
        (opt_stop && !(opt_stop & (1u << (f[2] - '0')))))
        return -1;
    return 0;
}

// Apply sp.baud / sp.format to the open port (lock held).
static int apply_termios(void)
{
    if (sp.fd < 0)
        return 0;
    struct termios t;
    if (tcgetattr(sp.fd, &t) != 0)
        return -1;
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    t.c_cflag &= ~(CSIZE | PARENB | PARODD | CSTOPB | CRTSCTS);
    t.c_cflag |= (sp.format[0] == '5') ? CS5 : (sp.format[0] == '6') ? CS6 : (sp.format[0] == '7') ? CS7 : CS8;
    if (sp.format[1] != 'N')
        t.c_cflag |= PARENB | (sp.format[1] == 'O' ? PARODD : 0);
    if (sp.format[2] == '2')
        t.c_cflag |= CSTOPB;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    speed_t code = B19200;
    for (size_t i = 0; i < sizeof(bauds) / sizeof(bauds[0]); ++i)
        if (bauds[i].baud == (long)sp.baud)
            code = bauds[i].code;
    cfsetispeed(&t, code);
    cfsetospeed(&t, code);
    return tcsetattr(sp.fd, TCSANOW, &t);
}

int serial_configure(uint32_t baud, const char *fmt, uint32_t gap_ms)
{
    pthread_mutex_lock(&sp.lock);
    if (baud)
        sp.baud = baud;
    if (fmt)
        memcpy(sp.format, fmt, 3), sp.format[3] = '\0';
    if (gap_ms)
        sp.gap_ms = gap_ms;
    const int rc = apply_termios();
    pthread_mutex_unlock(&sp.lock);
    if (rc != 0)
        LOG_WARN("COM1: settings %u %s not applied: %s", (unsigned)sp.baud, sp.format, strerror(errno));
    return rc;
}

// ---------------------------------------------------------------------------
// Receive thread
// ---------------------------------------------------------------------------
static uint64_t line_errors(int fd)
{
    struct serial_icounter_struct ic;
    if (fd < 0 || ioctl(fd, TIOCGICOUNT, &ic) != 0)
        return 0;
    return (uint64_t)ic.frame + (uint64_t)ic.parity + (uint64_t)ic.overrun + (uint64_t)ic.buf_overrun;
}

int serial_parse_mode(const char *s)
{
    return !strcmp(s, "rs232") ? SERIAL_MODE_RS232 : !strcmp(s, "rs485") ? SERIAL_MODE_RS485 : -1;
}

const char *serial_mode_name(int mode)
{
    return mode == SERIAL_MODE_RS232 ? "rs232" : mode == SERIAL_MODE_RS485 ? "rs485" : "unknown";
}

// Read the RS-485 settings of the port; apply mode_want when set (lock held). Like libwserial:
// RS-485 = the driver's RS-485 mode on (SER_RS485_ENABLED, direction by RTS), RS-232 = off.
static int apply_mode(void)
{
    if (sp.fd < 0)
        return 0;
    struct serial_rs485 r;
    memset(&r, 0, sizeof(r));
    if (ioctl(sp.fd, TIOCGRS485, &r) != 0) {
        sp.mode_now = SERIAL_MODE_UNKNOWN;
        sp.modes = 0;                                     // driver without RS-485 support: cannot be set
        return sp.mode_want ? -1 : 0;
    }
    if (r.flags & SER_RS485_ENABLED) {
        sp.rs485_on = r;
        sp.have_rs485_on = 1;
    }
    int rc = 0;
    if (sp.mode_want == SERIAL_MODE_RS485 && !(r.flags & SER_RS485_ENABLED)) {
        struct serial_rs485 n = r;
        if (sp.have_rs485_on)
            n = sp.rs485_on;                              // the firmware's own RS-485 settings
        else
            n.flags = (n.flags & ~SER_RS485_RTS_AFTER_SEND) | SER_RS485_RTS_ON_SEND;
        n.flags |= SER_RS485_ENABLED;
        rc = ioctl(sp.fd, TIOCSRS485, &n);
    } else if (sp.mode_want == SERIAL_MODE_RS232 && (r.flags & SER_RS485_ENABLED)) {
        struct serial_rs485 n = r;
        n.flags &= ~SER_RS485_ENABLED;
        rc = ioctl(sp.fd, TIOCSRS485, &n);
    }
    memset(&r, 0, sizeof(r));
    if (ioctl(sp.fd, TIOCGRS485, &r) == 0)
        sp.mode_now = (r.flags & SER_RS485_ENABLED) ? SERIAL_MODE_RS485 : SERIAL_MODE_RS232;
    return rc;
}

int serial_set_mode(int mode)
{
    if (mode != SERIAL_MODE_RS232 && mode != SERIAL_MODE_RS485)
        return -1;
    pthread_mutex_lock(&sp.lock);
    if (!(sp.modes & (1 << mode)) && sp.fd >= 0) {
        pthread_mutex_unlock(&sp.lock);
        return -1;
    }
    const int old = sp.mode_want;
    sp.mode_want = mode;
    const int rc = apply_mode();
    if (rc != 0 || (sp.fd >= 0 && sp.mode_now != mode))
        sp.mode_want = old;
    const int ok = rc == 0 && (sp.fd < 0 || sp.mode_now == mode);
    pthread_mutex_unlock(&sp.lock);
    if (!ok)
        LOG_WARN("COM1: interface %s not applied: %s", serial_mode_name(mode), rc ? strerror(errno) : "driver kept the old mode");
    return ok ? 0 : -1;
}

static void open_port(void)
{
    const int fd = open(sp.cfg->serial_device, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    if (ioctl(fd, TIOCEXCL) != 0)                         // nobody else (e.g. CODESYS) at the same time
        LOG_WARN("COM1: exclusive access not set: %s", strerror(errno));
    pthread_mutex_lock(&sp.lock);
    sp.fd = fd;
    probe_options();                                      // what this controller's driver accepts
    const int rc = apply_termios();
    // supported modes: a PFC300 (aarch64) has RS-485 only (WAGO); others both, if the driver can
    struct utsname u;
    const int rs485_only = uname(&u) == 0 && strcmp(u.machine, "aarch64") == 0;
    sp.modes = (1 << SERIAL_MODE_RS485) | (rs485_only ? 0 : (1 << SERIAL_MODE_RS232));
    if (rs485_only && sp.mode_want == SERIAL_MODE_RS232)
        sp.mode_want = SERIAL_MODE_UNKNOWN;               // never switch a PFC300 to RS-232
    const int mrc = apply_mode();
    tcflush(fd, TCIOFLUSH);
    sp.err_base = line_errors(fd);
    sp.cur_len = 0;
    pthread_mutex_unlock(&sp.lock);
    if (rc != 0)
        LOG_WARN("COM1: settings not applied: %s", strerror(errno));
    if (mrc != 0)
        LOG_WARN("COM1: interface %s not applied: %s", serial_mode_name(sp.mode_want), strerror(errno));
    LOG_INFO("COM1 %s open: %s, %u %s, frame gap %u ms", sp.cfg->serial_device, serial_mode_name(sp.mode_now),
             (unsigned)sp.baud, sp.format, (unsigned)sp.gap_ms);
}

static void close_port(const char *why)
{
    pthread_mutex_lock(&sp.lock);
    if (sp.fd >= 0) {
        sp.err_base = 0;
        close(sp.fd);
        sp.fd = -1;
    }
    pthread_mutex_unlock(&sp.lock);
    LOG_WARN("COM1 closed: %s (reopening)", why);
}

// A pause of gap_ms ends the frame being received: into the queue (lock held).
// Queue full: the oldest frame is dropped.
static void end_frame(void)
{
    if (sp.cur_len == 0)
        return;
    if (sp.q_count == SERIAL_QUEUE) {
        sp.q_head = (sp.q_head + 1) % SERIAL_QUEUE;
        sp.q_count--;
        sp.dropped++;
    }
    const size_t slot = (sp.q_head + sp.q_count) % SERIAL_QUEUE;
    memcpy(sp.q[slot], sp.cur, sp.cur_len);
    sp.q_len[slot] = (uint16_t)sp.cur_len;
    sp.q_count++;
    sp.frame_count++;
    sp.cur_len = 0;
}

static void *rx_thread(void *arg)
{
    (void)arg;
    int64_t next_open = 0, warned = 0;
    uint8_t buf[256];
    while (!sp.stop) {
        if (sp.fd < 0) {
            if (now_ms() >= next_open) {
                open_port();
                next_open = now_ms() + REOPEN_MS;
                if (sp.fd < 0 && !warned) {
                    LOG_WARN("COM1: cannot open %s: %s (retrying; WBM serial owner must be None)",
                             sp.cfg->serial_device, strerror(errno));
                    warned = 1;
                }
                if (sp.fd >= 0)
                    warned = 0;
            }
            if (sp.fd < 0) {
                usleep(100 * 1000);
                continue;
            }
        }
        pthread_mutex_lock(&sp.lock);
        const int pending = sp.cur_len > 0;
        const int64_t due = sp.last_rx_ms + sp.gap_ms;
        const int fd = sp.fd;
        pthread_mutex_unlock(&sp.lock);
        int timeout = 200;
        if (pending) {
            const int64_t left = due - now_ms();
            timeout = left < 0 ? 0 : (int)left;
        }
        struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
        const int r = poll(&p, 1, timeout);
        if (r < 0 && errno != EINTR) {
            close_port(strerror(errno));
            continue;
        }
        if (r > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close_port("device error");
            continue;
        }
        if (r > 0 && (p.revents & POLLIN)) {
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0 && errno != EAGAIN && errno != EINTR) {
                close_port(strerror(errno));
                continue;
            }
            if (n > 0) {
                pthread_mutex_lock(&sp.lock);
                for (ssize_t i = 0; i < n; ++i) {
                    if (sp.cur_len == SERIAL_BUF)             // longer than the buffer: split
                        end_frame();
                    sp.cur[sp.cur_len++] = buf[i];
                }
                sp.rx_count += (uint64_t)n;
                sp.last_rx_ms = now_ms();
                pthread_mutex_unlock(&sp.lock);
            }
            continue;
        }
        pthread_mutex_lock(&sp.lock);                     // timeout: frame complete?
        if (sp.cur_len > 0 && now_ms() - sp.last_rx_ms >= (int64_t)sp.gap_ms)
            end_frame();
        pthread_mutex_unlock(&sp.lock);
    }
    return NULL;
}

int serial_start(const gw_config_t *cfg)
{
    sp.cfg = cfg;
    if (!*cfg->serial_device)
        return 0;
    sp.baud = (uint32_t)cfg->serial_baud;
    memcpy(sp.format, cfg->serial_format, 3);
    sp.format[3] = '\0';
    sp.gap_ms = (uint32_t)cfg->serial_frame_gap_ms;
    sp.mode_want = cfg->serial_mode[0] ? serial_parse_mode(cfg->serial_mode) : SERIAL_MODE_UNKNOWN;
    if (sp.mode_want < 0)
        sp.mode_want = SERIAL_MODE_UNKNOWN;
    sp.stop = 0;
    if (pthread_create(&sp.thread, NULL, rx_thread, NULL) != 0) {
        LOG_ERROR("COM1: no receive thread");
        return -1;
    }
    sp.running = 1;
    return 0;
}

void serial_stop(void)
{
    if (!sp.running)
        return;
    sp.stop = 1;
    pthread_join(sp.thread, NULL);
    sp.running = 0;
    if (sp.fd >= 0) {
        close(sp.fd);
        sp.fd = -1;
    }
}

int serial_enabled(void) { return sp.cfg && *sp.cfg->serial_device; }

void serial_snapshot(serial_snapshot_t *s)
{
    memset(s, 0, sizeof(*s));
    s->enabled = serial_enabled();
    if (!s->enabled)
        return;
    pthread_mutex_lock(&sp.lock);
    s->open = sp.fd >= 0;
    s->mode = sp.mode_now;
    s->modes = sp.modes;
    s->baud = sp.baud;
    memcpy(s->format, sp.format, sizeof(s->format));
    s->frame_gap_ms = sp.gap_ms;
    s->tx_count = sp.tx_count;
    s->rx_count = sp.rx_count;
    s->frame_count = sp.frame_count;
    s->dropped = sp.dropped;
    const uint64_t e = line_errors(sp.fd);
    s->errors = e >= sp.err_base ? e - sp.err_base : 0;
    pthread_mutex_unlock(&sp.lock);
}

size_t serial_pop_frame(uint8_t *buf)
{
    size_t n = 0;
    pthread_mutex_lock(&sp.lock);
    if (sp.q_count > 0) {
        n = sp.q_len[sp.q_head];
        memcpy(buf, sp.q[sp.q_head], n);
        sp.q_head = (sp.q_head + 1) % SERIAL_QUEUE;
        sp.q_count--;
    }
    pthread_mutex_unlock(&sp.lock);
    return n;
}

int serial_write(const uint8_t *data, size_t len)
{
    pthread_mutex_lock(&sp.tx_lock);
    pthread_mutex_lock(&sp.lock);
    const int fd = sp.fd;
    pthread_mutex_unlock(&sp.lock);
    int rc = fd < 0 ? -1 : 0;
    size_t done = 0;
    const int64_t deadline = now_ms() + WRITE_MS;
    while (rc == 0 && done < len) {
        const ssize_t w = write(fd, data + done, len - done);
        if (w > 0) {
            done += (size_t)w;
        } else if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
            const int64_t left = deadline - now_ms();
            struct pollfd p = { .fd = fd, .events = POLLOUT, .revents = 0 };
            if (left <= 0 || poll(&p, 1, (int)left) <= 0)
                rc = -1;
        } else {
            rc = -1;
        }
    }
    pthread_mutex_lock(&sp.lock);
    sp.tx_count += done;
    pthread_mutex_unlock(&sp.lock);
    pthread_mutex_unlock(&sp.tx_lock);
    return rc;
}
