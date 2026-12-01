/*
 * Astrion v2.0 — the one place frames come off the card.
 *
 * WHY THIS FILE EXISTS
 * --------------------
 * Until now every piece of networking called e1000_recv() for itself: the ARP
 * probe, the DHCP exchange, ping and DNS each had their own "spin until a frame
 * I like shows up, discard the rest" loop. That works for a kernel that only
 * ever ASKS questions, and it is why nothing noticed that Astrion never
 * ANSWERED one.
 *
 * ARP is a conversation in both directions. A router that wants to deliver a
 * packet to us has to know our MAC, and the only way it can learn one is to
 * broadcast "who has 10.0.2.15?" and be told. Its cache of that answer expires
 * — minutes, on most consumer routers — and then it asks again. A machine that
 * does not answer stops existing: the router drops what it was holding for us,
 * ping goes quiet, DNS goes quiet, and from the inside the kernel looks fine.
 *
 * That failure is invisible under QEMU's user-mode networking, which is the
 * only network this kernel had ever been on. slirp learns our MAC from the
 * frames we send it and never has to ask, so every test passed and the whole
 * missing half went unnoticed. It bites on the first real LAN, on somebody
 * else's desk, minutes in — the worst possible place to find it.
 *
 * So: one drain point, which answers what it can answer and hands the rest up.
 * Everything that used to call e1000_recv() calls net_rx() instead, and the
 * idle loop calls net_service() so ARP is answered even when nothing in the
 * kernel is waiting for a packet — which, for a desktop sitting at a prompt,
 * is all of the time.
 *
 * SINGLE-THREADED BY CONSTRUCTION. net_service() runs on task 0's main loop
 * and every net_rx() caller is a shell command, which also runs on task 0,
 * synchronously. So the two can never be inside the ring at once and there is
 * no lock here. If a network task is ever spawned, that stops being true and
 * this file is where the lock goes — said here because the absence of a lock
 * is a decision, not an oversight.
 */

#ifndef ASTRION_NET_H
#define ASTRION_NET_H

#include <stdint.h>

/* ─── our address ───
 *
 * Owned here rather than in the shell because the ARP responder needs it and
 * the shell is not the authority on what this machine is called. Zero until
 * DHCP succeeds; a kernel with no address answers no ARP, which is correct —
 * claiming 0.0.0.0 would poison every cache that heard it. */
void     net_set_lease(uint32_t ip, uint32_t mask, uint32_t router, uint32_t dns);
uint32_t net_my_ip(void);
uint32_t net_my_mask(void);
uint32_t net_my_router(void);
uint32_t net_my_dns(void);

/* Take one frame the CALLER has to deal with.
 *
 * Drop-in replacement for e1000_recv(): returns a length, or 0 when there is
 * nothing waiting. The difference is that frames this kernel can answer by
 * itself — an ARP request for our address — are answered and NOT returned, so
 * a caller waiting for its own reply is not handed somebody else's question.
 *
 * Bounded: it will not sit in the ring forever on a busy segment. A flood
 * returns 0 after a fixed number of frames and the caller's own timeout loop
 * comes straight back in. */
int  net_rx(void *out, int cap);

/* Drain the ring and answer what we can, discarding the rest. For the idle
 * loop. Cheap and silent when there is no card or no traffic. */
void net_service(void);

/* How many ARP requests we have answered. The counter is the whole point of
 * having one: "the router never asked" and "the router asked and we ignored
 * it" are the same silence from inside the machine and have nothing else in
 * common. Reported by `net`. */
uint32_t net_arp_replies(void);

/* ...and how many we could not put on the wire. A send that the card never
 * confirmed is not the same as never having been asked. */
uint32_t net_arp_reply_fails(void);

#endif /* ASTRION_NET_H */
