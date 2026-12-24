#!/usr/bin/env python3
# late-orders-check.py <dir> <in-time|forwarders|match|match-lost>: the judge of one case of late-orders.sh. One line per check, "ok ..."
# or "FAIL ..."; exit 1 when one fails. Amounts have 8 decimals. Assets: 0 USD, 1 BTC.
import sys

ONE = 100_000_000
D, CASE = sys.argv[1], sys.argv[2]
NO_MATCHING_BIT = 1 << 13
failed = False


def check(ok, text):
    global failed
    failed |= not ok
    print(("ok   " if ok else "FAIL ") + text)


def lines(name):
    try:
        with open("%s/%s" % (D, name)) as f:
            return f.read().splitlines()
    except OSError:
        return []


def money(point):  # (user, asset) -> (available, locked); None when the core's own sums do not hold
    rows = {}
    for l in lines("%s.%s.invariants" % (CASE, point)):
        f = l.split()
        if f and f[0] == "I":
            v = dict(x.split("=") for x in f[3:6])
            rows[int(f[1]), int(f[2])] = (int(v["available"]), int(v["locked"]))
    return rows, any(l.startswith("INVARIANTS PASS") for l in lines("%s.%s.invariants" % (CASE, point)))


def metric(point, member, name):
    v = [l.split()[1] for l in lines("%s.%s.%s" % (CASE, point, member)) if l.startswith(name + " ")]
    return int(float(v[0])) if v else None


def dump(point, order):  # the order's O and H lines
    return [l for l in lines("%s.%s.dump" % (CASE, point)) if l.split()[0] in ("O", "H") and l.split()[1] == str(order)]


def leg(point, order):
    return [l for l in lines("%s.%s.open" % (CASE, point)) if l.split()[1] == str(order)]


answers, events = {}, {}
for l in lines("shell.log"):
    f = l.split()
    if f and f[0] == "ANSWER":
        answers[f[1]] = f[2:]
    elif f and f[0] == "EVENT":
        events.setdefault(int(f[1]), []).append(dict(zip(
            ("kind", "status", "reason", "me", "filled", "remaining", "hold", "price", "qty", "ms"), f[3:])))


def order(name, case=CASE):
    a = answers.get("%s.%s" % (case, name), ["NONE"])
    return int(a[1]) if a[0] == "ACK" else 0


def last(o):
    return events.get(o, [{}])[-1]


t0 = int(lines(CASE + ".times")[0].split()[0])
late = CASE != "in-time"
before, sound0 = money("before")
after, sound1 = money("after")

check(sound0 and sound1, "locked == the sum of the holds and nothing is negative, before and after")
for asset, name in ((0, "USD"), (1, "BTC")):
    s = [sum(a + b for (u, x), (a, b) in m.items() if x == asset) for m in (before, after)]
    check(s[0] == s[1] > 0, "the sum of all %s is the same: %d -> %d" % (name, s[0], s[1]))


def delta(user, asset):  # (total, locked)
    a, b = before.get((user, asset), (0, 0)), after.get((user, asset), (0, 0))
    return sum(b) - sum(a), b[1] - a[1]


