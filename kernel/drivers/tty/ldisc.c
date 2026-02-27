#include "drivers/tty/ldisc.h"
#include <drivers/keyboard.h>
#include <drivers/tty/tty.h>
#include <errno.h>
#include <util/bits.h>
#include <util/debug.h>
#include <util/string.h>
#include <proc/sched.h>   /* <-- add this if not already present */

#define ldisc_to_tty(ldisc) CONTAINER_OF((ldisc), tty_t, tty_ldisc)

/* Helper: increment index in circular buffer */
static inline size_t ldisc_inc(size_t idx)
{
    return (idx + 1) % LDISC_BUFFER_SIZE;
}

/* Helper: circular distance from a to b (exclusive of a, inclusive path length semantics) */
static inline size_t ldisc_dist(size_t a, size_t b)
{
    return (b + LDISC_BUFFER_SIZE - a) % LDISC_BUFFER_SIZE;
}

/* Helper: used bytes in buffer */
static inline size_t ldisc_used(const ldisc_t *ld)
{
    if (ld->ldisc_full)
        return LDISC_BUFFER_SIZE;
    return ldisc_dist(ld->ldisc_tail, ld->ldisc_head);
}

/* Helper: free bytes in buffer */
static inline size_t ldisc_free(const ldisc_t *ld)
{
    return LDISC_BUFFER_SIZE - ldisc_used(ld);
}

/* Helper: whether cooked region has any data */
static inline int ldisc_has_cooked_data(const ldisc_t *ld)
{
    /* Cooked runs [tail, cooked). If tail != cooked, there is cooked data.
       If tail == cooked, cooked is empty (regardless of raw). */
    return ld->ldisc_tail != ld->ldisc_cooked;
}

void ldisc_init(ldisc_t *ldisc)
{
    KASSERT(ldisc);

    ldisc->ldisc_cooked = 0;
    ldisc->ldisc_tail = 0;
    ldisc->ldisc_head = 0;
    ldisc->ldisc_full = 0;

    sched_queue_init(&ldisc->ldisc_read_queue);
    memset(ldisc->ldisc_buffer, 0, sizeof(ldisc->ldisc_buffer));
}

long ldisc_wait_read(ldisc_t *ldisc)
{
    KASSERT(ldisc);

    /* Sleep while there is no cooked data to read AND buffer is not full.
       If buffer is full, we must let reader drain it to avoid deadlock. */
    while (!ldisc_has_cooked_data(ldisc) && !ldisc->ldisc_full)
    {
        long ret = sched_cancellable_sleep_on(&ldisc->ldisc_read_queue);
        if (ret == -EINTR)
            return ret;
    }
    return 0;
}

size_t ldisc_read(ldisc_t *ldisc, char *buf, size_t count)
{
    KASSERT(ldisc);
    KASSERT(buf);

    size_t nread = 0;

    /* Only read from cooked region: [tail, cooked) */
    while (nread < count && ldisc->ldisc_tail != ldisc->ldisc_cooked)
    {
        char ch = ldisc->ldisc_buffer[ldisc->ldisc_tail];
        ldisc->ldisc_tail = ldisc_inc(ldisc->ldisc_tail);
        ldisc->ldisc_full = 0; /* removing any byte makes it not full */

        if (ch == EOT)
        {
            /* Do not include EOT in output. Stop immediately. */
            nread = nread; /* no-op, clarity */
            break;
        }

        buf[nread++] = ch;

        if (ch == '\n')
        {
            /* Stop after newline (newline is included). */
            break;
        }
    }

    /* If we have consumed all cooked data, move cooked pointer along to tail.
       This keeps invariants clean: raw starts at cooked. */
    if (ldisc->ldisc_tail == ldisc->ldisc_cooked)
    {
        ldisc->ldisc_cooked = ldisc->ldisc_tail;
    }

    return nread;
}

