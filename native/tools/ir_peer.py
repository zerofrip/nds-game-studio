#!/usr/bin/env python3
"""The other side of an infrared connection with a Pokemon game in the runtime, for tests without a second DS (native/IR.md, R2).

  python ir_peer.py <address of the runtime> [--role answer|search] [--seconds N] [--delay MS] [--loss PERCENT] [--damage PERCENT]
  python ir_peer.py --self-test

The runtime is started with --ir-lan <address of this machine>. A datagram is a number (one byte), then a packet as it is on the
air (every byte XORed with 0xAA); the same number again asks for the same answer again (ir.c). This side
connects, answers each packet so that the link stays up, and acknowledges the game's data. It has nothing to give or to trade: the
game's menu finds somebody, and no more.

role search: this side calls (0xFC) and the game answers. role answer: the game calls.
--delay, --loss and --damage act on what this side sends. --silent-after N: says nothing any more after N seconds connected.
--timeout: ms without a packet after which this side ends the link. The games take 100; here each answer crosses a Wi-Fi twice, which
infrared does not, so the default is longer. The game's own 100 ms stay as they are.
"""
import argparse
import random
import signal
import socket
import struct
import sys
import time

PORT = 7065
CALL, ASK, AGREE, END, NOTHING = 0xFC, 0xFA, 0xF8, 0xF4, 0xEE  # NOTHING: the game's own packet without data
APP = 3              # the parameter of Black 2's packets
TIMEOUT = 0.1        # the games end a link that is silent for this long


def link_sum(p):
    """Checksum of a packet whose own two checksum bytes are 0."""
    s = 0x80 + sum(b if i & 1 else b << 8 for i, b in enumerate(p))
    s = (s & 0xFFFF) + (s >> 16)
    return (s + (s >> 16)) & 0xFFFF


def crc16(p):
    c = 0xFFFF
    for b in p:
        c ^= b << 8
        for _ in range(8):
            c = (c << 1 ^ 0x1021 if c & 0x8000 else c << 1) & 0xFFFF
    return c


def packet(kind, body=b"", app=APP):
    s = link_sum(bytes((kind, app, 0, 0)) + body)
    return bytes(b ^ 0xAA for b in struct.pack("<BBH", kind, app, s) + body)


def parse(raw):
    """(type, parameter, body), or None for a damaged packet."""
    p = bytes(b ^ 0xAA for b in raw)
    if p == bytes((CALL,)):
        return CALL, 0, b""
    if len(p) < 4 or struct.unpack_from("<H", p, 2)[0] != link_sum(p[:2] + b"\0\0" + p[4:]):
        return None
    return p[0], p[1], p[4:]


class Peer:
    """One side. send: a function that takes raw bytes. tick and receive are given the time, in seconds."""

    def __init__(self, send, role, say=print, timeout=TIMEOUT):
        self.send, self.role, self.say, self.timeout = send, role, say, timeout
        self.me = random.randrange(1, 1 << 32)
        self.connections = self.lost = self.damaged = self.data = self.received = 0
        self.longest = 0.0
        self.called = -1.0
        self.reset()

    def reset(self):
        self.up = self.asked = False
        self.other = 0
        self.app, self.kind = APP, 0
        self.seq, self.got = 0, 15
        self.heard = 0.0

    def connected(self, now):
        self.up, self.heard, self.since = True, now, now
        self.connections += 1
        self.say(f"connected ({self.connections})")

    def drop(self, why):
        self.say(f"{why} after {self.heard - self.since:.1f} s")
        self.reset()

    def speak(self):
        """Once for each packet received, as the games do: nobody says anything twice, and a lost packet ends the link, which is then
        made again. (Speaking again unasked crosses the game's own packet, and the game gives the link up.) A packet of the game's
        layer without data: who is speaking to whom, and the number of the last data received."""
        tail = struct.pack("<BBIIBB", NOTHING, self.got << 4 | self.seq, self.me, self.other, self.kind, 0)
        self.send(packet(NOTHING, struct.pack("<H", crc16(tail)) + tail, self.app))

    def receive(self, raw, now):
        got = parse(raw)
        if not got:
            self.damaged += 1
            return
        what, app, body = got
        self.received += 1
        if what == CALL:
            if not self.up and self.role == "answer":
                self.asked = True
                self.send(packet(ASK))
        elif what == ASK:
            if not self.up and self.role == "search":
                self.send(packet(AGREE, app=app))
                self.app = app
                self.connected(now)
        elif what == AGREE:
            if not self.up and self.asked:
                self.app = app
                self.connected(now)
                self.speak()  # the side that asked speaks first
        elif self.up:
            self.longest = max(self.longest, now - self.heard)
            self.heard = now
            if what == END:
                self.drop("the game ended the connection")
                return
            if len(body) < 14 or struct.unpack_from("<H", body)[0] != crc16(body[2:]):
                self.say(f"type {what:02x}, {len(body)} bytes: not the layout that is known")
            else:
                number, sender, _, self.kind = struct.unpack_from("<BIIB", body, 3)
                self.other = sender
                if what < 0xF0 and what != NOTHING and number & 15 != self.got:
                    self.got = number & 15
                    self.data += 1
                    self.say(f"data {self.data}: type {what:02x}, {len(body) - 14} bytes")
            self.speak()

    def tick(self, now):
        if self.up:
            if now - self.heard > self.timeout:
                self.lost += 1
                self.drop(f"lost: no packet for {self.timeout * 1000:.0f} ms,")
        elif self.role == "search" and now - self.called > 0.08:
            self.called = now
            self.send(bytes((CALL ^ 0xAA,)))

    def summary(self):
        return (f"{self.connections} connections, {self.lost} lost, {self.received} packets received, {self.damaged} damaged, "
                f"{self.data} with data, longest wait {self.longest * 1000:.0f} ms")


