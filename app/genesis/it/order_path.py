#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""The whole way of an order on real processes: REST at the gateway, the core, ct-forwarder, the match engine,
ct-bridge, the settlement in the core and the fill on the user's stream. run-genesis-it.sh brings up both clusters with
a finished genesis (topology order-path) and starts this; the gateway and the stream are started here.

The story `elections` (topology order-path):

  - one order each side; with ct-bridge frozen the bid is taken and nobody gets a fill, then both get it
  - load from many callers while the match leader dies, then while the core leader dies with orders unanswered
  - afterwards: both match journals and both core journals agree, every trade is booked once at both owners, balances
    and holds are what the journals say, no request made two orders
  - three clients per user, each compared with the core's journal by event number: one with the default queue (it must
    not be closed), one with a queue of 64 (a close is 4001 and its resume loses nothing), and one whose connection the
    network breaks again and again, between the two messages of a fill event and after both

The story `restarts` (topology order-path-restarts) has the same start and the same comparison at the end. Between them,
under load, both engines take snapshots, the core in shadow mode; one follower of each is stopped and started again from
its snapshot; then all six members are stopped and started. After that the core takes no order until the match engine
and the money database have shown that it lost nothing and an operator has opened it. The match engine's part has to pass
by itself. No money database runs here, so its part is passed the way an operator does it (start-check-pass), and then
his own. A service that ends itself meanwhile is
started again, as its unit would do, and named.

