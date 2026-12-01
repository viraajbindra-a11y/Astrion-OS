/*
 * Astrion v2.0 — the net service. See net.h for why it exists.
 *
 * Short on purpose. The frame arithmetic is all in include/net_frame.h, where
 * it is covered by tests/test_net.c on the host; what is left here is the
 * plumbing that cannot be tested without a card, and the less of it there is
 * the better.
 */

#include <stdint.h>
#include "net.h"
#include "e1000.h"
#include "net_frame.h"
#include "serial.h"

static uint32_t g_ip, g_mask, g_router, g_dns;
static uint32_t g_arp_replies, g_arp_fails;

/* How many frames one call will chew through before giving the CPU back.
 *
 * The ring is 32 descriptors, so this is one full lap plus a little. A caller
 * is always inside its own deadline loop and comes right back, so the only
 * thing a low bound costs is a few extra iterations of a loop that was going
 * to spin anyway — and what it buys is that a machine being flooded still
 * repaints its screen. */
#define DRAIN_MAX 48

void net_set_lease(uint32_t ip, uint32_t mask, uint32_t router, uint32_t dns)
{
    g_ip = ip;
    g_mask = mask;
    g_router = router;
    g_dns = dns;
}

uint32_t net_my_ip(void)     { return g_ip; }
uint32_t net_my_mask(void)   { return g_mask; }
uint32_t net_my_router(void) { return g_router; }
uint32_t net_my_dns(void)    { return g_dns; }

uint32_t net_arp_replies(void)      { return g_arp_replies; }
uint32_t net_arp_reply_fails(void)  { return g_arp_fails; }

/* Did we deal with this frame ourselves? 1 = consumed, do not hand it up.
 *
 * Exactly one case today. Kept as a dispatch function anyway because the next
 * thing to live here (answering a ping, so another machine can ping US) has
 * the same shape, and because the alternative is this test inlined into two
 * different loops that then drift apart. */
static int handle(const uint8_t *frame, int len)
{
    uint8_t their_mac[ETH_ALEN];
    uint32_t their_ip;

    if (!nf_arp_is_request_for(frame, len, g_ip, their_mac, &their_ip))
        return 0;

    /* 60 bytes, not 42: nf_arp_reply_build pads to the Ethernet minimum, and
     * a buffer sized to the unpadded header would be written past. */
    uint8_t out[ETH_MIN_FRAME];
    int n = nf_arp_reply_build(out, e1000_mac(), g_ip, their_mac, their_ip);

    if (e1000_send(out, (uint16_t)n)) g_arp_replies++;
    else                              g_arp_fails++;

    /* Consumed either way. A send the card refused is still not a frame any
     * caller upstream wants to see — and the counter is what says which
     * happened, which is why there are two of them. */
    return 1;
}

int net_rx(void *out, int cap)
{
    if (!out || cap <= 0) return 0;

    for (int i = 0; i < DRAIN_MAX; i++) {
        int n = e1000_recv(out, cap);
        if (n <= 0) return 0;                 /* ring empty */
        if (!handle((const uint8_t *)out, n)) return n;
        /* ...otherwise it was ours; keep looking for the caller's frame. */
    }
    return 0;
}

void net_service(void)
{
    if (!e1000_present()) return;

    /* static, not on the stack. This runs from the main loop, and a 1.5 KiB
     * frame buffer per call on a kernel stack shared with the whole desktop is
     * not worth the risk for a buffer that can perfectly well be reused —
     * there is only ever one caller. */
    static uint8_t rx[1600];

    for (int i = 0; i < DRAIN_MAX; i++) {
        int n = e1000_recv(rx, (int)sizeof rx);
        if (n <= 0) return;
        (void)handle(rx, n);
        /* Anything we did not answer is DISCARDED, and that is the right
         * answer rather than a shortcut. Nothing in the kernel is waiting on
         * a frame right now — if something were, it would be inside its own
         * net_rx() loop and this function would not be running. Holding on to
         * it would mean a queue, an owner and a staleness policy, none of
         * which has a user yet. */
    }
}
