# RNS: `Link.request()` can lose the answer to a request

> Investigated and written with machine assistance: Claude Code, model claude-opus-5-6, 2026-12-23. This covers the
> text, the script and the candidate change. Not yet reviewed by a person. See "Reporting it" before sending any of
> it to the Reticulum project.

**Status:** confirmed in RNS 1.6.2 (`88bbf939`), the newest version on GitHub on 2026-12-23. Not reported upstream.

## Summary

`Link.request()` sends the request first and adds it to the link's list of pending requests afterwards. An answer that
arrives in between matches nothing in that list and is dropped without a log line. The caller's `failed_callback` then
runs when the request times out, although the answer had arrived.

| | |
| --- | --- |
| Affected | RNS 1.6.2 and 1.6.1 by test or reading; the send-then-register order is there since requests were added (commit `1dc66550`, 2021-08-20, first tagged in 0.2.2) |
| Needs | A fast peer (same machine or LAN) and a requesting program with another busy Python thread |
| Effect | A request that was answered is reported as failed, after 11.5 to 12 s with the default timeout |
| Not affected | Slow links such as LoRa in practice: the answer takes far longer than the gap. No security effect was found |

## Cause

Line numbers are for `RNS/Link.py` in 1.6.2.

1. `request()` calls `request_packet.send()` (line 607). The packet is on its way when this returns.
2. Only then does it create the `RequestReceipt` (line 612), whose constructor ends with
   `self.link.pending_requests.append(self)` (line 1487).
3. The answer is handled on other threads. `handle_response()` (line 970) looks for the request id in
   `pending_requests`. With no match, the loop ends and nothing happens: no log, no retry, nothing kept.

Between 1 and 2 the calling thread must get Python's global interpreter lock back. A busy thread can hold it for the
switch interval, 5 ms by default. An answer over loopback or a LAN can be quicker than that.

Two related paths have the same order:

- An answer sent as a resource: its advertisement is matched against `pending_requests` in the same way (line 1168) and
  ignored without a match. Found by reading; not tested.
- A request too large for one packet: `RNS.Resource(...)` starts sending from its constructor (line 618), before the
  receipt exists (line 620). Tested, see below. The receipt also sets the resource's callback only at that point, so a
  transfer that has already finished would not report back. That part was found by reading and not seen.

## Reproducing it

Both ends are RNS 1.6.2 over TCP on 127.0.0.1; Python 3.12.3, Linux 6.8, 8 cores. Save the script below as `repro.py`:

```sh
PYTHONPATH=/path/to/Reticulum python3 repro.py busy
PYTHONPATH=/path/to/Reticulum python3 repro.py idle
PYTHONPATH=/path/to/Reticulum python3 repro.py delay
```

`busy` and `idle` run RNS as it is. `delay` adds a 50 ms pause between sending and registering, to show the cause.
Expected: every request answered. Output here:

```text
RNS 1.6.2, idle: 1000 requests, 1000 answered, 0 reported as failed
RNS 1.6.2, delay: 20 requests, 0 answered, 20 reported as failed
RNS 1.6.2, busy: 300 requests, 264 answered, 36 reported as failed
```

The rate in `busy` depends on scheduling, so one run proves little; it varied from 0.25 % to 15 %:

| Run | RNS 1.6.2: answers lost | With the candidate change |
| --- | --- | --- |
| Busy client, 32 byte requests, all runs | 197 of 2350 (every run lost at least one) | 0 of 2200 |
| The same, only the runs made side by side | 56 of 1200 | 0 of 1200 |
| Busy client, 2000 byte requests (sent as a resource) | 8 of 60 | 0 of 40 |
| Idle client | 0 of 3000 | 0 of 1000 |
| 50 ms pause after sending | 20 of 20, three times | 0 of 20, twice |

In the runs that also watched `handle_response()`, the number of answers that arrived without a registered request was
exactly the number of failed requests. Runs without that hook lost answers too, so the hook is not the cause.

