#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""End-to-end tests of meshzerod against the fake radio.

The reference Python client is the API consumer where its behaviour is what
matters; a bare client (RawClient) is used where the test needs to see exactly
which frames one connection was sent.

    pip install meshtastic
    tests/test_proxy.py build/host/meshzerod
"""
import os
import random
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from meshtastic.protobuf import channel_pb2, mesh_pb2, portnums_pb2
from meshtastic.tcp_interface import TCPInterface
from pubsub import pub

ROOT = Path(__file__).resolve().parent.parent
BASE_PORT = 4425
MY_NUM = 0x4D5A0001
ANNA = 0xA1B2C301
BROADCAST = 0xFFFFFFFF
NETWORK_ADDR = "127.0.0.2"  # stands in for the address other devices would use
MAX_CLIENTS = 16            # kMaxClients in src/daemon/main.cpp
RESERVED_LOCAL = 2          # kReservedLocalSlots


def wait_for(predicate, timeout=10.0, what="condition"):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return
        time.sleep(0.05)
    raise AssertionError("timed out waiting for " + what)


def can_connect(host, port):
    try:
        socket.create_connection((host, port), timeout=1).close()
        return True
    except OSError:
        return False


class Rig:
    """A fake radio with a meshzerod in front of it, on ports of their own."""

    count = 0

    def __init__(self, daemon, radio_args=(), env=None):
        self.daemon = daemon
        self.radio_port = BASE_PORT + 2 * Rig.count
        self.api_port = self.radio_port + 1
        Rig.count += 1
        self.work = tempfile.mkdtemp(prefix="mzproxy")
        self.state = os.path.join(self.work, "state")  # left for the daemon to create
        self.events = os.path.join(self.work, "radio-events.log")
        self.log = os.path.join(self.work, "proxy.log")
        self.radio_args = list(radio_args)
        self.env = dict(os.environ, MESHZERO_STATE_DIR=self.state, **(env or {}))
        self.radio = None
        self.start_radio()
        self.proxy = subprocess.Popen(
            [daemon, "serve", "--listen", NETWORK_ADDR, "--port", str(self.api_port), "--radio-port", str(self.radio_port)],
            env=self.env, stdout=subprocess.DEVNULL, stderr=open(self.log, "w"))
        wait_for(lambda: "radio ready" in self.proxy_log(), what="the proxy to sync with the radio")

    def start_radio(self):
        self.radio = subprocess.Popen(
            [sys.executable, str(ROOT / "tools/fakeradio.py"), "--port", str(self.radio_port), "--quiet-mesh",
             "--event-log", self.events] + self.radio_args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1.0)

    def stop_radio(self):
        self.radio.terminate()
        self.radio.wait(timeout=5)

    def proxy_log(self):
        return Path(self.log).read_text()

    def radio_events(self, prefix=""):
        """What the fake radio saw, one event per line: 'want_config', 'heartbeat N', 'packet PORT ID', 'admin NAME'."""
        if not os.path.exists(self.events):
            return []
        return [line for line in Path(self.events).read_text().splitlines() if line.startswith(prefix)]

    def cli(self, *args):
        subprocess.run([self.daemon] + list(args), env=self.env, check=True, stdout=subprocess.DEVNULL)

    def close(self):
        self.proxy.terminate()
        self.radio.terminate()
        self.proxy.wait(timeout=5)
        self.radio.wait(timeout=5)


class RawClient:
    """A bare API client: frames in, frames out, and nothing done behind the test's back."""

    def __init__(self, port, host="127.0.0.1"):
        self.sock = socket.create_connection((host, port), timeout=5)
        self.sock.settimeout(None)
        self.frames = []
        self.closed = False
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self):
        buffer = b""
        while True:
            try:
                chunk = self.sock.recv(4096)
            except OSError:
                chunk = b""
            if not chunk:
                self.closed = True
                return
            buffer += chunk
            while True:
                start = buffer.find(b"\x94\xc3")
                if start < 0 or len(buffer) < start + 4:
                    break
                length = struct.unpack(">H", buffer[start + 2:start + 4])[0]
                if len(buffer) < start + 4 + length:
                    break
                self.frames.append(mesh_pb2.FromRadio.FromString(buffer[start + 4:start + 4 + length]))
                buffer = buffer[start + 4 + length:]

    def send(self, to_radio):
        data = to_radio.SerializeToString()
        self.sock.sendall(b"\x94\xc3" + struct.pack(">H", len(data)) + data)

    def matching(self, predicate):
        return [f for f in list(self.frames) if predicate(f)]

    def wait_frame(self, predicate, timeout=5.0, what="a frame"):
        wait_for(lambda: self.matching(predicate), timeout, what)
        return self.matching(predicate)[0]

    def sync(self, timeout=10.0):
        """Asks for the configuration and returns the frames that made it up."""
        nonce = random.randrange(1, 60000)
        first = len(self.frames)
        self.send(mesh_pb2.ToRadio(want_config_id=nonce))
        self.wait_frame(lambda f: f.config_complete_id == nonce, timeout, "the configuration")
        return list(self.frames)[first:]

    def served(self, timeout=10.0):
        """Whether the service took this connection, as opposed to closing it straight away."""
        try:
            self.sync(timeout)
            return True
        except (AssertionError, OSError):
            return False

    def send_packet(self, portnum, payload=b"", to=BROADCAST, packet_id=None, **fields):
        packet = mesh_pb2.MeshPacket(to=to, id=packet_id or random.randrange(1, 1 << 32), hop_limit=3, **fields)
        packet.decoded.portnum = portnum
        packet.decoded.payload = payload
        self.send(mesh_pb2.ToRadio(packet=packet))
        return packet.id

    def control(self, request):
        """A request to the MeshZero service itself; only honoured from this device."""
        self.send_packet(portnums_pb2.PRIVATE_APP, ("mz:" + request).encode(), to=0)

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


