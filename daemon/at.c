/* at.c - AT command interpreter for the MA034 softmodem daemon
 *
 * A practical subset of the classical AT command set: dialling, hang up,
 * answer, echo/verbose/quiet switches, S-register storage, identification
 * and the repeat command. Anything recognised but not implemented is
 * accepted with OK; anything unknown answers ERROR.
 */

#include "at.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void at_write(struct at *at, const char *s)
{
    if (at->write)
        at->write(at->write_user, s, strlen(s));
}

static void at_write_ch(struct at *at, char c)
{
    if (at->write)
        at->write(at->write_user, &c, 1);
}

void at_init(struct at *at, at_write_fn write, void *write_user)
{
    memset(at, 0, sizeof(*at));
    at->echo = true;
    at->verbose = true;
    at->write = write;
    at->write_user = write_user;
}

static void at_result(struct at *at, const char *text, const char *num)
{
    if (at->quiet)
        return;

    if (at->verbose) {
        at_write(at, "\r\n");
        at_write(at, text);
        at_write(at, "\r\n");
    } else {
        at_write(at, "\r");
        if (num)
            at_write(at, num);
        else if (!strcmp(text, "OK"))
            at_write(at, "0");
        else if (!strcmp(text, "CONNECT"))
            at_write(at, "1");
        else if (!strcmp(text, "RING"))
            at_write(at, "2");
        else if (!strcmp(text, "NO CARRIER"))
            at_write(at, "3");
        else if (!strcmp(text, "ERROR"))
            at_write(at, "4");
        else if (!strcmp(text, "NO DIALTONE"))
            at_write(at, "6");
        else if (!strcmp(text, "BUSY"))
            at_write(at, "7");
        else if (!strcmp(text, "NO ANSWER"))
            at_write(at, "8");
        at_write(at, "\r\n");
    }
}

void at_send_result(struct at *at, enum at_rc rc, int rate)
{
    char buf[32];

    switch (rc) {
    case AT_RC_OK:
        at_result(at, "OK", NULL);
        break;
    case AT_RC_CONNECT:
        snprintf(buf, sizeof(buf), "CONNECT %d", rate);
        at_result(at, buf, NULL);
        break;
    case AT_RC_RING:
        at_result(at, "RING", NULL);
        break;
    case AT_RC_NO_CARRIER:
        at_result(at, "NO CARRIER", NULL);
        break;
    case AT_RC_ERROR:
        at_result(at, "ERROR", NULL);
        break;
    case AT_RC_NO_DIALTONE:
        at_result(at, "NO DIALTONE", NULL);
        break;
    case AT_RC_BUSY:
        at_result(at, "BUSY", NULL);
        break;
    case AT_RC_NO_ANSWER:
        at_result(at, "NO ANSWER", NULL);
        break;
    }
}

static void at_dial(struct at *at, const char *s)
{
    size_t n = 0;

    at->dial_voice = false;

    for (; *s && n + 1 < sizeof(at->dial); s++) {
        if (isdigit((unsigned char)*s) || *s == '*' || *s == '#' ||
            *s == '+')
            at->dial[n++] = *s;
        else if (*s == ';')
            at->dial_voice = true;
        /* modifiers: T P @ W ! , are accepted and ignored */
    }
    at->dial[n] = '\0';
    at->pending = AT_ACT_DIAL;
}

