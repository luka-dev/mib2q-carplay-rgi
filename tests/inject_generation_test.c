/* hook_framework.h inject_note_link / inject_unlink: a frame queued before the
 * stock message's own Send stays valid; an Identify boundary or a new link
 * session never lets an old frame through. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "framework/hook_framework.h"

int main(void) {
    injection_ctx_t inj;
    uint32_t queued;
    memset(&inj, 0, sizeof(inj));
    inject_note_link(&inj, 1);
    queued = inj.generation;               /* StartListUpdates queued from Encode(0x4154) */
    inject_note_link(&inj, 1);             /* ...then stock Send(0x4154) and more traffic */
    inject_note_link(&inj, 1);
    assert(inj.generation == queued);      /* worker still sends it */
    inject_note_link(&inj, 2);             /* new link session */
    assert(inj.generation != queued);
    queued = inj.generation;
    inject_unlink(&inj);                   /* Identify start */
    assert(!inj.linked && !inj.valid);
    inject_note_link(&inj, 2);             /* same session number after re-Identify */
    assert(inj.generation != queued);

    /* Post-auth SendIAP2 rc=13 bounded retry policy (Issue #179). */
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 0, 5, 0, 0) == 50L);
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 1, 5, 0, 0) == 100L);
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 2, 5, 0, 0) == 150L);
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 3, 5, 0, 0) == 250L);
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 4, 5, 0, 0) == 0L);
    /* Non-13 errors (e.g. rc=30 disconnect) never retry. */
    assert(inject_not_ready_retry_delay_ms(30, 0, 5, 0, 0) == 0L);
    assert(inject_not_ready_retry_delay_ms(0, 0, 5, 0, 0) == 0L);
    /* Mid-session teardown: once this generation already succeeded or hit rc=30, stop retrying rc=13. */
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 0, 5, 5, 0) == 0L);
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 0, 5, 0, 5) == 0L);
    /* A newer generation starts fresh even if an older generation had ok/err. */
    assert(inject_not_ready_retry_delay_ms(INJECT_CINEMO_RC_NOT_READY, 0, 6, 5, 5) == 50L);

    puts("inject_generation_test: PASS");
    return 0;
}