# --------------------------------------------------------------------- tests


def test_multiplexing(daemon):
    rig = Rig(daemon)
    clients = []
    received = []

    def on_text(packet, interface):  # pubsub keeps only a weak reference, so this must be a named function
        received.append((interface, packet))

    pub.subscribe(on_text, "meshtastic.receive.text")
    try:
        # Two clients at once: the radio alone would drop the first one.
        a = TCPInterface("127.0.0.1", portNumber=rig.api_port)
        b = TCPInterface("127.0.0.1", portNumber=rig.api_port)
        clients += [a, b]
        for client in (a, b):
            assert client.myInfo.my_node_num == MY_NUM, "wrong node number"
            assert len(client.nodes) == 9, "expected 9 nodes, got %d" % len(client.nodes)
            assert client.localNode.channels[1].settings.name == "Friends"
            assert client.localNode.localConfig.lora.hop_limit == 3
        print("ok: two simultaneous clients received the full configuration")

        # A message sent by one client is shown to the other.
        b.sendText("ping from b")
        wait_for(lambda: any(i is a and p["decoded"]["text"] == "ping from b" for i, p in received), what="echo to client a")
        assert not any(i is b and p["decoded"]["text"] == "ping from b" for i, p in received), "sender got its own echo"
        echoed = next(p for i, p in received if i is a)
        assert echoed["from"] == MY_NUM
        print("ok: text sent by one client is echoed to the other only")

        # ... and recorded with its acknowledgement for the on-device UI.
        log = Path(rig.state) / "messages.log"
        wait_for(lambda: log.exists() and "\nA\t" in log.read_text(), what="ack in history")
        lines = log.read_text().splitlines()
        message = next(line.split("\t") for line in lines if line.startswith("M\t"))
        assert message[-1] == "ping from b" and message[6] == "1", message
        ack = next(line.split("\t") for line in lines if line.startswith("A\t"))
        assert ack[1] == message[2] and ack[2] == "3", ack  # implicit ack for a broadcast
        print("ok: message and acknowledgement recorded in the history")

        # A settings change through one client reaches clients that connect later.
        channel = b.localNode.channels[2]
        channel.role = channel_pb2.Channel.Role.SECONDARY
        channel.settings.name = "Hiking"
        channel.settings.psk = bytes(range(32))
        b.localNode.writeChannel(2)
        time.sleep(3.0)
        c = TCPInterface("127.0.0.1", portNumber=rig.api_port)
        clients.append(c)
        assert c.localNode.channels[2].settings.name == "Hiking", "late client did not see the new channel"
        print("ok: configuration cache refreshed after a settings change")

        # Other devices are kept out until network access is turned on.
        assert not can_connect(NETWORK_ADDR, rig.api_port), "API reachable from the network by default"
        a.sendData(b"mz:net=1", destinationId=0, portNum=256)
        wait_for(lambda: can_connect(NETWORK_ADDR, rig.api_port), what="network access to open")
        assert can_connect("127.0.0.1", rig.api_port), "local access lost when network access was turned on"
        remote = TCPInterface(NETWORK_ADDR, portNumber=rig.api_port)
        clients.append(remote)
        assert remote.myInfo.my_node_num == MY_NUM
        # A client that is not on this device cannot change the setting.
        remote.sendData(b"mz:net=0", destinationId=0, portNum=256)
        time.sleep(1.5)
        assert can_connect(NETWORK_ADDR, rig.api_port), "a remote client turned network access off"
        rig.cli("network", "off")
        wait_for(lambda: not can_connect(NETWORK_ADDR, rig.api_port), what="network access to close")
        assert can_connect("127.0.0.1", rig.api_port)
        clients.remove(remote)
        remote.close()
        print("ok: network access is off by default and can be switched on and off")

        # Clients come and go without disturbing the others.
        b.close()
        clients.remove(b)
        a.sendText("still here")
        wait_for(lambda: any(i is c and p["decoded"]["text"] == "still here" for i, p in received), what="echo after a client left")
        print("ok: remaining clients keep working after one disconnects")

        # The history is private: the state directory and what is in it are for
        # the service and its group, nobody else.
        a.sendData(b"mz:bg=1", destinationId=0, portNum=256)
        wait_for(lambda: (Path(rig.state) / "background").exists(), what="the background setting to be saved")
        assert stat.S_IMODE(os.stat(rig.state).st_mode) & 0o027 == 0, "state directory open to others"
        assert stat.S_IMODE(os.stat(log).st_mode) == 0o640, "history mode is %o" % stat.S_IMODE(os.stat(log).st_mode)
        for name in ("network-access", "background"):
            mode = stat.S_IMODE(os.stat(Path(rig.state) / name).st_mode)
            assert mode & 0o137 == 0, "%s mode is %o" % (name, mode)
        print("ok: history and settings files are closed to other users")
    finally:
        pub.unsubscribe(on_text, "meshtastic.receive.text")
        for client in clients:
            try:
                client.close()
            except Exception:  # noqa: BLE001 - best effort during teardown
                pass
        rig.close()