/* one completed command line, without the leading AT */
static void at_command(struct at *at, const char *p)
{
    at->pending = AT_ACT_NONE;

    while (*p) {
        char c = (char)toupper((unsigned char)*p);
        long val;
        char *end;

        switch (c) {
        case 'D':
            at_dial(at, p + 1);
            return;
        case 'A':
            at->pending = AT_ACT_ANSWER;
            p++;
            break;
        case 'H':
            at->pending = AT_ACT_HANGUP;
            p++;
            break;
        case 'O':
            at->pending = AT_ACT_DATA_MODE;
            p++;
            break;
        case 'Z':
            at->pending = AT_ACT_RESET;
            p++;
            break;
        case 'E':
            at->echo = p[1] == '0' ? false : true;
            if (p[1] == '0' || p[1] == '1')
                p++;
            p++;
            break;
        case 'V':
            at->verbose = p[1] == '0' ? false : true;
            if (p[1] == '0' || p[1] == '1')
                p++;
            p++;
            break;
        case 'Q':
            at->quiet = p[1] == '0' ? false : true;
            if (p[1] == '0' || p[1] == '1')
                p++;
            p++;
            break;
        case 'M':   /* speaker: accepted, nothing to control yet */
        case 'L':
        case 'X':
            p++;
            if (isdigit((unsigned char)*p))
                p++;
            break;
        case 'I':   /* identification */
            if (isdigit((unsigned char)p[1])) {
                if (p[1] == '0')
                    at_write(at, "\r\nsoftmodem 0.1\r\n");
                else if (p[1] == '1')
                    at_write(at, "\r\napple-usb-modem softmodem\r\n");
                else if (p[1] == '3')
                    at_write(at, "\r\nV.90,V.34,V.32bis,V.22bis,V.22,V.21\r\n");
                p += 2;
            } else {
                p++;
            }
            break;
        case 'S':   /* S register read or write */
            val = strtol(p + 1, &end, 10);
            if (end == p + 1 || val < 0 || val > 15) {
                at_send_result(at, AT_RC_ERROR, 0);
                return;
            }
            p = end;
            if (*p == '=') {
                val = strtol(p + 1, &end, 10);
                if (end == p + 1 || val < 0 || val > 255) {
                    at_send_result(at, AT_RC_ERROR, 0);
                    return;
                }
                at->s[val] = (unsigned char)val;
                p = end;
            } else if (*p == '?') {
                char buf[8];
                snprintf(buf, sizeof(buf), "\r\n%u\r\n", at->s[val]);
                at_write(at, buf);
                p++;
            }
            break;
        case '&':
            if (p[1] == 'F') {
                at->pending = AT_ACT_RESET;
                p += 2;
            } else if (p[1] == 'C' || p[1] == 'D' || p[1] == 'K') {
                p += 2;
                if (isdigit((unsigned char)*p))
                    p++;
            } else {
                at_send_result(at, AT_RC_ERROR, 0);
                return;
            }
            break;
        case '\\':  /* MNP qualifiers: accepted and ignored */
        case '%':
            p++;
            if (isdigit((unsigned char)*p))
                p++;
            break;
        default:
            at_send_result(at, AT_RC_ERROR, 0);
            return;
        }
    }

    /* the commands that lead to a later result of their own (DIAL, ANSWER,
     * DATA_MODE) stay silent here; the modem body reports CONNECT, ERROR
     * or NO CARRIER */
    if (at->pending == AT_ACT_NONE || at->pending == AT_ACT_HANGUP)
        at_send_result(at, AT_RC_OK, 0);
}

void at_input(struct at *at, char c)
{
    if (at->echo)
        at_write_ch(at, c);

    if (c != '\r' && c != '\n') {
        if (at->len == 0 && c == '/') {
            /* A/: repeat the last command */
            memcpy(at->cmd, at->last, sizeof(at->cmd));
            at_command(at, at->cmd);
            return;
        }
        if (at->len + 1 < sizeof(at->cmd))
            at->cmd[at->len++] = (char)toupper((unsigned char)c);
        return;
    }

    at->cmd[at->len] = '\0';
    at->len = 0;

    if (at->cmd[0] == 'A' && at->cmd[1] == 'T') {
        memcpy(at->last, at->cmd, sizeof(at->last));
        at_command(at, at->cmd + 2);
    } else if (at->cmd[0] == 'A' && at->cmd[1] == '/') {
        memcpy(at->last, at->cmd, sizeof(at->last));
        at_command(at, at->cmd + 2);
    } else if (at->cmd[0] != '\0') {
        at_send_result(at, AT_RC_ERROR, 0);
    }
}
