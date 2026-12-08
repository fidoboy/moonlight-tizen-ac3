#include "nudge_seek_event.h"

#include <assert.h>
#include <stdio.h>

static NudgeSeekSnapshot snapshot(NudgeSeekEvent *e)
{
    NudgeSeekSnapshot s;
    nudge_seek_event_snapshot(e, &s);
    return s;
}

static void test_rejected_seek_is_not_an_event(void)
{
    NudgeSeekEvent e;
    NudgeSeekSnapshot s;
    uint64_t seq = 0;
    nudge_seek_event_init(&e);
    assert(nudge_seek_event_begin(&e, &seq));
    assert(seq != 0);
    assert(!nudge_seek_event_begin(&e, &seq));
    assert(nudge_seek_event_resolve(&e, seq, false));
    s = snapshot(&e);
    assert(s.accepted_seek_seq == 0);
    assert(!s.seek_in_flight);
    assert(!e.call_pending);
    assert(!e.callback_seen);
    assert(!nudge_seek_event_resolve(&e, seq, true));
}

static void test_async_accepted_seek(void)
{
    NudgeSeekEvent e;
    NudgeSeekSnapshot s;
    uint64_t seq = 0;
    nudge_seek_event_init(&e);
    assert(nudge_seek_event_begin(&e, &seq));
    assert(nudge_seek_event_resolve(&e, seq, true));
    s = snapshot(&e);
    assert(s.accepted_seek_seq == 1);
    assert(s.seek_in_flight);
    nudge_seek_event_callback(&e);
    s = snapshot(&e);
    assert(s.accepted_seek_seq == 1);
    assert(!s.seek_in_flight);
    nudge_seek_event_callback(&e);
    assert(snapshot(&e).accepted_seek_seq == 1);
}

static void test_synchronous_callback_then_acceptance(void)
{
    NudgeSeekEvent e;
    NudgeSeekSnapshot s;
    uint64_t seq = 0;
    nudge_seek_event_init(&e);
    assert(nudge_seek_event_begin(&e, &seq));
    nudge_seek_event_callback(&e);
    s = snapshot(&e);
    assert(s.accepted_seek_seq == 0);
    assert(s.seek_in_flight);
    assert(e.callback_seen);
    assert(nudge_seek_event_resolve(&e, seq, true));
    s = snapshot(&e);
    assert(s.accepted_seek_seq == 1);
    assert(!s.seek_in_flight);
    assert(!e.callback_seen);
}

static void test_synchronous_callback_then_rejection(void)
{
    NudgeSeekEvent e;
    NudgeSeekSnapshot s;
    uint64_t seq = 0;
    nudge_seek_event_init(&e);
    assert(nudge_seek_event_begin(&e, &seq));
    nudge_seek_event_callback(&e);
    assert(nudge_seek_event_resolve(&e, seq, false));
    s = snapshot(&e);
    assert(s.accepted_seek_seq == 0);
    assert(!s.seek_in_flight);
}

static void test_callback_before_begin_and_wrong_resolution(void)
{
    NudgeSeekEvent e;
    uint64_t seq = 0;
    nudge_seek_event_init(&e);
    nudge_seek_event_callback(&e);
    assert(nudge_seek_event_begin(&e, &seq));
    assert(!nudge_seek_event_resolve(&e, seq + 1u, true));
    assert(e.call_pending);
    assert(nudge_seek_event_resolve(&e, seq, true));
    assert(snapshot(&e).accepted_seek_seq == 1);
}

static void test_player_reset_preserves_accepted_sequence(void)
{
    NudgeSeekEvent e;
    NudgeSeekSnapshot s;
    uint64_t seq = 0;
    nudge_seek_event_init(&e);
    assert(nudge_seek_event_begin(&e, &seq));
    assert(nudge_seek_event_resolve(&e, seq, true));
    nudge_seek_event_reset_player(&e);
    s = snapshot(&e);
    assert(s.accepted_seek_seq == 1u);
    assert(s.operation_seq == 0u);
    assert(!s.seek_in_flight);
    assert(nudge_seek_event_begin(&e, &seq));
    assert(seq == 1u);
    assert(nudge_seek_event_resolve(&e, seq, true));
    assert(snapshot(&e).accepted_seek_seq == 2u);
}

int main(void)
{
    test_rejected_seek_is_not_an_event();
    test_async_accepted_seek();
    test_synchronous_callback_then_acceptance();
    test_synchronous_callback_then_rejection();
    test_callback_before_begin_and_wrong_resolution();
    test_player_reset_preserves_accepted_sequence();
    puts("nudge_seek_event_test: PASS");
    return 0;
}