def owns(user, usd, btc, locked, text):
    got = (delta(user, 0), delta(user, 1)[0])
    check(got == ((usd * ONE // 100, locked * ONE // 100), btc * ONE),
          "%s: USD %d (locked %d), BTC %d" % (text, got[0][0], got[0][1], got[1]))


three = [order(n) for n in ("market", "ioc", "fok")]
quantity = (1, 2, 3)
check(all(three), "the core accepted the MARKET, the IOC and the FOK: %s" % three)
if late:
    for n, o in zip(("MARKET", "IOC", "FOK"), three):
        e = last(o)
        took = (int(events[o][-1]["ms"]) - int(answers["%s.%s" % (CASE, n.lower())][2])) if o in events else -1
        check((e.get("status"), e.get("reason"), e.get("me")) == ("REJECTED", "ME_REJECTED", "19"),
              "%s ends %s / %s / meReason %s, %d ms after its answer" % (n, e.get("status"), e.get("reason"), e.get("me"), took))
        check(e.get("filled") == "0" and e.get("hold") == "0" and not any(x["kind"] == "FILL" for x in events.get(o, [])),
              "%s: filled %s, hold left %s" % (n, e.get("filled"), e.get("hold")))
        held = [l for l in dump("paused", o) if l[0] == "H"]
        check(len(held) == 1 and not dump("after", o) and not leg("after", o),
              "%s: held money in the pause (%s), gone from the core and the match engine after it" % (n, held))
    # user 2 bought nothing; only the LIMIT GTC of 1 at 9.70 is held
    owns(2, 0, 0, 970, "the buyer paid nothing and only the resting LIMIT is held")
    owns(1, -1000, 1, -1000, "the maker bought 1 at 10.00 from the fired stop and sold nothing")
else:
    for n, o, q in zip(("MARKET", "IOC", "FOK"), three, quantity):
        e = last(o)
        check(e.get("status") == "FILLED" and e.get("filled") == str(q * ONE) and e.get("price") == str(11 * ONE),
              "%s of %d ends %s, filled %s at %s" % (n, q, e.get("status"), e.get("filled"), e.get("price")))
    owns(2, -6600, 6, 970, "the buyer paid 66.00 for 6 and the resting LIMIT is held")
    owns(1, 6600, -6, 0, "the maker sold 6 for 66.00")

gtc = order("gtc")
check(last(gtc).get("status") == "NEW" and len(leg("after", gtc)) == 1, "the LIMIT GTC accepted with them rests")
stop = order("stop")
if late:
    e = last(stop)
    fired = [x for x in events.get(stop, []) if x["kind"] == "TRIGGERED"]
    check(len(fired) == 1 and t0 <= int(fired[0]["ms"]) < t0 + 5000, "the stop order fired once in the pause")
    check(e.get("status") == "FILLED" and e.get("filled") == str(ONE) and e.get("price") == str(10 * ONE)
          and fired and int(e["ms"]) - int(fired[0]["ms"]) > 10_000,
          "it executed all the same: %s, 1 at %s, %d ms after it fired"
          % (e.get("status"), e.get("price"), int(e.get("ms", 0)) - int(fired[0]["ms"]) if fired else -1))
    owns(3, 1000, -1, 0, "its owner sold 1 for 10.00")
    check(last(order("stop", "in-time")).get("status") == "PENDING_TRIGGER", "the stop order at 8.00 was not reached and still waits")
else:
    check(last(stop).get("status") == "PENDING_TRIGGER", "the stop order at 8.00 still waits")
    owns(3, 0, 0, 0, "its owner's money did not move")

rest = order("rest", "book")
check(dump("before", rest) == dump("after", rest) and len(dump("after", rest)) == 2
      and leg("before", rest) == leg("after", rest) and len(leg("after", rest)) == 1,
      "the older resting LIMIT is untouched: order, hold and leg %s" % leg("after", rest))
owns(4, 0, 0, 0, "its owner's money did not move")

stops = 1 if late else 0
for i in range(3):
    m, c = "match%d" % i, "core%d" % i
    got = [(metric("before", x, n), metric("after", x, n)) for x, n in (
        (m, "match_too_late_total"), (m, "match_immediate_without_limit_total"),
        (c, "core_immediate_without_limit_total"), (c, "core_wrongly_late_orders_total"),
        (m, "match_durable_invalid_execute_before_total"))]
    want = (3 if late else 0, stops, stops, 0, 0)
    check(all(None not in g and g[1] - g[0] == w for g, w in zip(got, want)),
          "member %d: too late %s, without a limit match %s core %s, wrongly late %s, invalid limit %s" % ((i,) + tuple(got)))

gate = [(int(a) - t0, int(b)) for a, b in (l.split() for l in lines(CASE + ".gate"))]
closed = [t for t, bits in gate if bits]
if late:
    low, high, pause = {"forwarders": (5000, 8000, 15_000), "match": (9000, 15_000, 18_000), "match-lost": (9000, 18_500, 22_000)}[CASE]
    # The core counts its 5 s from the end of the last registered FORWARDER session. In the case "forwarders" that is the
    # session the runner's own tick came through, not the stopped forwarders: the time before its end is the start here.
    start = int(answers.get(CASE + ".tick", ["", t0])[1]) - t0 if CASE == "forwarders" else 0
    check(bool(closed) and {b for _, b in gate if b} == {NO_MATCHING_BIT} and low <= closed[0] - start <= high and closed[0] < pause,
          "order entry closed with NO_MATCHING only, %s ms after the %s"
          % (closed[0] - start if closed else None, "last FORWARDER session" if CASE == "forwarders" else "stop"))
    check(bool(closed) and gate[-1][1] == 0 and closed[-1] > pause and all(b for t, b in gate if closed[0] <= t <= closed[-1]),
          "it opened by itself %s ms after the stop, once" % (closed[-1] if closed else None))
    meanwhile = answers.get(CASE + ".closed")
    check(meanwhile is not None and meanwhile[:2] == ["REJECT", "NO_MATCHING"], "an order meanwhile: %s" % meanwhile)
else:
    check(bool(gate) and not closed, "order entry stayed open")
sys.exit(1 if failed else 0)