void ldisc_key_pressed(ldisc_t *ldisc, char c)
{
    KASSERT(ldisc);

    tty_t *tty = ldisc_to_tty(ldisc);
    vterminal_t *vt = &tty->tty_vterminal;

    /* Backspace handling: only affects raw region [cooked, head). */
    if ((uint8_t)c == BS)
    {
        if (ldisc->ldisc_head != ldisc->ldisc_cooked || ldisc->ldisc_full)
        {
            /* Move head back by 1 (circular) */
            ldisc->ldisc_head =
                (ldisc->ldisc_head + LDISC_BUFFER_SIZE - 1) % LDISC_BUFFER_SIZE;
            ldisc->ldisc_full = 0;
            /* Echo backspace */
            vterminal_write(vt, "\b", 1);
        }
        return;
    }

    /* ETX (Ctrl-C): discard raw input, transform into cooked blank line. */
    if ((uint8_t)c == ETX)
    {
        /* Discard raw by moving head back to cooked */
        ldisc->ldisc_head = ldisc->ldisc_cooked;
        ldisc->ldisc_full = 0;

        /* We need to make it a cooked blank line: insert '\n' if possible */
        if (!ldisc->ldisc_full)
        {
            /* Always allow newline insertion if there is at least 1 free byte */
            if (ldisc_free(ldisc) >= 1)
            {
                ldisc->ldisc_buffer[ldisc->ldisc_head] = '\n';
                ldisc->ldisc_head = ldisc_inc(ldisc->ldisc_head);
                if (ldisc->ldisc_head == ldisc->ldisc_tail)
                    ldisc->ldisc_full = 1;

                ldisc->ldisc_cooked = ldisc->ldisc_head;
                sched_broadcast_on(&ldisc->ldisc_read_queue);

                /* Echo "^C" and newline */
                vterminal_write(vt, "^C", 2);
                vterminal_write(vt, "\n", 1);
            }
            else
            {
                /* No space even for newline: just echo "^C\n" */
                vterminal_write(vt, "^C", 2);
                vterminal_write(vt, "\n", 1);
            }
        }
        return;
    }

    /* If buffer is full, ignore all incoming characters (except backspace/ETX handled above). */
    if (ldisc->ldisc_full)
    {
        return;
    }

    /* EOT (Ctrl-D): insert EOT, cook, wake reader, do NOT echo '\n'. */
    if ((uint8_t)c == EOT)
    {
        if (ldisc_free(ldisc) >= 1)
        {
            ldisc->ldisc_buffer[ldisc->ldisc_head] = EOT;
            ldisc->ldisc_head = ldisc_inc(ldisc->ldisc_head);
            if (ldisc->ldisc_head == ldisc->ldisc_tail)
                ldisc->ldisc_full = 1;

            ldisc->ldisc_cooked = ldisc->ldisc_head;
            sched_broadcast_on(&ldisc->ldisc_read_queue);
        }
        return;
    }

    /* Newline: always try to accept newline if there is space (at least 1 byte). */
    if (c == '\n')
    {
        if (ldisc_free(ldisc) >= 1)
        {
            ldisc->ldisc_buffer[ldisc->ldisc_head] = '\n';
            ldisc->ldisc_head = ldisc_inc(ldisc->ldisc_head);
            if (ldisc->ldisc_head == ldisc->ldisc_tail)
                ldisc->ldisc_full = 1;

            ldisc->ldisc_cooked = ldisc->ldisc_head;
            sched_broadcast_on(&ldisc->ldisc_read_queue);

            /* Must echo newline via vterminal_write */
            vterminal_write(vt, "\n", 1);
        }
        return;
    }

    /* For normal characters, enforce "leave 1 byte for future newline" policy.
       If only 1 free byte remains, ignore non-newline chars. */
    if (ldisc_free(ldisc) <= 1)
    {
        return;
    }

    /* Insert normal character into raw portion */
    ldisc->ldisc_buffer[ldisc->ldisc_head] = c;
    ldisc->ldisc_head = ldisc_inc(ldisc->ldisc_head);
    if (ldisc->ldisc_head == ldisc->ldisc_tail)
        ldisc->ldisc_full = 1;

    /* Fallback echo path */
    vterminal_key_pressed(vt);
}

size_t ldisc_get_current_line_raw(ldisc_t *ldisc, char *s)
{
    KASSERT(ldisc);
    KASSERT(s);

    size_t n = 0;
    size_t i = ldisc->ldisc_cooked;

    /* Copy raw region [cooked, head) */
    while (i != ldisc->ldisc_head)
    {
        s[n++] = ldisc->ldisc_buffer[i];
        i = ldisc_inc(i);

        /* Safety: never copy more than buffer size */
        if (n >= LDISC_BUFFER_SIZE)
            break;
    }
    return n;
}