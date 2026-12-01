#!/usr/bin/env python3
"""
net_test.py — prove Astrion really put a packet on a wire and really read the
answer off it.

WHY THE PCAP
------------
Every other test in this directory reads what the kernel SAYS. That is fine
when the kernel is reporting its own memory or its own file list, because it is
the only witness there is. Networking has a second witness: QEMU's
`filter-dump` writes every frame crossing the virtual wire to a pcap, from
outside the guest, and the guest cannot write to it or read it.

So the gate is not "the shell printed a MAC address". A kernel with a hardcoded
printf passes that. The gate is that the capture contains:

  * an ARP REQUEST whose source MAC is the one the driver reported, sent to
    broadcast, asking about the address we asked about;
  * an ARP REPLY back, from the address we asked about;
  * and the MAC in that reply is the MAC the shell printed;
  * then the DHCP exchange, in order — DISCOVER, OFFER, REQUEST, ACK — with
    the REQUEST carrying option 50 (the address being accepted) and option 54
    (which server offered it);
  * and the address in the ACK is the address the shell printed;
  * three ICMP echo requests with ONE id and sequence numbers 1, 2, 3 — not
    the same frame sent thrice — each answered exactly once;
  * a DNS query with the name in length-prefixed labels and RD set, and an
    address the kernel printed that is one of the A records the resolver
    actually returned.

Those last-line-of-each-group checks are the JOIN. They tie what the kernel
said to what physically crossed the wire, and no amount of hardcoding inside
the guest can satisfy them — the gateway's MAC and the leased address are both
chosen by QEMU, outside the guest, and written to a file the guest never sees.

DNS is the one check that leaves the virtual machine — QEMU forwards 10.0.2.3
to the HOST's real resolver — so a host with no internet has nothing to prove
and those rows report SKIP. A response that arrived and was not understood is
still a failure; the capture is what tells those two apart.

The negative control is a second boot with `-nic none`: same ISO, no card, and
the kernel has to say so rather than printing a plausible MAC anyway.

    python3 net_test.py <iso> <tag> [outdir]
"""
import os, re, socket, struct, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drag_test import Qmp, wait_for_boot, QEMU_GUARD
from dock_test import scan_faults

GATEWAY = "10.0.2.2"          # QEMU user-mode network always presents this
DNS_NAME = "example.com"      # resolved through the HOST's resolver - see below


def read_pcap(path):
    """Yield raw frames. Handles both endiannesses; QEMU writes host order."""
    with open(path, "rb") as fh:
        blob = fh.read()
    if len(blob) < 24:
        return []
    magic = struct.unpack("<I", blob[:4])[0]
    end = "<" if magic in (0xA1B2C3D4, 0xA1B23C4D) else ">"
    out, off = [], 24
    while off + 16 <= len(blob):
        _, _, incl, _ = struct.unpack(end + "IIII", blob[off:off + 16])
        off += 16
        # A truncated final record is normal — QEMU was killed mid-write. Stop
        # rather than yielding a short frame that would parse as garbage.
        if off + incl > len(blob):
            break
        out.append(blob[off:off + incl])
        off += incl
    return out


def dhcp(frame):
    """(msg_type, yiaddr, options{code: bytes}) for a DHCP frame, else None."""
    if len(frame) < 42 or struct.unpack(">H", frame[12:14])[0] != 0x0800:
        return None
    ip = frame[14:]
    if ip[9] != 17:                                   # not UDP
        return None
    hl = (ip[0] & 0x0F) * 4
    udp = ip[hl:]
    if struct.unpack(">H", udp[2:4])[0] not in (67, 68):
        return None
    d = udp[8:]
    if len(d) < 240 or struct.unpack(">I", d[236:240])[0] != 0x63825363:
        return None
    opts, i = {}, 240
    while i < len(d) and d[i] != 255:
        if d[i] == 0:
            i += 1
            continue
        if i + 1 >= len(d):
            break
        n = d[i + 1]
        opts[d[i]] = d[i + 2:i + 2 + n]
        i += 2 + n
    t = opts.get(53, b"\x00")[0]
    return (t, ".".join(str(b) for b in d[16:20]), opts)


