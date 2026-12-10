/* main.c - MA034 softmodem daemon
 *
 * Ties the libv90modem data pump (third_party/libv90modem) to a pseudo
 * terminal and an 8 kHz 16-bit linear sample source. The kernel module
 * (apple_usb_modem.ko) provides the command/status channel and, once its
 * isochronous audio plumbing is added, the samples; today the daemon runs
 * against a raw S16_LE 8000 Hz mono stream on stdin/stdout or silence.
 *
 * The pump runs in the originating role: ATD creates a v90m modem and the
 * negotiation starts immediately (dialling itself - DTMF synthesis and the
 * MA034 off-hook command - is still the missing command-channel piece).
 *
 * Usage: softmodem [-a null|raw] [-P ptyfile]
 *   -a null   silence in, samples dropped (default)
 *   -a raw    S16_LE 8000 Hz mono on stdin, samples to stdout
 *   -P file   write the pty slave path to file
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#include <v90modem.h>

#include "at.h"

#define BLOCK_SAMPLES 80    /* 10 ms at 8000 Hz */
#define BLOCK_BYTES (2 * BLOCK_SAMPLES)

struct audio {
    bool null_mode;
    int rxfd;
    int txfd;
};

struct softmodem {
    struct at at;
    struct audio audio;
    int pty;                    /* master */
    char pty_name[128];
    const char *pty_file;       /* -P: write the slave path here */

    v90m_t *modem;
    v90m_async_t *async;
    bool online;                /* data mode (CONNECTed and not escaped) */
    bool connected;
    bool dead;                  /* V90M_EV_ENDED seen; reap after the block */
    int connect_bps;

    char pending_out[1024];     /* bytes still to write to the pty */
    size_t pending_len;

    time_t last_data;           /* escape sequence timing */
    unsigned esc;
    time_t esc_time;
};

static void pty_write(struct softmodem *s, const char *buf, size_t n)
{
    if (s->pending_len + n > sizeof(s->pending_out))
        n = sizeof(s->pending_out) - s->pending_len;
    memcpy(s->pending_out + s->pending_len, buf, n);
    s->pending_len += n;
}

static void at_output(void *user, const char *buf, size_t n)
{
    pty_write(user, buf, n);
}

static void pump_event(void *user, v90m_event ev)
{
    struct softmodem *s = user;

    switch (ev) {
    case V90M_EV_CONNECTED:
        if (!s->connected) {
            v90m_state st;

            v90m_get_state(s->modem, &st);
            s->connect_bps = st.rx_bps > 0 ? st.rx_bps : st.tx_bps;
            s->connected = true;
            s->online = true;
            at_send_result(&s->at, AT_RC_CONNECT, s->connect_bps);
        }
        break;
    case V90M_EV_RATES:
        if (s->connected && s->modem) {
            v90m_state st;

            v90m_get_state(s->modem, &st);
            s->connect_bps = st.rx_bps > 0 ? st.rx_bps : st.tx_bps;
        }
        break;
    case V90M_EV_ENDED:
        s->dead = true;
        break;
    default:
        break;
    }
}

static void modem_destroy(struct softmodem *s)
{
    if (s->modem) {
        v90m_destroy(s->modem);
        s->modem = NULL;
    }
    if (s->async) {
        v90m_async_destroy(s->async);
        s->async = NULL;
    }
    s->connected = false;
    s->online = false;
    s->dead = false;
    s->esc = 0;
}

static void modem_start(struct softmodem *s)
{
    v90m_cfg cfg;
    int err;

    modem_destroy(s);

    s->async = v90m_async_create(&err);
    if (!s->async) {
        fprintf(stderr, "v90m_async_create: error %d\n", err);
        at_send_result(&s->at, AT_RC_ERROR, 0);
        return;
    }

    v90m_cfg_default(&cfg);
    cfg.role = V90M_ROLE_ORIGINATE;
    cfg.modulations |= V90M_MOD_V92;
    cfg.getbit = v90m_async_getbit;
    cfg.putbit = v90m_async_putbit;
    cfg.on_event = pump_event;
    cfg.user = s;

    s->modem = v90m_create(&cfg, &err);
    if (!s->modem) {
        fprintf(stderr, "v90m_create: error %d\n", err);
        v90m_async_destroy(s->async);
        s->async = NULL;
        at_send_result(&s->at, AT_RC_ERROR, 0);
        return;
    }

    fprintf(stderr, "off hook, calling %s\n", s->at.dial);
}

