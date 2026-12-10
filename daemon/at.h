/* at.h - AT command interpreter for the MA034 softmodem daemon */

#ifndef AT_H
#define AT_H

#include <stdbool.h>
#include <stddef.h>

#define AT_MAX_CMD 128
#define AT_MAX_DIAL 64

/* actions the AT layer hands to the modem body; at most one is pending
 * after a command line */
enum at_action {
    AT_ACT_NONE = 0,
    AT_ACT_DIAL,        /* go off hook and call at->dial (at->dial_voice: a
                         * ';' terminated number: stay in command mode) */
    AT_ACT_ANSWER,
    AT_ACT_HANGUP,      /* on hook */
    AT_ACT_DATA_MODE,   /* ATO: return to data mode */
    AT_ACT_RESET,       /* ATZ / AT&F: on hook and restore defaults */
};

/* result codes, delivered through at_send_result */
enum at_rc {
    AT_RC_OK = 0,
    AT_RC_CONNECT,      /* with the bit rate in the argument */
    AT_RC_RING,
    AT_RC_NO_CARRIER,
    AT_RC_ERROR,
    AT_RC_NO_DIALTONE,
    AT_RC_BUSY,
    AT_RC_NO_ANSWER,
};

typedef void (*at_write_fn)(void *user, const char *s, size_t n);

struct at {
    /* configuration, changed by the commands themselves */
    bool echo;          /* E */
    bool verbose;       /* V */
    bool quiet;         /* Q */
    unsigned char s[16];

    /* set by ATD, read by the modem body */
    char dial[AT_MAX_DIAL];
    bool dial_voice;

    at_write_fn write;
    void *write_user;

    char cmd[AT_MAX_CMD];
    size_t len;
    char last[AT_MAX_CMD];
    enum at_action pending;
};

void at_init(struct at *at, at_write_fn write, void *write_user);

/* feed one character from the DTE; echoes when E is on and completes a
 * command line on CR (leaving the pending action in at->pending) */
void at_input(struct at *at, char c);

/* report a result code to the DTE (CONNECT takes a bit rate) */
void at_send_result(struct at *at, enum at_rc rc, int rate);

#endif
