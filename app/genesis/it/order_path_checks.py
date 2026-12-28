# SPDX-License-Identifier: Apache-2.0
"""The core's order journal, read from a member's recording, and a client's stream compared with it by event number."""

import glob
import struct

FP = 10 ** 8
FILL = 3
ORDER_JOURNAL_STREAM = 4102


def units(text):
    whole, _, frac = str(text).partition(".")
    return int(whole) * FP + int((frac + "0" * 8)[:8])


def core_journal(base):
    """eventSeq -> event, from the recorded frames (32 byte header, 32 byte alignment) of the order journal."""
    out = {}
    for path in sorted(glob.glob(base + "/archive/*.rec")):
        with open(path, "rb") as f:
            data = f.read()
        at = 0
        while at + 32 <= len(data):
            length, _, _, kind, _, _, stream, _ = struct.unpack_from("<iBBHiiii", data, at)
            if length <= 0 or stream != ORDER_JOURNAL_STREAM:
                break
            if kind == 1 and length > 32:
                assert struct.unpack_from("<HH", data, at + 34) == (1, 5), path
                f = struct.unpack_from("<qqqqqiBBBBBBqqqqqqqq", data, at + 40)
                event = dict(seq=f[0], order=f[3], user=f[4], kind=f[6], side="BUY" if f[9] == 0 else "SELL",
                             filled=f[15], price=f[17], qty=f[18], trade=f[19],
                             at=struct.unpack_from("<q", data, at + 40 + 166)[0])
                assert out.setdefault(event["seq"], event) == event, ("two records with one number", event)
            at += (length + 31) & ~31
    return dict(sorted(out.items()))


def once(conns, resumes):
    """The frames of all connections in turn, without what a client drops: the fill of the event a connection resumed
    from, when it had it already (same trade id and order id, and the same message). Any other double stays in and is
    found. Returns the frames, the problems, the number dropped, and the number of fills only the repeat brought."""
    seen, frames, bad, dropped, saved = {}, [], [], 0, 0
    for conn, resume in zip(conns, resumes):
        for f in conn:
            if f["type"] == "fill":
                key = (f["fill"]["tradeId"], f["fill"]["orderId"])
                message = {k: v for k, v in f.items() if k != "_at"}
                if resume is not None and f["eventSeq"] == resume:
                    if key in seen:
                        dropped += 1
                        if seen[key] != message:
                            bad.append(dict(repeat_differs=(seen[key], message)))
                        continue
                    saved += 1
                seen[key] = message
            frames.append(f)
    return frames, bad, dropped, saved


def against(journal, user, conns, resumes):
    """conns: the frames of each connection of one client in turn. Returns the problems (none: empty) and counts."""
    mine = [e for _, e in sorted(journal.items()) if e["user"] == user]
    frames, bad, dropped, saved = once(conns, resumes)
    got = [(f["eventSeq"], int(f["fill"]["tradeId"]), int(f["fill"]["orderId"]), f["fill"]["side"],
            units(f["fill"]["price"]), units(f["fill"]["quantity"])) for f in frames if f["type"] == "fill"]
    want = [(e["seq"], e["trade"], e["order"], e["side"], e["price"], e["qty"])
            for e in mine if e["kind"] == FILL and e["trade"] > 0]
    if got != want:
        missing, foreign = sorted(set(want) - set(got)), sorted(set(got) - set(want))
        bad.append(dict(fills_missing=missing[:5], n_missing=len(missing), fills_foreign=foreign[:5],
                        twice=len(got) - len(set(got)), in_order=got == sorted(got)))
    seqs = [f["eventSeq"] for f in frames if f["type"] == "order"]
    if seqs != sorted(set(seqs)):
        bad.append(dict(order_events="twice or out of order", n=len(seqs) - len(set(seqs))))
    by_seq = {e["seq"]: e for e in mine}
    foreign = [s for s in seqs if s not in by_seq]
    if foreign:
        bad.append(dict(order_events_foreign=foreign[:5]))
    # an order event may be missing only when a later one of the same order arrived: the server merges what waits
    have, last = set(seqs), {}
    for s in seqs:
        if s in by_seq:
            last[by_seq[s]["order"]] = s
    absent = [e for e in mine if e["seq"] not in have]
    lost = [e["seq"] for e in absent if last.get(e["order"], 0) < e["seq"]]
    if lost:
        bad.append(dict(order_events_lost=lost[:8], n=len(lost)))
    return bad, dict(fills=len(got), repeated_and_dropped=dropped, only_from_the_repeat=saved, order_events=len(seqs),
                     merged=len(absent) - len(lost), of=len(mine))


def bursts(frames, since, until):
    """The most frames in any second, in any 100 ms, and the longest run without a pause of 5 ms."""
    at = [f["_at"] for f in frames if since <= f["_at"] <= until]

    def most(width):
        best = first = 0
        for i in range(len(at)):
            while at[i] - at[first] > width:
                first += 1
            best = max(best, i - first + 1)
        return best

    run = longest = 1 if at else 0
    for a, b in zip(at, at[1:]):
        run = run + 1 if b - a < 0.005 else 1
        longest = max(longest, run)
    return dict(frames=len(at), most_in_1s=most(1.0), most_in_100ms=most(0.1), longest_run=longest)