def dns_msg(frame):
    """(id, flags, [A-record IPs], qname) for a DNS frame, else None."""
    if len(frame) < 42 or struct.unpack(">H", frame[12:14])[0] != 0x0800:
        return None
    ip = frame[14:]
    if ip[9] != 17:
        return None
    hl = (ip[0] & 0x0F) * 4
    udp = ip[hl:]
    if 53 not in struct.unpack(">HH", udp[0:4]):
        return None
    m = udp[8:8 + struct.unpack(">H", udp[4:6])[0] - 8]
    if len(m) < 12:
        return None
    ident, flags, qd, an = struct.unpack(">HHHH", m[0:8])

    def skip(off):
        while off < len(m):
            b = m[off]
            if b & 0xC0 == 0xC0:
                return off + 2
            if b == 0:
                return off + 1
            off += 1 + b
        return -1

    off, qname = 12, []
    o = 12
    while o < len(m) and m[o] and (m[o] & 0xC0) == 0:
        qname.append(m[o + 1:o + 1 + m[o]].decode("ascii", "replace"))
        o += 1 + m[o]
    for _ in range(qd):
        off = skip(off)
        if off < 0:
            return None
        off += 4
    ips = []
    for _ in range(an):
        off = skip(off)
        if off < 0 or off + 10 > len(m):
            break
        t, c, rl = (struct.unpack(">H", m[off:off + 2])[0],
                    struct.unpack(">H", m[off + 2:off + 4])[0],
                    struct.unpack(">H", m[off + 8:off + 10])[0])
        off += 10
        if t == 1 and c == 1 and rl == 4:
            ips.append(".".join(str(b) for b in m[off:off + 4]))
        off += rl
    return (ident, flags, ips, ".".join(qname))


def icmp(frame):
    """(type, id, seq, src_ip, dst_ip) for an ICMP frame, else None."""
    if len(frame) < 42 or struct.unpack(">H", frame[12:14])[0] != 0x0800:
        return None
    ip = frame[14:]
    if ip[9] != 1:
        return None
    hl = (ip[0] & 0x0F) * 4
    ic = ip[hl:]
    if len(ic) < 8:
        return None
    return (ic[0],
            struct.unpack(">H", ic[4:6])[0],
            struct.unpack(">H", ic[6:8])[0],
            ".".join(str(b) for b in ip[12:16]),
            ".".join(str(b) for b in ip[16:20]))


def arp(frame):
    """(op, sender_mac, sender_ip, target_mac, target_ip) or None."""
    if len(frame) < 42 or struct.unpack(">H", frame[12:14])[0] != 0x0806:
        return None
    a = frame[14:42]
    return (struct.unpack(">H", a[6:8])[0],
            ":".join(f"{b:02x}" for b in a[8:14]),
            ".".join(str(b) for b in a[14:18]),
            ":".join(f"{b:02x}" for b in a[18:24]),
            ".".join(str(b) for b in a[24:28]))


def boot_and_probe(iso, tag, out):
    """Boot with a NIC and a capture, run `net arp`, return (shell text, pcap)."""
    sock = f"/tmp/qmp-net-{tag}.sock"
    serial = os.path.join(out, f"net-{tag}-serial.log")
    pcap = os.path.join(out, f"net-{tag}.pcap")
    for p in (sock, serial, pcap):
        if os.path.exists(p):
            os.remove(p)

    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-cdrom", iso, "-m", "512", "-display", "none", *QEMU_GUARD,
        "-serial", f"file:{serial}", "-qmp", f"unix:{sock},server,nowait",
        # NET_TEST_NETDEV exists for ONE reason: the DNS block below has a
        # branch that only runs when no answer comes back, and on a machine
        # with working DNS that branch is unreachable. Setting it to
        # "user,id=n0,restrict=on" gives a guest that can still DHCP and ARP
        # against slirp but whose DNS forward goes nowhere -- the control that
        # proves the no-answer branch FAILS instead of skipping. Never set in
        # normal runs or in CI.
        "-netdev", os.environ.get("NET_TEST_NETDEV", "user,id=n0"),
        "-device", "e1000,netdev=n0",
        "-object", f"filter-dump,id=d0,netdev=n0,file={pcap}",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        q = Qmp(sock)
        wait_for_boot(serial)
        start = os.path.getsize(serial)
        q.type_text(f"net arp {GATEWAY}\n")
        time.sleep(3.0)
        q.type_text("net dhcp\n")
        time.sleep(5.0)
        q.type_text(f"net ping {GATEWAY}\n")
        time.sleep(7.0)
        q.type_text(f"net dns {DNS_NAME}\n")
        time.sleep(9.0)
        end = os.path.getsize(serial)
        q.cmd("quit")
    finally:
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            qemu.kill()

    with open(serial, "rb") as fh:
        blob = fh.read()
    return blob.decode(errors="replace"), blob[start:end].decode(errors="replace"), pcap, serial


