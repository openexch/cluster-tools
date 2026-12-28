# SPDX-License-Identifier: Apache-2.0
"""Many callers that place orders at once, in a process of their own so that they take no time from the clients that
read the streams. An order without an answer is sent again with its key."""

import json
import multiprocessing
import threading
import time
import uuid

CTX = multiprocessing.get_context("fork")
CALLERS = 40


class Load:
    def __init__(self, http, path):
        self.http, self.path = http, path
        self.port, self.waiting, self.answered = CTX.Value("i", 0), CTX.Value("i", 0), CTX.Value("i", 0)
        self.done = CTX.Event()
        self.process = CTX.Process(target=self.run, daemon=True)
        self.process.start()

    def start(self, port):
        self.port.value = port

    def stop(self):
        """Ends the load; one row per key."""
        self.done.set()
        self.process.join(150)
        with open(self.path) as f:
            return json.load(f)

    def run(self):
        while not self.port.value:
            time.sleep(0.02)
        rows, lock = [], threading.Lock()

        def place(user, side):
            key, began, answers, order_id = str(uuid.uuid4()), time.time(), [], None
            order = {"marketId": "1", "side": side, "type": "LIMIT", "timeInForce": "GTC", "price": "100",
                     "quantity": "0.1"}
            while time.time() < began + 90:
                status, reply = self.http(self.port.value, "/api/v2/orders", "POST", order, user=user, key=key,
                                          timeout=10)
                answers.append([status, (reply or {}).get("code"), (reply or {}).get("reason")])
                if status in (200, 201):
                    order_id = int(reply["orderId"])
                    break
                if status not in (0, 429, 503, 504):
                    break
                time.sleep(0.2)
            return dict(key=key, user=user, side=side, began=began, ended=time.time(), order=order_id, answers=answers)

        def caller(k):
            side, user = (("BUY", 1), ("SELL", 2))[k % 2]
            time.sleep(k * 0.25 / CALLERS)
            while not self.done.is_set():
                with self.waiting.get_lock():
                    self.waiting.value += 1
                row = place(user, side)
                with self.waiting.get_lock():
                    self.waiting.value -= 1
                with self.answered.get_lock():
                    self.answered.value += 1
                with lock:
                    rows.append(row)
                time.sleep(0.25)

        threads = [threading.Thread(target=caller, args=(k,)) for k in range(CALLERS)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        with open(self.path, "w") as f:
            json.dump(rows, f)