def test_client_limit(daemon):
    rig = Rig(daemon)
    clients = []
    try:
        first = RawClient(rig.api_port)
        clients.append(first)
        assert first.served()
        first.control("net=1")
        wait_for(lambda: can_connect(NETWORK_ADDR, rig.api_port), what="network access to open")
        time.sleep(0.3)  # let the probe connection above go away

        # Other devices can fill every slot but the reserved ones.
        for _ in range(MAX_CLIENTS - RESERVED_LOCAL - len(clients)):
            remote = RawClient(rig.api_port, NETWORK_ADDR)
            clients.append(remote)
            assert remote.served(), "a remote client was refused below the limit"
        refused = RawClient(rig.api_port, NETWORK_ADDR)
        wait_for(lambda: refused.closed, 3.0, "the connection over the limit to be closed")
        refused.close()

        # A slot that is given up can be taken again.
        clients.pop(1).close()
        time.sleep(0.5)
        again = RawClient(rig.api_port, NETWORK_ADDR)
        clients.append(again)
        assert again.served(), "a freed slot was not reusable"

        # This device still gets in, up to the hard limit.
        for _ in range(RESERVED_LOCAL):
            local = RawClient(rig.api_port)
            clients.append(local)
            assert local.served(), "this device was refused although slots are reserved for it"
        refused = RawClient(rig.api_port)
        wait_for(lambda: refused.closed, 3.0, "the local connection over the limit to be closed")
        refused.close()
        assert len(clients) == MAX_CLIENTS and not any(c.closed for c in clients), "an existing client was dropped"
        print("ok: at most %d clients, with %d slots kept for this device" % (MAX_CLIENTS, RESERVED_LOCAL))
    finally:
        for client in clients:
            client.close()
        rig.close()