The story `restarts` with --projector-jar (topology order-path-money-database) runs the money projector on a PostgreSQL
of its own. Both parts of the start check have to pass by themselves; the operator passes only his own. At the end the database
holds every movement of the core's money journal and the balances of the core.
"""

import argparse
import json
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.request
import uuid

parser = argparse.ArgumentParser()
for name in ("gateway-tests", "gateway-bin", "core-jar", "probe-jar", "driver-dir", "work", "pids", "journal-tail",
             "core-base", "me-base", "bridge-port"):
    parser.add_argument("--" + name, required=True)
parser.add_argument("--core-bridge-jar", help="the core's operator tool, for the story restarts")
parser.add_argument("--projector-jar", help="the money projector: its database answers the start check")
parser.add_argument("--postgres-bin", help="the directory of initdb, postgres and psql")
parser.add_argument("--genesis-id")
parser.add_argument("--story", choices=("elections", "restarts"), required=True)
args = parser.parse_args()
sys.path[:0] = [os.path.dirname(os.path.abspath(__file__)), args.gateway_tests]

import session_it  # noqa: E402  (of the gateway checkout)
import stream_it  # noqa: E402
import order_path_checks as checks  # noqa: E402
from order_path_checks import FP, units  # noqa: E402
from order_path_load import Load  # noqa: E402
from stream_it import http, wait_until  # noqa: E402

load = Load(http, os.path.join(args.work, "load.json"))  # before any thread of this process

session_it.ADMIN_KEY = "1:ADMIN:" + "11" * 32
session_it.GATEWAY_KEY = "5:GATEWAY:" + "55" * 32
CORE_BASE, ME_BASE, BRIDGE_PORT = int(args.core_base), int(args.me_base), int(args.bridge_port)
args.port_base, args.bin_dir, args.mode, args.connections, args.driver_parent = \
    CORE_BASE, args.gateway_bin, "external", 50, args.work
PIDS = dict(x.split("=") for x in args.pids.split(",") if x)
MIN_CUTS = 10
MIN_UNANSWERED = 20
bad = []
next_port = 32000


def free_port():
    """Below 32768, where the kernel gives no port to a socket that asks for any."""
    global next_port
    while next_port < 32700:
        next_port += 1
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", next_port))
                return next_port
            except OSError:
                pass
    raise RuntimeError("no free port")


session_it.free_port = stream_it.free_port = free_port


def check(ok, name, detail=""):
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f": {str(detail)[:700]}"), flush=True)
    if not ok:
        bad.append(name)
    return ok


def info(text):
    print("INFO " + text, flush=True)


# ---------------------------------------------------------------- the clusters

def metric(port, name):
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/metrics", timeout=2) as r:
            text = r.read().decode()
    except OSError:
        return None
    for line in text.splitlines():
        if line.rsplit(" ", 1)[0] == name:
            return float(line.rsplit(" ", 1)[1])
    return None


def leader(base, name):
    for i in range(3):
        if metric(base + 100 * i + 6, name) == 2:
            return i
    return None


def core_leader():
    return leader(CORE_BASE, "core_cluster_role")


def me_leader():
    return leader(ME_BASE, "match_cluster_role")


def pending():
    i = core_leader()
    return None if i is None else metric(CORE_BASE + 100 * i + 6, "core_pending_commands")


class Member:
    """A process run-genesis-it.sh started: what is needed to stop it and start it again exactly as it was."""

    def __init__(self, name, pid):
        self.name, self.pid, self.process, self.starts = name, int(pid), None, 1
        with open(f"/proc/{pid}/cmdline", "rb") as f:
            self.command = [os.fsdecode(x) for x in f.read().split(b"\0")[:-1]]
        with open(f"/proc/{pid}/environ", "rb") as f:
            self.env = dict(os.fsdecode(x).split("=", 1) for x in f.read().split(b"\0") if b"=" in x)
        self.cpus = os.sched_getaffinity(self.pid)
        self.log = os.path.join(args.work, name + ".log")

    def alive(self):
        if self.process:
            return self.process.poll() is None
        try:
            with open(f"/proc/{self.pid}/stat") as f:
                return f.read().rsplit(")", 1)[1].split()[0] != "Z"
        except FileNotFoundError:
            return False

    def stop(self):
        if self.alive():
            os.kill(self.pid, signal.SIGTERM)

    def start(self):
        with open(self.log, "a") as log:
            self.log_from = log.tell()
            self.process = subprocess.Popen(self.command, env=self.env, stdout=log, stderr=log,
                                            preexec_fn=lambda: os.sched_setaffinity(0, self.cpus))
        self.pid, self.starts = self.process.pid, self.starts + 1

    def lines(self, text):
        """The lines with this text since the last start."""
        with open(self.log, errors="replace") as f:
            f.seek(self.log_from)
            return [line.strip() for line in f if text in line]

    def kill(self):
        if self.process and self.alive():
            self.process.kill()


class Service(Member):
    """A service of this script, started and stopped like a member."""

    def __init__(self, name, command, env):
        self.name, self.command, self.env, self.process, self.starts = name, command, env, None, 0
        self.cpus = os.sched_getaffinity(0)
        self.log = os.path.join(args.work, name + ".log")
        self.start()


class MoneyDatabase:
    """A PostgreSQL on one local port, and the money projector that writes it."""

    def __init__(self):
        self.port, self.metrics, base = free_port(), free_port(), os.path.join(args.work, "postgres")
        env = {"PATH": os.environ["PATH"], "LC_ALL": "C"}
        # trust: a throwaway server of this test, on 127.0.0.1 only
        subprocess.run([os.path.join(args.postgres_bin, "initdb"), "-D", base, "-U", "money", "-A", "trust",
                        "-E", "UTF8"], env=env, check=True, capture_output=True, timeout=60)
        self.server = Service("postgres", [
            os.path.join(args.postgres_bin, "postgres"), "-D", base, "-p", str(self.port),
            "-c", "listen_addresses=127.0.0.1", "-c", "unix_socket_directories="], env)
        check(wait_until(lambda: self.sql("SELECT 1", "postgres") == [["1"]], 30), "PostgreSQL answers")
        self.sql("CREATE DATABASE money", "postgres")
        self.projector = Service("money-projector", ["java"] + session_it.JAVA_OPTS + ["-jar", args.projector_jar], {
            **{k: os.environ[k] for k in ("PATH", "ENGINE_SHUTDOWN_TIMEOUT_MS", "ENGINE_FATAL_EXIT_GRACE_MS",
                                          "TRANSPORT_EXTERNAL_DRIVER_TIMEOUT_MS")},
            "PROJECTOR_DRIVER_MODE": "external", "AERON_DIR": args.driver_dir,
            "PROJECTOR_CORE_JOURNAL_ARCHIVES": ",".join(f"localhost:{CORE_BASE + 100 * i + 1}" for i in range(3)),
            "PROJECTOR_CORE_ARCHIVE_CONTROL_STREAM_ID": "10", "PROJECTOR_CORE_GENESIS_ID": args.genesis_id,
            "PROJECTOR_CORE_INGRESS_ENDPOINTS": ",".join(
                f"{i}=localhost:{CORE_BASE + 100 * i + 2}" for i in range(3)),
            "PROJECTOR_CORE_SESSION_CREDENTIAL": "13:PROJECTOR:" + "d3" * 32,
            "CORE_AUTH_CREDENTIAL": "2147483647:GATEWAY:" + "7f" * 32,
            "PROJECTOR_POSTGRES_URL": f"jdbc:postgresql://127.0.0.1:{self.port}/money",
            "PROJECTOR_POSTGRES_USER": "money",
            "PROJECTOR_METRICS_PORT": str(self.metrics), "PROJECTOR_LOCAL_HOST": "127.0.0.1"})

    def ready(self):
        def follows():  # the deposits of the genesis are in the database
            return self.metric("core_session_connected") == 1 and (self.metric("last_journal_seq") or 0) > 0
        wait_until(lambda: follows() or not self.projector.alive(), 60)
        return check(follows(),
                     "the money projector follows the core's money journal and holds a session with the core",
                     self.projector.lines("")[-3:])

    def metric(self, name):
        return metric(self.metrics, "projector_" + name)

    def sql(self, query, db="money"):
        r = subprocess.run([os.path.join(args.postgres_bin, "psql"), "-X", "-At", "-F", "|", "-v", "ON_ERROR_STOP=1",
                            "-h", "127.0.0.1", "-p", str(self.port), "-U", "money", "-d", db, "-c", query],
                           env={"PATH": os.environ["PATH"]}, capture_output=True, text=True, timeout=30)
        return [line.split("|") for line in r.stdout.splitlines()] if r.returncode == 0 else None

    def answers_the_start_check(self, before):
        """Every member started from its own disk: the check opened, both sides answered it, and the operator ended it."""
        check(wait_until(lambda: core_metric("core_start_check_open_parts") == OPERATORS_PART, 60),
              "both answers to the start check passed by themselves", core_metric("core_start_check_open_parts"))
        sent = (self.metric("start_check_reports_total") or 0) - before
        check(sent > 0, f"the money database answered it ({sent:.0f} answers)")
        no_order_is_taken()
        pass_part("OPERATOR", "the operator opens the exchange")
        passes = [core_metric('core_start_check_passes_total{result="%s"}' % x) for x in ("accepted", "refused")]
        check(passes == [1, 0], "his was the only pass", passes)

    def holds_what_the_core_holds(self, trade):
        lead = core_leader()
        last = metric(CORE_BASE + 100 * lead + 6, "core_journal_seq")
        check(wait_until(lambda: self.metric("last_journal_seq") == last, 30) and self.metric("halted") == 0,
              f"the money database is at the core's last movement {last:.0f}", self.metric("last_journal_seq"))
        rows = self.sql("SELECT count(*), min(journal_seq), max(journal_seq) FROM money_journal")
        check(rows == [[f"{last:.0f}", "1", f"{last:.0f}"]], "it holds every movement once, without a hole", rows)
        settled = self.sql("SELECT trade_id, buyer_user_id, seller_user_id, price, quantity FROM money_journal"
                           " WHERE movement_type = 4 ORDER BY journal_seq")
        # user 1 only buys, user 2 only sells
        want = {str(t): [str(t), "1", "2", str(price), str(qty)] for t, (_, _, price, qty, _) in trade.items()}
        check(len(settled) == len(want) and {x[0]: x for x in settled} == want,
              f"its {len(settled)} settlements are the trades of the match engine", len(want))
        last_of = self.sql("SELECT DISTINCT ON (user_id, asset_id) user_id, asset_id, balance_after"
                           " FROM money_journal_leg_asset ORDER BY user_id, asset_id, journal_seq DESC, leg_no DESC")
        core = {k: sum(v) for k, v in balances()[0].items() if sum(v)}
        mine = {(int(u), int(a)): int(b) for u, a, b in last_of if int(b)}
        check(mine == core, f"its {len(mine)} balances are the core's", (mine, core))


def balances():
    _, dump = session_it.probe(args, "money-dump")
    return {(b["user"], b["asset"]): (b["available"], b["locked"]) for b in dump["balances"]}, dump


def save(name, value):
    with open(os.path.join(args.work, name), "w") as f:
        json.dump(value, f)


def match_journal(member):
    """Every trade in the settlement journal of a match member: tradeId -> (taker, maker, price, qty, takerBuys)."""
    env = {"PATH": os.environ["PATH"], "ME_JOURNAL_READER_CREDENTIAL": "12:GATEWAY:" + "c2" * 32}
    r = subprocess.run(
        [args.journal_tail, "--aeron-dir", args.driver_dir, "--archive", f"localhost:{ME_BASE + 10 + 100 * member}",
         "--control-stream", "4010", "--journal-stream", "4001", "--channel", "aeron:ipc",
         "--replay-stream", str(9110 + member), "--local-host", "localhost", "--journal-mtu", "1408",
         "--from-seq", "1", "--timeout-ms", "15000", "--hex"], env=env, capture_output=True, text=True, timeout=60)
    with open(os.path.join(args.work, f"journal-{member}.txt"), "w") as f:
        f.write(r.stdout + r.stderr)
    out, records, again = {}, {}, 0
    for m in re.finditer(r"^FRAME seq=(\d+) template=(\d+) .*hex=([0-9a-f]+)", r.stdout, re.M):
        seq, record = int(m[1]), (m[2], m[3])
        if seq in records:  # a restarted member writes the records after its snapshot once more, into a new recording
            assert records[seq] == record, f"two different records {seq} in the journal of member {member}"
            again += 1
            continue
        records[seq] = record
        if m[2] != "1":
            continue
        fields = struct.unpack_from("<qqqqiqqqqqqBqqq", bytes.fromhex(m[3])[8:])
        trade, price, qty, taker_buys, taker, maker = (fields[i] for i in (3, 9, 10, 11, 13, 14))
        assert trade not in out, f"trade {trade} twice in the journal of member {member}"
        out[trade] = (taker, maker, price, qty, taker_buys)
    seqs = list(records)
    check(seqs and seqs == list(range(1, len(seqs) + 1)) and "REFUSED" not in r.stdout,
          f"journal of match member {member}: {len(seqs)} records without a hole, {len(out)} trades, "
          f"{again} records written again after a restart, all the same",
          (r.returncode, seqs[:3], seqs[-3:], r.stderr[-300:]))
    return out


# ---------------------------------------------------------------- the gateway, the streams and their clients

class Gateway(stream_it.Proc):
    def __init__(self):
        self.public, self.admin = free_port(), free_port()
        env = stream_it.base_env(args, "GATEWAY", 81, session_it.GATEWAY_KEY)
        env.update({
            "GATEWAY_HTTP_BIND": f"127.0.0.1:{self.public}",
            "GATEWAY_ADMIN_BIND": f"127.0.0.1:{self.admin}",
            "GATEWAY_TRUSTED_PROXIES": "127.0.0.1",
            "GATEWAY_PRINCIPAL_RATE": "10000/s",
            "GATEWAY_PRINCIPAL_BURST": "10000",
            "GATEWAY_REQUEST_TIMEOUT_MS": "5000",
        })
        super().__init__(args, "gateway", [os.path.join(args.bin_dir, "oe-gateway")], env)


class DefaultStream(stream_it.Stream):
    """oe-stream with the queue and the send buffer it has when nobody sets them."""

    def start(self):
        for k in ("STREAM_WS_QUEUE_MESSAGES", "STREAM_WS_SEND_BUFFER_BYTES"):
            self.env.pop(k, None)
        super().start()


class Client(stream_it.Ws):
    """A connection that keeps when each frame arrived."""

    def on_frame(self, text):
        super().on_frame(text)
        self.frames[-1]["_at"] = time.time()


class BrokenClient(Client):
    """A connection the network breaks right after a message of a fill event. What the server sent after it is lost."""

    def __init__(self, user, cuts):
        super().__init__(user)
        self.cuts, self.began = cuts, time.time()

    def on_frame(self, text):
        super().on_frame(text)
        f = self.frames[-1]
        want = "order" if self.cuts["order"] <= self.cuts["fill"] else "fill"
        if time.time() - self.began > 0.4 and f["type"] == want and (want == "fill" or f.get("event") == "FILL"):
            self.cuts[want] += 1
            self.writer.transport.abort()
            raise ConnectionError("cut")


class User:
    """One user's client over its connections: after a close it does what the API document says."""

    def __init__(self, port, user, name, broken=False):
        self.port, self.user, self.name, self.broken = port, user, name, broken
        self.conns, self.resumes, self.closes, self.cuts = [], [], [], {"order": 0, "fill": 0}
        self.stop = False
        self.connect(None)
        threading.Thread(target=self.watch, daemon=True).start()

    def connect(self, resume):
        ws = BrokenClient(self.user, self.cuts) if self.broken else Client(self.user)
        subscribe = {"op": "subscribe", "channels": ["orders", "balances", "fills"]}
        if resume is not None:
            subscribe["resume"] = {"eventSeq": resume}

        async def go():
            if not await ws.open(self.port, {"Authorization": f"Bearer dev:{self.user}"}):
                raise ConnectionError(f"HTTP {ws.status}")
            await ws.send(subscribe)

        loop.run(go())
        self.conns.append(ws)
        self.resumes.append(resume)

    def watch(self):
        while not self.stop:
            ws = self.conns[-1]
            if not ws.closed:
                time.sleep(0.05)
                continue
            last = max(c.last_seq for c in self.conns)
            self.closes.append(dict(code=ws.close_code, last_event=last, frames=len(ws.frames)))
            if not self.broken:
                info(f"{self.name}: connection of user {self.user} closed: {self.closes[-1]}")
            time.sleep(0.05 if self.broken else 0.5)
            while not self.stop:
                try:
                    self.connect(last)
                    break
                except Exception as e:
                    info(f"{self.name}: reconnect: {e!r}")
                    time.sleep(1)

    @property
    def frames(self):
        return [f for c in self.conns for f in c.frames]

    @property
    def fills(self):
        return {int(f["fill"]["tradeId"]) for f in self.frames if f["type"] == "fill"}