class Air:
    """What happens to a packet on its way: late, lost or damaged."""

    def __init__(self, deliver, delay=0.0, loss=0.0, damage=0.0):
        self.deliver, self.delay, self.loss, self.damage, self.queue = deliver, delay, loss, damage, []

    def send(self, raw, now):
        if random.random() * 100 < self.loss:
            return
        if random.random() * 100 < self.damage:
            i = random.randrange(len(raw))
            raw = raw[:i] + bytes((raw[i] ^ 1 << random.randrange(8),)) + raw[i + 1:]
        self.queue.append((now + self.delay, raw))

    def tick(self, now):
        while self.queue and self.queue[0][0] <= now:
            self.deliver(self.queue.pop(0)[1])


class Wire:
    """Datagrams: numbered, and the last answer once more when the same number comes back."""

    def __init__(self, send):
        self.send, self.number, self.seen, self.answer, self.repeated = send, random.randrange(256), None, None, 0

    def out(self, raw):
        self.number = (self.number + 1) & 255
        self.answer = bytes((self.number,)) + raw
        self.send(self.answer)

    def came(self, datagram):
        """The packet in it, or None when it came before."""
        if datagram[0] != self.seen:
            self.seen, self.answer = datagram[0], None
            return datagram[1:]
        self.repeated += 1
        if self.answer:
            self.send(self.answer)
        return None


def self_test():
    assert bytes((CALL ^ 0xAA,)) == b"\x56" and parse(b"\x56")[0] == CALL
    assert crc16(b"123456789") == 0x29B1
    p = packet(0x12, bytes(range(40)))
    assert parse(p) == (0x12, APP, bytes(range(40)))
    for i in range(len(p)):
        for bit in range(8):
            assert parse(p[:i] + bytes((p[i] ^ 1 << bit,)) + p[i + 1:]) is None, "a damaged bit was not seen"

    sent = []
    w = Wire(sent.append)
    assert w.came(b"\x07abc") == b"abc" and w.came(b"\x07abc") is None and not sent
    w.out(b"xy")
    assert w.came(b"\x07abc") is None and sent[0] == sent[1] and sent[0][1:] == b"xy" and w.came(b"\x08d") == b"d"

    def run(seconds, **air):
        now = [0.0]
        side = {}
        one = Air(lambda raw: side["b"].receive(raw, now[0]), **air)
        two = Air(lambda raw: side["a"].receive(raw, now[0]), **air)
        side["a"] = Peer(lambda raw: one.send(raw, now[0]), "search", lambda _: None)
        side["b"] = Peer(lambda raw: two.send(raw, now[0]), "answer", lambda _: None)
        for step in range(int(seconds * 1000)):
            now[0] = step / 1000
            one.tick(now[0])
            two.tick(now[0])
            side["a"].tick(now[0])
            side["b"].tick(now[0])
        return side["a"], side["b"]

    random.seed(1)
    for s in run(60, delay=0.02):
        assert s.connections == 1 and s.lost == 0 and s.other, s.summary()
    for s in run(60, delay=0.005, loss=1, damage=1):
        assert s.connections > 5 and s.damaged and s.received > 2000, s.summary()
    for s in run(5, delay=0.15):
        assert s.lost, "a link slower than the limit has to be lost"
    print("self-test passed")


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("address", nargs="?")
    a.add_argument("--port", type=int, default=PORT)
    a.add_argument("--role", choices=("answer", "search"), default="answer")
    a.add_argument("--seconds", type=float, default=60)
    a.add_argument("--delay", type=float, default=0)
    a.add_argument("--loss", type=float, default=0)
    a.add_argument("--damage", type=float, default=0)
    a.add_argument("--timeout", type=float, default=300)
    a.add_argument("--silent-after", type=float, default=0)
    a.add_argument("--trace", action="store_true", help="each datagram, with its number")
    a.add_argument("--self-test", action="store_true")
    o = a.parse_args()
    if o.self_test:
        return self_test()
    if not o.address:
        a.error("the address of the runtime is missing")
    there = (socket.gethostbyname(o.address), PORT)  # where the runtime listens; --port is for this side
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("", o.port))
    s.settimeout(0.002)
    begin = time.monotonic()
    stop = []
    signal.signal(signal.SIGTERM, lambda *_: stop.append(1))

    def say(text):
        print(f"{time.monotonic() - begin:8.3f} {text}", flush=True)

    def send(raw):
        s.sendto(raw, there)
        if o.trace:
            say(f"> {raw[0]} {raw[1] ^ 0xAA:02x}")

    wire = Wire(send)
    air = Air(wire.out, o.delay / 1000, o.loss, o.damage)
    peer = Peer(lambda raw: air.send(raw, time.monotonic()), o.role, say, o.timeout / 1000)
    say(f"{o.role}, {there[0]}:{there[1]}")
    while not stop and time.monotonic() - begin < o.seconds:
        try:
            raw, sender = s.recvfrom(512)
        except (socket.timeout, ConnectionError):
            raw = None
        now = time.monotonic()
        if o.silent_after and peer.up and now - peer.since > o.silent_after:
            say("silent from here on")
            break
        if raw and len(raw) > 1 and sender[0] == there[0]:
            if o.trace:
                say(f"< {raw[0]} {raw[1] ^ 0xAA:02x}")
            raw = wire.came(raw)
            if raw:
                peer.receive(raw, now)
        peer.tick(now)
        air.tick(now)
    else:
        if peer.up:
            wire.out(packet(END, app=peer.app))
    say(f"{peer.summary()}; {wire.repeated} datagrams came again")


if __name__ == "__main__":
    sys.exit(main())