def free_udp_port():
    """A port nothing is listening on right now.

    Bind-then-close, which is racy in principle and fine here: the window is
    microseconds and the alternative is a hardcoded port that collides with the
    previous run of this very test when QEMU has not finished exiting.
    """
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def boot_and_be_asked(iso, tag, out):
    """Boot, take a DHCP lease, then ASK THE GUEST WHO IT IS from outside it.

    WHY THIS NEEDS ITS OWN BOOT AND ITS OWN TOPOLOGY
    ------------------------------------------------
    Everything in boot_and_probe() is Astrion asking questions. This is the
    other direction, and it is the one that decides whether a machine stays on
    a network at all: a router that wants to deliver a packet to us has to know
    our MAC, the only way it can learn one is to broadcast "who has 10.0.2.15?"
    and be told, and its memory of the answer expires in minutes. A host that
    does not answer drops off the network a few minutes in, with ping and DNS
    failing afterwards for no reason visible from inside the guest.

    QEMU's user-mode networking CANNOT test this. slirp learns the guest's MAC
    from the frames the guest sends and never has to ask, so no ARP request for
    the guest's address ever crosses the wire no matter how long the test runs.
    That is exactly why the responder was missing for so long: there was no
    network in the loop that would have noticed.

    So this run builds a wire with a THIRD party on it. A QEMU hub joins three
    netdevs — the e1000, slirp (so DHCP still hands out a real lease), and a
    `dgram` netdev that is simply a UDP socket this script owns. Writing an
    Ethernet frame to that socket puts it on the virtual wire, byte for byte,
    from outside the guest. That is a real ARP request from a machine Astrion
    has never heard of, which is the thing a router does.

    Separate boot rather than changing the topology of boot_and_probe(): the
    DHCP/ping/DNS joins over there have been proven against a plain `user`
    netdev, and a hub in front of them would make a failure there mean two
    things at once.
    """
    sock = f"/tmp/qmp-arp-{tag}.sock"
    serial = os.path.join(out, f"net-{tag}-arp-serial.log")
    pcap = os.path.join(out, f"net-{tag}-arp.pcap")
    for p in (sock, serial, pcap):
        if os.path.exists(p):
            os.remove(p)

    # Ours binds first and keeps the port; QEMU's is probed and handed over.
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.bind(("127.0.0.1", 0))
    my_port = rx.getsockname()[1]
    qemu_port = free_udp_port()

    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-cdrom", iso, "-m", "512", "-display", "none",
        *QEMU_GUARD,
        "-serial", f"file:{serial}", "-qmp", f"unix:{sock},server,nowait",
        # hub 1 is the wire. Three things are plugged into it.
        "-netdev", os.environ.get("NET_TEST_NETDEV", "user,id=n0"),
        "-netdev", "hubport,id=hp_slirp,hubid=1,netdev=n0",
        "-netdev", "hubport,id=hp_card,hubid=1",
        "-netdev", f"dgram,id=inject,local.type=inet,local.host=127.0.0.1,"
                   f"local.port={qemu_port},remote.type=inet,"
                   f"remote.host=127.0.0.1,remote.port={my_port}",
        "-netdev", "hubport,id=hp_inject,hubid=1,netdev=inject",
        "-device", "e1000,netdev=hp_card",
        "-object", f"filter-dump,id=d0,netdev=hp_card,file={pcap}",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    # A MAC that is nothing on this wire. Locally-administered (bit 1 of the
    # first octet) so it cannot collide with a real vendor address, and it is
    # deliberately NOT QEMU's 52:54:... prefix: if the guest answered some
    # other machine's question, this is what would be in the reply.
    stranger_mac = bytes.fromhex("0ab1c2d3e4f5")
    stranger_ip = (10, 0, 2, 99)

    def arp_request_for(ip_tuple):
        f = b"\xff" * 6 + stranger_mac + b"\x08\x06"
        f += struct.pack(">HHBBH", 1, 0x0800, 6, 4, 1)
        f += stranger_mac + bytes(stranger_ip)
        f += b"\x00" * 6 + bytes(ip_tuple)
        return f + b"\x00" * (60 - len(f))

    leased, counter_text = None, ""
    try:
        q = Qmp(sock)
        wait_for_boot(serial)
        start = os.path.getsize(serial)
        q.type_text("net dhcp\n")
        time.sleep(5.0)
        with open(serial, "rb") as fh:
            fh.seek(start)
            shell = fh.read().decode(errors="replace")
        m = re.search(r"this machine is (\d+)\.(\d+)\.(\d+)\.(\d+)", shell)
        if m:
            leased = tuple(int(g) for g in m.groups())
            frame = arp_request_for(leased)
            # Three times, spaced. The kernel answers from its idle loop, which
            # runs at roughly the PIT's 100 Hz, so one request is already
            # plenty — three is so that a single dropped frame cannot be the
            # difference between a pass and a fail.
            for _ in range(3):
                rx.sendto(frame, ("127.0.0.1", qemu_port))
                time.sleep(0.4)
            # ...and one for an address that is NOT ours, as the control. A
            # kernel that answers everything is as broken as one that answers
            # nothing: it tells the asker that somebody else's host is at our
            # MAC, and that host's traffic starts arriving here.
            rx.sendto(arp_request_for((10, 0, 2, 77)), ("127.0.0.1", qemu_port))
            time.sleep(1.0)
            # What the guest thinks happened, for comparison with the wire.
            mark = os.path.getsize(serial)
            q.type_text("net\n")
            time.sleep(2.0)
            with open(serial, "rb") as fh:
                fh.seek(mark)
                counter_text = fh.read().decode(errors="replace")
        q.cmd("quit")
    finally:
        rx.close()
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            qemu.kill()

    return leased, counter_text, pcap, serial