LISTENER = """
import socket, sys, time
family = socket.AF_INET6 if sys.argv[2] == "6" else socket.AF_INET
s = socket.socket(family, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("::" if family == socket.AF_INET6 else "0.0.0.0", int(sys.argv[1])))
s.listen(4)
print("ready", flush=True)
time.sleep(30)
"""


def test_bind_shim(daemon):
    """The radio daemon's port must not be reachable from other devices (libmzbind.so, see src/shim)."""
    shim = Path(daemon).resolve().parent / "libmzbind.so"
    assert shim.exists(), "%s not built" % shim
    port = BASE_PORT + 90
    other = port + 1

    def listener(listen_port, family="4", preload=True):
        env = dict(os.environ, MESHZERO_RADIO_PORT=str(port))
        if preload:
            env["LD_PRELOAD"] = str(shim)
        try:
            proc = subprocess.Popen([sys.executable, "-c", LISTENER, str(listen_port), family], env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        except OSError:
            return None
        if proc.stdout.readline().strip() != b"ready":
            proc.kill()
            proc.wait()
            return None
        return proc

    def stop(proc):
        proc.kill()
        proc.wait()

    # Without the shim a wildcard listener is reachable on every address.
    plain = listener(port, preload=False)
    assert plain, "could not start a listener"
    assert can_connect("127.0.0.1", port) and can_connect(NETWORK_ADDR, port), "test listener not reachable"
    stop(plain)

    # With it, the radio port answers on 127.0.0.1 only.
    guarded = listener(port)
    assert guarded, "listener did not start under the shim"
    assert can_connect("127.0.0.1", port), "the service could no longer reach the radio"
    assert not can_connect(NETWORK_ADDR, port), "radio port reachable on another address despite the shim"
    stop(guarded)

    # Other ports of the same program are left alone.
    untouched = listener(other)
    assert untouched and can_connect(NETWORK_ADDR, other), "the shim changed a bind to another port"
    stop(untouched)

    # A dual-stack listener keeps taking the service's IPv4 connection.
    dual = listener(port, family="6")
    if dual:
        assert can_connect("127.0.0.1", port), "dual-stack radio port lost IPv4 loopback"
        assert not can_connect(NETWORK_ADDR, port), "dual-stack radio port reachable on another address"
        stop(dual)
        print("ok: the bind shim keeps the radio port on loopback (IPv4 and dual-stack)")
    else:
        print("ok: the bind shim keeps the radio port on loopback (no IPv6 here, IPv4 only)")


def test_takeover_warning(daemon):
    """Losing the radio link twice in quick succession is what a takeover of its port looks like."""
    rig = Rig(daemon)
    try:
        rig.stop_radio()
        wait_for(lambda: rig.proxy_log().count("radio link lost") == 1, what="the first link loss")
        assert "lost twice" not in rig.proxy_log(), "warned about a single link loss"
        rig.start_radio()
        wait_for(lambda: rig.proxy_log().count("connected to radio daemon") == 2, what="the proxy to reconnect")
        rig.stop_radio()
        wait_for(lambda: "lost twice" in rig.proxy_log(), what="the takeover warning")
        print("ok: a link lost twice within ten seconds is reported")
    finally:
        try:
            rig.close()
        except Exception:  # noqa: BLE001 - the radio is already gone
            pass


def main():
    daemon = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "build/host/meshzerod")
    test_multiplexing(daemon)
    test_client_limit(daemon)
    test_bind_shim(daemon)
    test_takeover_warning(daemon)
    print("all proxy tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