static void at_action(struct softmodem *s, enum at_action act)
{
    switch (act) {
    case AT_ACT_DIAL:
        if (!s->at.dial_voice)
            modem_start(s);
        break;
    case AT_ACT_ANSWER:
        /* answering needs the ring events from the command channel */
        fprintf(stderr, "answer: not supported yet\n");
        at_send_result(&s->at, AT_RC_ERROR, 0);
        break;
    case AT_ACT_HANGUP:
        if (s->modem) {
            modem_destroy(s);
            at_send_result(&s->at, AT_RC_NO_CARRIER, 0);
        }
        break;
    case AT_ACT_DATA_MODE:
        if (s->connected)
            s->online = true;
        else
            at_send_result(&s->at, AT_RC_NO_CARRIER, 0);
        break;
    case AT_ACT_RESET:
        modem_destroy(s);
        if (s->connected)
            at_send_result(&s->at, AT_RC_NO_CARRIER, 0);
        at_init(&s->at, at_output, s);
        at_send_result(&s->at, AT_RC_OK, 0);
        break;
    default:
        break;
    }
}

static void dte_char(struct softmodem *s, char c)
{
    time_t now = time(NULL);

    if (s->online) {
        /* the escape sequence: three '+' apart from other traffic */
        if (c == '+') {
            if (s->esc == 0) {
                if (now - s->last_data >= 1) {
                    s->esc = 1;
                    s->esc_time = now;
                }
            } else if (s->esc < 3 && now - s->esc_time <= 1) {
                s->esc++;
            } else {
                s->esc = 0;
            }
            if (s->esc == 3) {
                s->esc = 0;
                s->online = false;
                fprintf(stderr, "returning to command mode\n");
            }
        } else {
            s->esc = 0;
            s->last_data = now;
            v90m_async_write(s->async, (const uint8_t *)&c, 1);
        }
        return;
    }

    at_input(&s->at, c);
    at_action(s, s->at.pending);
}

static int audio_read(struct softmodem *s, int16_t *buf, size_t n)
{
    ssize_t r;

    if (s->audio.null_mode) {
        memset(buf, 0, n * sizeof(*buf));
        return 0;
    }

    r = read(s->audio.rxfd, buf, n * sizeof(*buf));
    if (r == (ssize_t)(n * sizeof(*buf)))
        return 0;
    return r == 0 ? -2 : -1;
}

static void audio_write(struct softmodem *s, const int16_t *buf, size_t n)
{
    if (!s->audio.null_mode) {
        ssize_t r = write(s->audio.txfd, buf, n * sizeof(*buf));
        (void)r;
    }
}

/* one 10 ms block through the pump; -1 when the sample source is gone */
static int pump_block(struct softmodem *s)
{
    int16_t rx[BLOCK_SAMPLES], tx[BLOCK_SAMPLES];
    uint8_t buf[512];
    size_t n;

    if (audio_read(s, rx, BLOCK_SAMPLES) < 0) {
        if (s->modem)
            modem_destroy(s);
        if (s->connected)
            at_send_result(&s->at, AT_RC_NO_CARRIER, 0);
        return -1;
    }

    if (s->modem && !s->dead)
        v90m_process_linear(s->modem, rx, tx, BLOCK_SAMPLES);
    else
        memset(tx, 0, sizeof(tx));

    if (s->dead && s->modem) {
        modem_destroy(s);
        at_send_result(&s->at, AT_RC_NO_CARRIER, 0);
    }

    audio_write(s, tx, BLOCK_SAMPLES);

    if (s->async) {
        n = v90m_async_read(s->async, buf, sizeof(buf));
        if (n)
            pty_write(s, (const char *)buf, n);
    }

    return 0;
}