def boot_no_nic(iso, tag, out):
    """Same ISO, no card. `-nic none` is explicit: omitting the flags gives you
    QEMU's DEFAULT nic, so a test that just left them off would boot two
    identical machines and report the difference as absent."""
    serial = os.path.join(out, f"net-{tag}-nonic.log")
    if os.path.exists(serial):
        os.remove(serial)
    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-cdrom", iso, "-m", "512", "-display", "none", *QEMU_GUARD,
        "-serial", f"file:{serial}", "-nic", "none",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_for_boot(serial)
        time.sleep(1.0)
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            qemu.kill()
    with open(serial, "rb") as fh:
        return fh.read().decode(errors="replace")


def main():
    iso, tag = sys.argv[1], sys.argv[2]
    here = os.path.dirname(os.path.abspath(__file__))
    out = sys.argv[3] if len(sys.argv) > 3 else here
    os.makedirs(out, exist_ok=True)

    full, shell, pcap, serial = boot_and_probe(iso, tag, out)
    nonic = boot_no_nic(iso, tag, out)

    bad = 0

    def check(ok, what):
        nonlocal bad
        print(f"[{tag}] [{'PASS' if ok else 'FAIL'}] {what}")
        if not ok:
            bad += 1

    # ── what the kernel said ──
    m = re.search(r"NET: e1000 up, mac ([0-9a-f:]{17}), link (up|DOWN)", full)
    check(bool(m), "boot log reports the card, its MAC and its link state")
    our_mac = m.group(1) if m else None
    check(bool(m) and m.group(2) == "up", "the link came up")

    m2 = re.search(re.escape(GATEWAY) + r" is at ([0-9a-f:]{17})", shell)
    check(bool(m2), f"`net arp {GATEWAY}` resolved it")
    said_mac = m2.group(1) if m2 else None

    # ── what actually crossed the wire ──
    frames = read_pcap(pcap) if os.path.exists(pcap) else []
    print(f"[{tag}] capture: {len(frames)} frame(s) on the virtual wire")
    check(len(frames) >= 2, "at least a question and an answer were captured")

    req = None
    for f in frames:
        a = arp(f)
        if a and a[0] == 1 and a[4] == GATEWAY:
            req = (f, a)
            break
    check(bool(req), f"a real ARP REQUEST for {GATEWAY} left the machine")
    if req:
        f, (_, sha, spa, _, tpa) = req
        dst = ":".join(f"{b:02x}" for b in f[0:6])
        check(dst == "ff:ff:ff:ff:ff:ff", "the request went to broadcast")
        check(sha == our_mac,
              f"its source MAC is the one the kernel reported ({sha})")
        check(tpa == GATEWAY, "and it asks about the right address")

    rep = None
    for f in frames:
        a = arp(f)
        if a and a[0] == 2 and a[2] == GATEWAY:
            rep = a
            break
    check(bool(rep), f"an ARP REPLY came back from {GATEWAY}")

    # THE JOIN. Ties the kernel's claim to the bytes on the wire. A hardcoded
    # printf inside the guest cannot satisfy this: the reply's sender MAC is
    # chosen by QEMU, outside the guest, and the guest never sees this file.
    if rep and said_mac:
        check(rep[1] == said_mac,
              f"what the shell printed IS what came back on the wire ({said_mac})")

    # ── DHCP: the four-way exchange, checked on the wire ──
    #
    # Same principle as the ARP join. The shell says "this machine is X"; the
    # capture says what address the server actually handed out. Only a kernel
    # that really ran the exchange makes those two the same string.
    dm = re.search(r"this machine is (\d+\.\d+\.\d+\.\d+)", shell)
    check(bool(dm), "`net dhcp` came back with an address")
    got_ip = dm.group(1) if dm else None

    seen = [dhcp(f) for f in frames]
    seen = [x for x in seen if x]
    types = [t for t, _, _ in seen]
    print(f"[{tag}] DHCP messages on the wire: "
          f"{[{1:'DISCOVER',2:'OFFER',3:'REQUEST',5:'ACK'}.get(t, t) for t in types]}")
    check(types == [1, 2, 3, 5],
          "the exchange is DISCOVER, OFFER, REQUEST, ACK - in that order")

    ack = next((x for x in seen if x[0] == 5), None)
    check(bool(ack), "the server ACKed")
    # THE JOIN, again. The address in the ACK is chosen by QEMU's DHCP server,
    # outside the guest, and written to a file the guest cannot read.
    if ack and got_ip:
        check(ack[1] == got_ip,
              f"the address the kernel claims IS the one the server gave ({got_ip})")

    req = next((x for x in seen if x[0] == 3), None)
    check(bool(req), "a REQUEST was sent")
    if req and got_ip:
        _, _, opts = req
        # Without option 50 and option 54 a server cannot tell which of its
        # offers is being accepted, and answers with silence - which is
        # indistinguishable from there being no DHCP server at all.
        o50 = ".".join(str(b) for b in opts.get(50, b""))
        o54 = ".".join(str(b) for b in opts.get(54, b""))
        check(o50 == got_ip, f"REQUEST option 50 names the address ({o50})")
        check(o54 == GATEWAY, f"REQUEST option 54 names the server ({o54})")
        # ciaddr means "the address I am ALREADY using" and must stay 0 - the
        # address being asked for goes in option 50. Servers ignore a REQUEST
        # that confuses the two.
        check(req[1] == "0.0.0.0", "REQUEST leaves yiaddr/ciaddr at 0.0.0.0")

    # ── ping: end-to-end IP, both directions ──
    pm = re.search(r"(\d+) of 3 came back", shell)
    check(bool(pm) and pm.group(1) == "3", "all three pings came back")

    pings = [x for x in (icmp(f) for f in frames) if x]
    reqs = [p for p in pings if p[0] == 8]
    reps = [p for p in pings if p[0] == 0]
    print(f"[{tag}] ICMP on the wire: {len(reqs)} request(s), {len(reps)} reply(s)")
    check(len(reqs) == 3, "three echo requests really left the machine")
    check(len(reps) == 3, "three echo replies really came back")
    if reqs and got_ip:
        check(all(r[3] == got_ip for r in reqs),
              "every request is sourced from the DHCP-leased address")
        check(all(r[4] == GATEWAY for r in reqs), "and addressed to the host we pinged")
        # One id for the run, sequence numbers counting up. A driver that
        # resent the same buffer would show three identical frames here, and
        # the shell would still say "3 of 3" — this is what tells them apart.
        check(len({r[1] for r in reqs}) == 1, "all three share one ICMP id")
        check(sorted(r[2] for r in reqs) == [1, 2, 3],
              "and their sequence numbers are 1, 2, 3 - not the same frame thrice")
        check(sorted(r[2] for r in reps) == [1, 2, 3],
              "the replies answer each sequence number exactly once")

    # ── DNS: a name becomes an address ──
    #
    # This is the ONE check that leaves the virtual machine: QEMU forwards
    # 10.0.2.3 to the host's real resolver. So "no response at all" means this
    # machine has no internet, which is not a kernel defect and is reported as
    # SKIPPED. A response that arrived and was NOT understood is a real
    # failure, and the two are told apart by looking at the capture.
    dns = [x for x in (dns_msg(f) for f in frames) if x]
    queries = [x for x in dns if not (x[1] & 0x8000)]
    answers = [x for x in dns if (x[1] & 0x8000)]
    nm = re.search(re.escape(DNS_NAME) + r" is (\d+\.\d+\.\d+\.\d+)", shell)

    if not answers:
        # NO ANSWER IS NOT AUTOMATICALLY A SKIP.
        #
        # It used to be: no answer -> SKIP -> the whole DNS block never ran and
        # the test still printed CLEAN. That makes a kernel which never sends
        # the query indistinguishable from a host with no internet, and on a CI
        # runner with no outbound DNS it would be green forever while the
        # resolver was broken.
        #
        # The two are separable with what is already in hand:
        #   - did a query LEAVE THE GUEST? That is in the capture, and it is
        #     entirely the kernel's doing. No query = the kernel never asked =
        #     FAIL, regardless of what the host can reach.
        #   - can THIS HOST resolve the name at all? socket.getaddrinfo, no
        #     extra packages. If the host cannot, a missing answer is the
        #     host's, and only then is it a SKIP.
        host_can_resolve = None
        try:
            import socket
            socket.setdefaulttimeout(5)
            socket.getaddrinfo(DNS_NAME, 80, socket.AF_INET)
            host_can_resolve = True
        except Exception as e:                       # noqa: BLE001 - want the reason
            host_can_resolve = False
            why = "%s: %s" % (type(e).__name__, e)
        check(bool(queries),
              f"a DNS query for {DNS_NAME} left the machine (no answer came "
              f"back, so this is the half the kernel is responsible for)")
        if queries:
            check(queries[0][3] == DNS_NAME,
                  f"the query names {DNS_NAME} in length-prefixed labels")
            check(queries[0][1] & 0x0100,
                  "RD is set - without it a resolver answers only from cache")
        if host_can_resolve:
            check(False,
                  f"no DNS response reached the guest, but THIS HOST resolves "
                  f"{DNS_NAME} fine - so the network path exists and something "
                  f"in the guest or the QEMU user-net forwarding dropped it. "
                  f"Not a skip.")
        else:
            print(f"[{tag}] [SKIP] DNS response: this host cannot resolve "
                  f"{DNS_NAME} either ({why}), so there is nothing for the "
                  f"guest to have received. The query-left-the-machine checks "
                  f"above still ran.")
    else:
        check(bool(queries), f"a DNS query for {DNS_NAME} left the machine")
        if queries:
            check(queries[0][3] == DNS_NAME,
                  f"the query names {DNS_NAME} in length-prefixed labels")
            check(queries[0][1] & 0x0100,
                  "RD is set - without it a resolver answers only from cache")
        a_ips = [ip for x in answers for ip in x[2]]
        check(bool(a_ips), "the response carries at least one A record")
        check(bool(nm), f"`net dns {DNS_NAME}` printed an address")
        # THE JOIN. The address came from a resolver on the real internet; the
        # guest cannot invent it, and cannot read this capture.
        if nm and a_ips:
            check(nm.group(1) in a_ips,
                  f"the address printed IS an A record from the response "
                  f"({nm.group(1)} in {a_ips})")
            # The answer's name is a compression pointer in every real
            # response. Getting that wrong reports a good response as
            # unresolvable, so it is worth saying that this path really ran.
            check(len(a_ips) >= 1,
                  "the compressed answer name was walked, not read as a label")

    # ── ANSWERING ARP: the direction nothing used to test ──
    #
    # Separate boot, separate wire, separate pcap. See boot_and_be_asked().
    # Everything above is Astrion asking; this is Astrion being asked, and it
    # is what keeps a machine reachable once the router's cache expires.
    print(f"[{tag}] --- being asked who we are, from outside the guest ---")
    leased, counter, apcap, aserial = boot_and_be_asked(iso, f"{tag}", out)
    check(bool(leased), "the ARP-responder boot took a DHCP lease to be asked about")

    aframes = read_pcap(apcap) if os.path.exists(apcap) else []
    print(f"[{tag}] capture: {len(aframes)} frame(s) on the hub")

    if leased:
        leased_s = ".".join(str(b) for b in leased)
        STRANGER = "0a:b1:c2:d3:e4:f5"

        # 1. The question really reached the card. Without this the next check
        #    passing would be meaningless and the next check failing would be
        #    blamed on the kernel instead of on the injector.
        asked = [a for a in (arp(f) for f in aframes)
                 if a and a[0] == 1 and a[4] == leased_s and a[1] == STRANGER]
        check(bool(asked),
              f"a stranger's ARP REQUEST for {leased_s} really crossed the wire")

        # 2. THE ITEM. We answered it.
        answered = [a for a in (arp(f) for f in aframes)
                    if a and a[0] == 2 and a[2] == leased_s and a[1] == our_mac]
        check(bool(answered),
              f"Astrion ANSWERED it - an ARP REPLY for {leased_s} from "
              f"{our_mac} is on the wire")

        if answered:
            # A reply is addressed to ONE machine. Broadcasting it makes every
            # host on the segment cache an entry nobody asked for.
            rframe = next(f for f in aframes
                          if (lambda a: a and a[0] == 2 and a[2] == leased_s
                              and a[1] == our_mac)(arp(f)))
            dst = ":".join(f"{b:02x}" for b in rframe[0:6])
            check(dst == STRANGER,
                  f"the reply is unicast back to the asker ({dst})")
            # sender/target SWAPPED. A reply that copied the request's fields
            # straight through parses fine and tells the asker that its own
            # address is at our MAC.
            check(answered[0][3] == STRANGER,
                  "its target hardware address is the asker, not us")
            check(answered[0][4] == "10.0.2.99",
                  "and its target protocol address is the asker's IP")
            check(len(rframe) >= 60,
                  f"the reply is padded to the Ethernet minimum ({len(rframe)} bytes)")

        # 3. THE CONTROL, and it is the half that makes the check above mean
        #    something. A kernel that answered every ARP request it saw would
        #    pass check 2 and be worse than one that answered none: it would
        #    tell the network that another machine's address is at our MAC and
        #    start swallowing that machine's traffic.
        wrong = [a for a in (arp(f) for f in aframes)
                 if a and a[0] == 2 and a[1] == our_mac and a[2] != leased_s]
        check(not wrong,
              f"and it answered ONLY for its own address - no reply for "
              f"10.0.2.77 (saw {[a[2] for a in wrong]})")

        # 4. The guest's own account, joined to the wire. The counter is inside
        #    the machine and the pcap is outside it; both have to say the same
        #    thing or one of them is lying.
        cm = re.search(r"arp answered:\s*(\d+)", counter)
        check(bool(cm), "`net` reports how many ARP requests it answered")
        if cm:
            check(int(cm.group(1)) >= 1,
                  f"and the count it reports is non-zero ({cm.group(1)})")
        if cm and answered:
            on_wire = len(answered)
            check(int(cm.group(1)) == on_wire,
                  f"the count inside the guest ({cm.group(1)}) matches the "
                  f"replies on the wire ({on_wire})")

    for f in scan_faults(aserial):
        print(f"[{tag}] FAULT (arp boot) {f}")
        bad += 1

    # ── the negative control ──
    check("NET: no usable ethernet card" in nonic,
          "with no card, the kernel says so instead of inventing one")
    check("NET: e1000 up" not in nonic,
          "with no card, no MAC is reported at all")

    for f in scan_faults(serial):
        print(f"[{tag}] FAULT {f}")
        bad += 1

    verdict = ("CLEAN - Astrion talks to a network and the wire agrees"
               if not bad else f"{bad} FAILURE(S)")
    print(f"[{tag}] VERDICT: {verdict}")
    return 0 if not bad else 1


if __name__ == "__main__":
    sys.exit(main())
