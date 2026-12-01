"""lwip_rto_model.py <build/config/sdkconfig.h> (0.76.0-rc11) - when lwIP
resends what the air lost, on a LAN.

lwIP counts a connection's round trips in slow ticks (TCP_SLOW_INTERVAL =
2 x TCP_TMR_INTERVAL) - the tick boundaries crossed between a segment and
its acknowledgement - and runs Van Jacobson's estimator on those integers
(tcp_in.c, "taken directly from VJs original code"). A retransmission fires
when a segment's count of slow ticks reaches the timeout: between rto - 1
and rto ticks after it went.

  A NEW connection: the timeout is RTO_TIME / the slow tick, and while every
  round trip is 0 ticks it stays there (sa stays 0; sv, which only shrinks
  by sv >> 2 a sample, never leaves a start value under 4).

  A LONG-LIVED one (the review of 2026-12-01, F4 - this model fed only
  0-tick samples until then, and could not fail): a LAN round trip of 20-40
  ms crosses a tick boundary now and then (RTT / tick of the samples). Each
  such sample raises sv, 0-tick samples do not bring a small sv down, and sa
  creeps to 7-8: the timeout settles at 3-5 ticks. So a keep-alive
  connection (a request a frame: --transport request, a panel before rc11;
  ssh) resends later than a new one - in rc10 too, by the same count of its
  longer ticks.

Prints both for 0.76.0-rc10's values and this build's (the gate holds the
lines); exit 0 if this build's new connection resends within 0.4 s and its
long-lived one within 1.0 s.
"""
import re
import sys


def s16(x):
    return ((x + 0x8000) & 0xFFFF) - 0x8000


def run(tmr, rto_ms, rtt_ms, n):
    """the timeout, in ticks, after each of n samples; the send's place in
    its tick from a fixed sequence (the same on every run)"""
    slow = 2 * tmr                       # TCP_SLOW_INTERVAL
    sa, sv = 0, rto_ms // slow           # tcp_alloc: sa 0; sv and rto = RTO_TIME / the slow tick
    out, x = [sv], 12345
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        m = int((x / float(0x80000000) * slow + rtt_ms) // slow)    # boundaries crossed
        m = s16(m - (sa >> 3))           # tcp_in.c
        sa = s16(sa + m)
        if m < 0:
            m = -m
        m = s16(m - (sv >> 2))
        sv = s16(sv + m)
        out.append((sa >> 3) + sv)
    return out, slow


def say(tmr, rto_ms):
    new, slow = run(tmr, rto_ms, 0, 200)             # every round trip under a tick
    worst = 0
    for rtt in (20, 40):
        h, _ = run(tmr, rto_ms, rtt, 3000)
        worst = max(worst, max(h[300:]))
    return ((new[-1] - 1) * slow, new[-1] * slow, worst * slow)


def main(path):
    h = open(path).read()
    tmr = int(re.search(r"^#define CONFIG_LWIP_TCP_TMR_INTERVAL (\d+)$", h, re.M).group(1))
    rto_ms = int(re.search(r"^#define CONFIG_LWIP_TCP_RTO_TIME (\d+)$", h, re.M).group(1))
    a = say(250, 1500)                   # 0.76.0-rc10's values
    b = say(tmr, rto_ms)
    print("rc10: a new connection resends after %d-%d ms, a long-lived one after %d at most"
          % a)
    print("this build: a new connection resends after %d-%d ms, a long-lived one after %d at "
          "most" % b)
    return 0 if b[1] <= 400 and b[2] <= 1000 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "build/config/sdkconfig.h"))