```python
"""Link.request() loses answers that arrive before the request is registered.

    python3 repro.py busy     unmodified RNS, one busy thread in the client (default)
    python3 repro.py idle     unmodified RNS, idle client
    python3 repro.py delay    50 ms pause between sending and registering

Needs only RNS on the Python path. Uses TCP on 127.0.0.1 and temporary folders."""
import os, subprocess, sys, tempfile, threading, time
import RNS

PORT = 46999

def start(interface):
    folder = tempfile.mkdtemp()
    with open(folder+"/config", "w") as f:
        f.write("[reticulum]\nenable_transport = No\nshare_instance = No\n[interfaces]\n[[Test]]\nenabled = yes\n"+interface)
    RNS.Reticulum(configdir=folder, loglevel=RNS.LOG_ERROR)

def server():
    start(f"type = TCPServerInterface\nlisten_ip = 127.0.0.1\nlisten_port = {PORT}\n")
    destination = RNS.Destination(RNS.Identity(), RNS.Destination.IN, RNS.Destination.SINGLE, "racetest", "server")
    destination.register_request_handler("/echo", response_generator=lambda path, data, request_id, link_id, identity, at: data,
                                         allow=RNS.Destination.ALLOW_ALL)
    print(destination.hash.hex(), flush=True)
    while True: time.sleep(1)

def client(mode, address):
    start(f"type = TCPClientInterface\ntarget_host = 127.0.0.1\ntarget_port = {PORT}\n")
    while not RNS.Transport.has_path(address):
        RNS.Transport.request_path(address)
        time.sleep(1)
    link = RNS.Link(RNS.Destination(RNS.Identity.recall(address), RNS.Destination.OUT, RNS.Destination.SINGLE, "racetest", "server"))
    while link.status != RNS.Link.ACTIVE: time.sleep(0.05)
    time.sleep(0.5)

    if mode == "delay":
        receipt = sys.modules["RNS.Link"].RequestReceipt if hasattr(sys.modules["RNS.Link"], "RequestReceipt") else RNS.RequestReceipt
        original = receipt.__init__
        def delayed(self, *args, **kwargs):
            time.sleep(0.05)
            original(self, *args, **kwargs)
        receipt.__init__ = delayed

    if mode == "busy":
        def spin():
            while True: pass
        threading.Thread(target=spin, daemon=True).start()

    count = {"busy": 300, "idle": 1000, "delay": 20}[mode]
    answered = failed = 0
    for _ in range(count):
        done, result = threading.Event(), []
        link.request("/echo", data=os.urandom(32), timeout=1,
                     response_callback=lambda r: (result.append(True), done.set()),
                     failed_callback=lambda r: (result.append(False), done.set()))
        done.wait(10)
        if result and result[0]: answered += 1
        else: failed += 1
    print(f"RNS {RNS.__version__}, {mode}: {count} requests, {answered} answered, {failed} reported as failed", flush=True)

if __name__ == "__main__":
    if sys.argv[1:] == ["server"]: server()
    mode = sys.argv[1] if len(sys.argv) > 1 else "busy"
    process = subprocess.Popen([sys.executable, os.path.abspath(__file__), "server"], stdout=subprocess.PIPE, text=True)
    try: client(mode, bytes.fromhex(process.stdout.readline().strip()))
    finally: process.kill()
    os._exit(0)
```

## Proposed solution

Register first, then send. The request id is known before anything is sent: for a packet it is the truncated hash,
available after `pack()`; for a resource it is the hash of the packed request.

1. Pack the request and take its id.
2. Create the `RequestReceipt` with that id, which adds it to `pending_requests`.
3. Send. If `send()` returns `False` or raises, remove the receipt again, and return `False` or raise as now.
4. Attach the packet receipt, its timeout and its timeout callback. If the answer came first, mark the packet receipt as
   delivered, as `response_received()` does otherwise.
5. For a resource, pass the receipt's callback to the `RNS.Resource` constructor instead of setting it afterwards.

`Link.request()` keeps its arguments and return values. The constructor of `RequestReceipt` changes, but its
documentation says that it is never to be instantiated manually. One visible difference: a response callback can run
before `request()` has returned, so a program that uses the returned receipt inside its callback should use the
callback's argument.

Also useful, whichever solution is chosen: log an answer that matches no pending request, at debug level.

### Alternatives

| Option | Why it is second choice |
| --- | --- |
| A lock held over sending and registering, and taken by `handle_response()` | Small, but the resource advertisement path would wait on the receiving thread, and callbacks must run outside the lock |
| Keep unmatched answers for a moment and check them when registering | Needs limits in size and time, and keeps data that nobody asked for |
| Wait and retry in `handle_response()` | Still a guess about timing |

### A regression test

Make the gap wide on purpose, as `delay` does: pause right after the request is sent and require the answer to arrive.
It fails every time on 1.6.2 and does not depend on scheduling. RNS's own `tests/` contain no call of `Link.request()`.

### Candidate change

This is what the right-hand column was measured with. It is a proof that the approach works, not a finished patch.
RNS's `tests.link` gives the same result with and without it on this computer: 16 tests, one skipped, one failure
(`test_03a_packets`) in both. It was not tested through a shared instance, over other interfaces, or with answers sent as resources.