loop = stream_it.Loop()


def place(user, side, qty, price="100"):
    body = {"marketId": "1", "side": side, "type": "LIMIT", "timeInForce": "GTC", "price": price, "quantity": qty}
    return http(gateway.public, "/api/v2/orders", "POST", body, user=user, key=str(uuid.uuid4()))


# ---------------------------------------------------------------- the steps

def one_order_each_side(clients):
    before, _ = balances()
    status, ask = place(2, "SELL", "1")
    check(status == 201, "ask accepted", (status, ask))
    ask_id = int(ask["orderId"])
    check(wait_until(lambda: any(f["type"] == "order" and int(f["order"]["orderId"]) == ask_id and
                                 f["order"]["status"] in ("OPEN", "NEW", "ACCEPTED") for f in clients[2].frames), 10),
          "the match engine's acceptance reaches the seller")
    # with the bridge frozen no fill can reach anybody
    os.kill(int(PIDS["bridge"]), signal.SIGSTOP)
    status, bid = place(1, "BUY", "0.4")
    time.sleep(2)
    frozen = (len(clients[1].fills), len(clients[2].fills))
    os.kill(int(PIDS["bridge"]), signal.SIGCONT)
    check(status == 201 and frozen == (0, 0), "with ct-bridge frozen the bid is taken and nobody gets a fill",
          (status, bid, frozen))
    check(wait_until(lambda: len(clients[1].fills) == 1 and clients[1].fills == clients[2].fills, 15, 0.005),
          "the fill reaches buyer and seller once the bridge goes on")
    status, order = http(gateway.public, f"/api/v2/orders/{ask_id}", user=2)
    check(status == 200 and order["filledQuantity"] == "0.4", "the ask shows 0.4 filled over REST", (status, order))
    status, reply = http(gateway.public, f"/api/v2/orders/{ask_id}", "DELETE", user=2, key=str(uuid.uuid4()))
    check(status in (200, 202) and wait_until(lambda: ask_id not in clients[2].conns[-1].orders, 10),
          "the rest of the ask is cancelled, seen on the stream", (status, reply))
    after, _ = balances()
    moved = {k: (after[k][0] - before[k][0], after[k][1]) for k in after if k[0] in (1, 2)}
    check(moved == {(1, 0): (-40 * FP, 0), (1, 1): (4 * FP // 10, 0), (2, 0): (40 * FP, 0), (2, 1): (-4 * FP // 10, 0)},
          "money moved exactly: 40 USD against 0.4 BTC, nothing locked", moved)


def round_trips(clients, n=50):
    done, took = 0, []
    for _ in range(n):
        place(2, "SELL", "0.1")
        have, began = len(clients[1].fills), time.time()
        place(1, "BUY", "0.1")
        if not wait_until(lambda: len(clients[1].fills) > have, 10, 0.001):
            break
        took.append((time.time() - began) * 1000)
        done += 1
    check(done == n, f"{n} more round trips, each filled", done)
    if took:
        took.sort()
        info(f"order sent -> fill at the user: median {took[len(took) // 2]:.0f} ms, worst {took[-1]:.0f} ms "
             "(test settings, shared machine)")


def load_through_both_elections():
    """Returns orderId -> (user, side, quantity, price), the dead members and the times of the deaths."""
    at = {}
    load.start(gateway.public)
    time.sleep(3)
    dead_me = me_leader()
    at["the match leader died"] = time.time()
    os.kill(int(PIDS[f"me{dead_me}"]), signal.SIGKILL)
    info(f"match leader {dead_me} killed: {load.answered.value} orders answered, {load.waiting.value} waiting")
    check(wait_until(lambda: me_leader() not in (None, dead_me), 60), "a new match leader")
    time.sleep(4)
    # the leader stops first, so that the orders sent to it stay without an answer; then it dies
    dead_core = core_leader()
    os.kill(int(PIDS[f"ae{dead_core}"]), signal.SIGSTOP)
    wait_until(lambda: load.waiting.value >= MIN_UNANSWERED, 5, 0.002)
    waiting, answered = load.waiting.value, load.answered.value
    at["the core leader died"] = time.time()
    os.kill(int(PIDS[f"ae{dead_core}"]), signal.SIGKILL)
    info(f"core leader {dead_core} killed: {answered} orders answered, {waiting} waiting")
    check(waiting >= MIN_UNANSWERED, f"the core leader died with {waiting} orders unanswered", waiting)
    check(wait_until(lambda: core_leader() not in (None, dead_core), 60), "a new core leader")
    elected = time.time()
    time.sleep(6)
    rows = load.stop()
    check(any(r["began"] > elected for r in rows), "the load ran on through the core's election")
    return orders_of(rows, at["the core leader died"], "the core leader died"), dead_me, dead_core, at


SNAPSHOTS = 3


def snapshots_taken(base, name, seen):
    """Adds each member's last snapshot position to seen (member -> positions) and returns the smallest count."""
    for i in range(3):
        position = metric(base + 100 * i + 6, name)
        if position and position > 0:
            seen.setdefault(i, set()).add(position)
    return min(len(seen.get(i, ())) for i in range(3))


def both_take_snapshots(when):
    core_seen, me_seen = {}, {}
    ok = wait_until(lambda: min(snapshots_taken(CORE_BASE, "core_snapshot_last_log_position", core_seen),
                                snapshots_taken(ME_BASE, "match_snapshot_last_log_position", me_seen)) >= SNAPSHOTS, 90)
    check(ok, f"{when}: every member of both engines took {SNAPSHOTS} snapshots under load", (core_seen, me_seen))


def restarted(member, base, index):
    """The member serves again, from a snapshot. Returns the line that says from which."""
    role = "core_cluster_role" if base == CORE_BASE else "match_cluster_role"
    text = "[SNAPSHOT] restored path=" if base == CORE_BASE else "[SNAPSHOT] loadSnapshot called"
    ok = wait_until(lambda: metric(base + 100 * index + 6, role) in (0, 2) and member.lines(text), 90)
    lines = member.lines(text)
    check(ok and "VIRTUAL_GENESIS" not in lines[-1], f"{member.name} is back from a snapshot: {lines[-1:]}",
          (member.alive(), metric(base + 100 * index + 6, role)))


def operator(*command):
    """The core's operator tool with the ADMIN key; returns its answer."""
    env = dict(os.environ, BRIDGE_CORE_CLUSTER_ADDRESSES="localhost,localhost,localhost",
               BRIDGE_CORE_PORT_BASE=str(CORE_BASE), BRIDGE_CORE_EGRESS_ENDPOINT=f"127.0.0.1:{free_port()}",
               CLUSTER_PORT_STRIDE="100",
               COREDUMP_DRIVER_MODE="external", AERON_DIR=args.driver_dir, CORE_AUTH_CREDENTIAL=session_it.ADMIN_KEY)
    r = subprocess.run(["java"] + session_it.JAVA_OPTS + ["-jar", args.core_bridge_jar, *command], env=env,
                       capture_output=True, text=True, timeout=120)
    info(f"{' '.join(command)}: exit {r.returncode} {r.stdout.strip() or r.stderr[-400:]}")
    answer = [line for line in r.stdout.splitlines() if line.startswith("{")]
    return r.returncode, (json.loads(answer[-1]) if answer else {})


MONEY_PART, OPERATORS_PART = 2, 4  # bits of core_start_check_open_parts; 1 is the match engine's


def core_metric(name):
    lead = core_leader()
    return None if lead is None else metric(CORE_BASE + 100 * lead + 6, name)


def no_order_is_taken():
    before = load.answered.value
    time.sleep(3)
    check(load.answered.value == before, "the core takes no order meanwhile", load.answered.value - before)


def pass_part(part, text):
    _, shown = operator("start-check-pass")
    choices = [c["confirm"] for c in shown.get("choices", [])]
    if check(len(choices) == 1 and choices[0].startswith(f"pass:{part}:"),
             f"{part} is all an operator can pass now", shown):
        check(operator("start-check-pass", choices[0])[0] == 0, text)


def pass_the_other_parts():
    """Every member started from its own disk, so the new leader's check is open until every part has passed."""
    both = MONEY_PART + OPERATORS_PART
    check(wait_until(lambda: core_metric("core_start_check_open_parts") == both, 60),
          "the match engine's part of the start check passed by itself, the money database's and the operator's are open",
          core_metric("core_start_check_open_parts"))
    no_order_is_taken()
    pass_part("MONEY", "the operator answers for the money database")
    check(wait_until(lambda: core_metric("core_start_check_open_parts") == OPERATORS_PART, 10),
          "that alone does not open the exchange", core_metric("core_start_check_open_parts"))
    no_order_is_taken()
    pass_part("OPERATOR", "the operator opens the exchange")


def snapshots_and_restarts():
    """Returns orderId -> (user, side, quantity, price), no dead members, and the times of the stops."""
    at, engines = {}, {}
    for i in range(3):
        engines[f"ae{i}"] = members[f"ae{i}"], CORE_BASE, i
        engines[f"me{i}"] = members[f"me{i}"], ME_BASE, i
    load.start(gateway.public)
    both_take_snapshots("at the start")
    reports = database.metric("start_check_reports_total") if database else 0
    # the member before the leader: it writes no shadow of its own and has to fetch one
    pair = [engines[f"ae{(core_leader() + 2) % 3}"], engines[f"me{(me_leader() + 2) % 3}"]]
    at["one member of each engine stopped"] = time.time()
    for member, base, i in pair:
        before = load.answered.value
        member.stop()
        check(wait_until(lambda: not member.alive(), 30), f"{member.name} stops when told to")
        time.sleep(3)
        check(load.answered.value > before, f"orders go on without {member.name}", load.answered.value - before)
        member.start()
        restarted(member, base, i)
    both_take_snapshots("after one member of each engine is back")
    # the core's leader freezes first, so that orders are without an answer when the stop reaches it
    lead = members[f"ae{core_leader()}"]
    os.kill(lead.pid, signal.SIGSTOP)
    waiting = wait_until(lambda: load.waiting.value >= MIN_UNANSWERED, 5, 0.002) and load.waiting.value
    at["all members stopped"] = stopped = time.time()
    for member, _, _ in engines.values():
        member.stop()
    os.kill(lead.pid, signal.SIGCONT)
    check(waiting, f"all members are told to stop with {waiting} orders unanswered", load.waiting.value)
    check(wait_until(lambda: not any(m.alive() for m, _, _ in engines.values()), 40), "all six members stop")
    for member, _, _ in engines.values():
        member.start()
    for member, base, i in engines.values():
        restarted(member, base, i)
    check(wait_until(lambda: core_leader() is not None and me_leader() is not None, 60),
          "both engines have a leader again")
    if database:
        database.answers_the_start_check(reports)
    else:
        pass_the_other_parts()
    answered, back = load.answered.value, None
    if wait_until(lambda: load.answered.value > answered + 40, 90):
        back = time.time() - stopped
    check(back, f"orders are answered again, {back or 0:.1f} s after the stop")
    both_take_snapshots("after the restart of all")
    return orders_of(load.stop(), stopped, "all members stopped"), None, None, at


def orders_of(rows, moment, what):
    """The end of the load: every request made exactly one order. Places two more orders that stay open."""
    ids = [r["order"] for r in rows if r["order"]]
    under_way = [r for r in rows if r["began"] < moment < r["ended"]]
    again = sum(len(r["answers"]) - 1 for r in rows)
    info(f"load: {len(rows)} keys, {again} requests sent again with their key, {len(under_way)} under way when "
         f"{what}, longest answer {max(r['ended'] - r['began'] for r in rows):.1f} s")
    check(len(ids) == len(rows) == len(set(ids)), f"{len(rows)} keys gave {len(rows)} different orders",
          [r for r in rows if not r["order"]][:3])
    check(wait_until(lambda: pending() == 0, 40), "no command pending in the core", pending())
    orders = {r["order"]: (r["user"], r["side"], FP // 10, 100 * FP) for r in rows if r["order"]}
    # two orders stay open, one of them partly filled: their holds must be what the journal leaves of them
    for user, side, qty, price in ((2, "SELL", "1", "100"), (1, "BUY", "0.3", "100"), (1, "BUY", "0.5", "99")):
        status, reply = place(user, side, qty, price)
        if check(status == 201, f"after the load: {side} {qty} at {price}", (status, reply)):
            orders[int(reply["orderId"])] = (user, side, units(qty), units(price))
    check(wait_until(lambda: pending() == 0, 20), "no command pending in the core again", pending())
    time.sleep(3)
    return orders


def journals_agree(dead_me, dead_core):
    """Returns the match trades, the core's order events and the filled quantity of each order."""
    trades = {m: match_journal(m) for m in range(3) if m != dead_me}
    trade = next(iter(trades.values()))
    check(trade and all(x == trade for x in trades.values()),
          f"the journals of the living match members hold the same {len(trade)} trades")
    legs, filled = {}, {}
    for t, (taker, maker, price, qty, taker_buys) in trade.items():
        legs[t, taker] = ("BUY" if taker_buys else "SELL", price, qty)
        legs[t, maker] = ("SELL" if taker_buys else "BUY", price, qty)
    for (_, order), (_, _, qty) in legs.items():
        filled[order] = filled.get(order, 0) + qty
    check(len(legs) == 2 * len(trade), "each trade has two different orders", len(legs))
    journals = {m: checks.core_journal(os.path.join(args.work, f"ae{m}")) for m in range(3) if m != dead_core}
    events = next(iter(journals.values()))
    check(events and all(x == events for x in journals.values()) and list(events) == list(range(1, len(events) + 1)),
          f"the order journals of the living core members are the same {len(events)} events without a hole",
          {m: len(x) for m, x in journals.items()})
    fills = [e for e in events.values() if e["kind"] == checks.FILL]
    check(len(fills) == len(legs) and
          {(e["trade"], e["order"]): (e["side"], e["price"], e["qty"]) for e in fills} == legs,
          f"the core booked each of the {len(legs)} legs once, with its side, price and quantity", len(fills))
    booked = {}
    for e in fills:
        booked[e["order"]] = max(booked.get(e["order"], 0), e["filled"])
    check(booked == filled, f"the filled quantity of each of {len(filled)} orders is the sum of its trades")
    _, answer = session_it.probe(args, "order-events", **{"from": 0})
    answered = (answer or {}).get("events", [])
    first = min((e["seq"] for e in answered), default=0)  # the core answers with the newest events only
    check(answered and {(e["seq"], e["order"], e["trade"]) for e in fills if e["seq"] >= first} ==
          {(e["seq"], e["order"], e["trade"]) for e in answered if e["kind"] == "FILL"},
          f"the core answers with the fills of its journal, from event {first} on")
    return trade, events, filled


def compare_streams(events, groups, at):
    for name, clients in groups.items():
        wait_until(lambda: all(c.conns[-1].last_seq >= len(events) for c in clients.values()), 20)
        time.sleep(1)
        for user, c in clients.items():
            conns = [x.frames for x in c.conns]
            save(f"{name.replace(' ', '-')}-user{user}.json", dict(closes=c.closes, conns=conns, resumes=c.resumes))
            wrong, n = checks.against(events, user, conns, c.resumes)
            check(not wrong, f"{name}, user {user}: every fill once and in order, no event of an order lost, over "
                             f"{len(conns)} connection(s) {n}", wrong)
            check(not any(x.resyncs for x in c.conns), f"{name}, user {user}: no resync")
            if c.broken:
                check(min(c.cuts.values()) >= MIN_CUTS and n["only_from_the_repeat"] >= MIN_CUTS and
                      n["repeated_and_dropped"] >= MIN_CUTS,
                      f"{name}, user {user}: cut {c.cuts['order']} times between the two messages and {c.cuts['fill']} "
                      f"times after both; {n['only_from_the_repeat']} fills came only because they are sent again", n)
                continue
            frames = sorted(c.frames, key=lambda f: f["_at"])
            for what, moment in at.items():
                info(f"{name}, user {user}, in the 10 s after {what}: {checks.bursts(frames, moment, moment + 10)}")


def money_is_what_the_journals_say(before, orders, trade, filled):
    after, dump = balances()
    save("core-money.json", dump)
    paid = sum(price * qty // FP for _, _, price, qty, _ in trade.values())
    base = sum(t[3] for t in trade.values())
    holds, locked = {}, {(user, asset): 0 for user in (1, 2) for asset in (0, 1)}
    for order, (user, side, qty, price) in orders.items():
        rest = qty - filled.get(order, 0)
        if rest:
            holds[order] = rest if side == "SELL" else price * rest // FP
            locked[user, 1 if side == "SELL" else 0] += holds[order]
    core_holds = {h["order"]: h["remaining"] for h in dump.get("holds", [])}
    check(len(holds) >= 2 and core_holds == holds,
          f"the holds are what the journal leaves of the {len(holds)} open orders", core_holds)
    moved = {(1, 0): -paid, (1, 1): base, (2, 0): paid, (2, 1): -base}
    seen = {k: (sum(after[k]) - sum(before[k]), after[k][1]) for k in after if k[0] in (1, 2)}
    check(seen == {k: (moved[k], locked[k]) for k in moved},
          f"every balance moved by the trades and by nothing else ({paid / FP:g} USD, {base / FP:g} BTC)", seen)
    for asset in (0, 1):
        total = [sum(sum(v) for k, v in b.items() if k[1] == asset) for b in (before, after)]
        check(total[0] == total[1], f"no money appeared or vanished in asset {asset}", total)
    _, open_orders = session_it.probe(args, "order-dump")
    check({o["order"]: o["filled"] for o in open_orders["orders"]} == {o: filled.get(o, 0) for o in holds},
          "exactly the orders the journal left open are open", open_orders["orders"][:4])


# ---------------------------------------------------------------- the run

def supervise():
    """What the units of the services do: a service that ended is started again, unless it refused its settings."""
    while not over.is_set():
        for m in [members["bridge"], members["forwarder"]] + ([database.projector] if database else []):
            if not m.alive() and not (m.process and m.process.returncode == 78):
                with open(m.log, errors="replace") as f:
                    last = f.read().splitlines()[-1:]
                info(f"{m.name} ended itself and is started again: {last}")
                m.start()
        over.wait(1)


members = {name: Member(name, pid) for name, pid in PIDS.items()}
over = threading.Event()
processes, users = [], []
database = None
try:
    gateway = Gateway()
    processes.append(gateway)
    stream = DefaultStream(args, "stream", 91)
    processes.append(stream)
    small = stream_it.Stream(args, "stream-small-queue", 92)
    processes.append(small)
    if not check(wait_until(lambda: stream_it.admin_get(gateway.admin, "/ready")[0] == 200 and
                            stream.ready()[0] == 200 and small.ready()[0] == 200, 60),
                 "the gateway and both streams are ready",
                 (stream_it.admin_get(gateway.admin, "/ready"), stream.ready(), small.ready())):
        sys.exit(1)
    if args.projector_jar:
        database = MoneyDatabase()
        if not database.ready():
            sys.exit(1)
    start, _ = balances()
    groups = {"default queue": {u: User(stream.ws, u, "default queue") for u in (1, 2)},
              "queue of 64": {u: User(small.ws, u, "queue of 64") for u in (1, 2)},
              "broken network": {u: User(stream.ws, u, "broken network", broken=True) for u in (1, 2)}}
    users = [c for clients in groups.values() for c in clients.values()]
    check(wait_until(lambda: all(c.conns[0].snapshots and c.conns[0].balance_snapshots for c in users), 20),
          "every client is subscribed")
    one_order_each_side(groups["default queue"])
    round_trips(groups["default queue"])
    if args.story == "elections":
        placed, match_dead, core_dead, times = load_through_both_elections()
    else:
        threading.Thread(target=supervise, daemon=True).start()
        placed, match_dead, core_dead, times = snapshots_and_restarts()
    match_trades, core_events, filled_of = journals_agree(match_dead, core_dead)
    compare_streams(core_events, groups, times)
    for name, s in (("default queue", stream), ("queue of 64", small)):
        info(f"{name}: at most {s.m('ws_queue_high_water')} messages waited for one connection")
    check(not any(c.closes for c in groups["default queue"].values()),
          "with the default queue no connection was closed",
          [c.closes for c in groups["default queue"].values()])
    closes = [x for c in groups["queue of 64"].values() for x in c.closes]
    check(all(x["code"] == 4001 for x in closes), f"the queue of 64 closed {len(closes)} connection(s), each with 4001",
          closes)
    money_is_what_the_journals_say(start, placed, match_trades, filled_of)
    if database:
        database.holds_what_the_core_holds(match_trades)
    check(metric(BRIDGE_PORT, "bridge_halted") == 0, "ct-bridge is not halted")
finally:
    for c in users:
        c.stop = True
    load.done.set()
    over.set()
    for p in processes:
        p.stop()
    for m in list(members.values()) + ([database.projector, database.server] if database else []):
        m.kill()
print("ORDER PATH " + (f"FAIL {bad}" if bad else "PASS"), flush=True)
sys.exit(1 if bad else 0)