static void pty_flush(struct softmodem *s)
{
    size_t off = 0;

    while (off < s->pending_len) {
        ssize_t w = write(s->pty, s->pending_out + off, s->pending_len - off);

        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            return;
        }
        off += (size_t)w;
    }

    memmove(s->pending_out, s->pending_out + off, s->pending_len - off);
    s->pending_len -= off;
}

int main(int argc, char **argv)
{
    struct softmodem s;
    int opt;

    memset(&s, 0, sizeof(s));
    s.audio.null_mode = true;
    s.audio.rxfd = STDIN_FILENO;
    s.audio.txfd = STDOUT_FILENO;
    s.pty = -1;
    s.last_data = time(NULL);

    signal(SIGPIPE, SIG_IGN);

    while ((opt = getopt(argc, argv, "a:P:h")) != -1) {
        switch (opt) {
        case 'a':
            if (!strcmp(optarg, "null"))
                s.audio.null_mode = true;
            else if (!strcmp(optarg, "raw"))
                s.audio.null_mode = false;
            else {
                fprintf(stderr, "unknown audio mode: %s\n", optarg);
                return 1;
            }
            break;
        case 'P':
            s.pty_file = optarg;
            break;
        default:
            fprintf(stderr, "usage: %s [-a null|raw] [-P ptyfile]\n",
                    argv[0]);
            return 1;
        }
    }

    s.pty = posix_openpt(O_RDWR | O_NOCTTY);
    if (s.pty < 0 || grantpt(s.pty) < 0 || unlockpt(s.pty) < 0) {
        perror("pty");
        return 1;
    }
    fcntl(s.pty, F_SETFL, fcntl(s.pty, F_GETFL) | O_NONBLOCK);
    if (ptsname_r(s.pty, s.pty_name, sizeof(s.pty_name)) != 0) {
        perror("ptsname");
        return 1;
    }
    fprintf(stderr, "pty: %s\n", s.pty_name);

    if (s.pty_file) {
        FILE *f = fopen(s.pty_file, "w");

        if (!f || fprintf(f, "%s\n", s.pty_name) < 0 || fclose(f) < 0)
            perror(s.pty_file);
    }

    at_init(&s.at, at_output, &s);

    for (;;) {
        fd_set rfds, wfds;
        struct timeval tv;
        int nfds, ret;

        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_SET(s.pty, &rfds);
        nfds = s.pty;
        if (!s.audio.null_mode) {
            FD_SET(s.audio.rxfd, &rfds);
            if (s.audio.rxfd > nfds)
                nfds = s.audio.rxfd;
        }
        if (s.pending_len) {
            FD_SET(s.pty, &wfds);
        }

        if (s.audio.null_mode) {
            tv.tv_sec = 0;
            tv.tv_usec = 10000;
            ret = select(nfds + 1, &rfds, &wfds, NULL, &tv);
        } else {
            ret = select(nfds + 1, &rfds, &wfds, NULL, NULL);
        }
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            perror("select");
            break;
        }

        if (FD_ISSET(s.pty, &wfds))
            pty_flush(&s);

        if (FD_ISSET(s.audio.rxfd, &rfds)) {
            if (pump_block(&s) < 0)
                break;
        }

        if (FD_ISSET(s.pty, &rfds)) {
            char buf[256];
            ssize_t n = read(s.pty, buf, sizeof(buf));

            if (n > 0) {
                ssize_t i;

                for (i = 0; i < n; i++)
                    dte_char(&s, buf[i]);
            } else if (n == 0) {
                break;  /* DTE closed the pty */
            }
        }

        if (s.audio.null_mode) {
            if (pump_block(&s) < 0)
                break;
        }
    }

    modem_destroy(&s);
    close(s.pty);
    return 0;
}