```diff
# Generated with Claude Code, claude-opus-5-6. Not reviewed.
--- a/RNS/Link.py
+++ b/RNS/Link.py
@@ -603,23 +603,35 @@
             timeout = self.rtt * self.traffic_timeout_factor + RNS.Resource.RESPONSE_MAX_GRACE_TIME*1.125
 
         if len(packed_request) <= self.mdu:
-            request_packet   = RNS.Packet(self, packed_request, RNS.Packet.DATA, context = RNS.Packet.REQUEST)
-            packet_receipt   = request_packet.send()
-
-            if packet_receipt == False: return False
-            else:
-                packet_receipt.set_timeout(timeout)
-                return RequestReceipt(self, packet_receipt=packet_receipt, response_callback=response_callback,
-                                      failed_callback=failed_callback, progress_callback=progress_callback, timeout=timeout,
-                                      request_size=len(packed_request), max_response_size=max_response_size)
+            request_packet = RNS.Packet(self, packed_request, RNS.Packet.DATA, context = RNS.Packet.REQUEST)
+            request_packet.pack()
+            request_id = request_packet.getTruncatedHash()
         else:
+            request_packet = None
             request_id = RNS.Identity.truncated_hash(packed_request)
-            RNS.log("Sending request "+RNS.prettyhexrep(request_id)+" as resource.", RNS.LOG_DEBUG)
-            request_resource = RNS.Resource(packed_request, self, request_id = request_id, is_response = False, timeout = timeout)
 
-            return RequestReceipt(self, resource=request_resource, response_callback=response_callback,
-                                  failed_callback=failed_callback, progress_callback=progress_callback, timeout=timeout,
-                                  request_size=len(packed_request), max_response_size=max_response_size)
+        # Register before sending: the response can arrive before send() returns
+        request_receipt = RequestReceipt(self, request_id=request_id, response_callback=response_callback,
+                                         failed_callback=failed_callback, progress_callback=progress_callback, timeout=timeout,
+                                         request_size=len(packed_request), max_response_size=max_response_size)
+
+        try:
+            if request_packet != None:
+                packet_receipt = request_packet.send()
+                if packet_receipt == False:
+                    request_receipt.unregister()
+                    return False
+                packet_receipt.set_timeout(timeout)
+                request_receipt.attach_packet_receipt(packet_receipt)
+            else:
+                RNS.log("Sending request "+RNS.prettyhexrep(request_id)+" as resource.", RNS.LOG_DEBUG)
+                request_receipt.resource = RNS.Resource(packed_request, self, request_id = request_id, is_response = False, timeout = timeout,
+                                                        callback = request_receipt.request_resource_concluded)
+        except Exception:
+            request_receipt.unregister()
+            raise
+
+        return request_receipt
 
     def update_mdu(self):
         self.mdu = self.mtu - RNS.Reticulum.HEADER_MAXSIZE - RNS.Reticulum.IFAC_MIN_SIZE
@@ -1443,22 +1455,13 @@
     RECEIVING = 0x03
     READY     = 0x04
 
-    def __init__(self, link, packet_receipt=None, resource=None, response_callback=None, failed_callback=None,
+    def __init__(self, link, request_id=None, response_callback=None, failed_callback=None,
                  progress_callback=None, timeout=None, request_size=None, max_response_size=None):
 
-        self.packet_receipt = packet_receipt
-        self.resource = resource
+        self.packet_receipt = None
+        self.resource = None
         self.started_at = None
-
-        if self.packet_receipt != None:
-            self.hash = packet_receipt.truncated_hash
-            self.packet_receipt.set_timeout_callback(self.request_timed_out)
-            self.started_at = time.time()
-
-        elif self.resource != None:
-            self.hash = resource.request_id
-            resource.set_callback(self.request_resource_concluded)
-        
+        self.hash = request_id
         self.link                   = link
         self.request_id             = self.hash
         self.request_size           = request_size
@@ -1486,6 +1489,19 @@
 
         self.link.pending_requests.append(self)
 
+    def unregister(self):
+        if self in self.link.pending_requests: self.link.pending_requests.remove(self)
+
+    def attach_packet_receipt(self, packet_receipt):
+        self.packet_receipt = packet_receipt
+        if self.started_at == None: self.started_at = self.sent_at
+        packet_receipt.set_timeout_callback(self.request_timed_out)
+        if self.status in [RequestReceipt.RECEIVING, RequestReceipt.READY]:
+            # The response came first, and so proves delivery of the request
+            packet_receipt.status = RNS.PacketReceipt.DELIVERED
+            packet_receipt.proved = True
+            packet_receipt.concluded_at = time.time()
+
     def request_resource_concluded(self, resource):
         if resource.status == RNS.Resource.COMPLETE:
             RNS.log("Request "+RNS.prettyhexrep(self.request_id)+" successfully sent as resource.", RNS.LOG_DEBUG)
```

## Until it is fixed

- Retry a failed request if doing it twice is harmless.
- Keep long computations out of the threads of a program that sends requests.
- `tests/git_pages_client.py` in this repository holds back an early answer until its request is registered. That
  relies on RNS internals and is meant for tests only.

## Reporting it

The Reticulum repository on GitHub has its issue tracker turned off. Its `Contributing.md` (1.6.2) says:

- Bugs go to the maintainer over LXMF or, if that is not possible, by email. The developers' forums and RRC channels
  on the network also take detailed reports. "There is no way to report issues or request features over the internet."
- Material made with AI tools is almost always refused, reports included. From people who are not known contributors it
  is considered only with the complete session log. Its use must always be disclosed, with the tool, the model and the
  reviewer.

So this file should not be sent as it is. A report that fits those rules is one written by a person, in their own words,
after running the script and reading the cited lines, and saying that a tool helped to find the problem.
