#ifndef N2T_TERM_INPUT_H
#define N2T_TERM_INPUT_H
#include "n2t_term.h"
#include <time.h>

/* Internal dispatch for the terminal event loop. */
enum { N2T_TERM_INPUT_BATCH = 128 };
bool n2t_term_input_paused(const n2t_term *t);
/* Borrowed, or -1 when only PTY hangup is available. */
int n2t_term_exit_fd(const n2t_term *t);

/* During continuous input, poll the PTY every batch but coalesce visible
 * changes for up to 4 ms between checks. Never delay a drained batch. */
static inline bool n2t_term_frame_due(bool full, int64_t *deadline)
{
    if (full) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t now = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
        if (!*deadline) *deadline = now + 4000000;
        if (now < *deadline) return false;
    }
    *deadline = 0;
    return true;
}

int64_t n2t_term_drag_deadline(const n2t_term *t);
int n2t_term_autoscroll(n2t_term *t, int64_t now, bool *dirty);
int64_t n2t_term_repeat_deadline(const n2t_term *t);
int n2t_term_repeat(n2t_term *t, int64_t now, bool full_batch);
void n2t_term_cancel_input(n2t_term *t);
int n2t_term_dispatch_keyboard(n2t_term *t, uint16_t op, const uint8_t *p, size_t n);
int n2t_term_dispatch_focus(n2t_term *t, bool focused, bool *dirty);
int n2t_term_dispatch_pointer(n2t_term *t, const n2t_pointer_event *e, bool *dirty);
int n2t_term_dispatch_scroll(n2t_term *t, const n2t_scroll_event *e, bool *dirty);

#endif
