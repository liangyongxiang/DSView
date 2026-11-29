#!/usr/bin/env python3
import argparse
import atexit
import pathlib
import signal
import socket
import struct
import tempfile
import threading
import time
import traceback


VERSION = 0x0111
BUS_ID = b"1-1"
VID = 0x1209
PID = 0x0001

DEVICE = struct.pack(
    "<BBHBBBBHHHBBBB",
    18, 1, 0x0201, 0, 0, 0, 64, VID, PID, 0x0100, 1, 2, 3, 1,
)
CONFIG = bytes.fromhex(
    "09 02 20 00 01 01 00 80 32"
    "09 04 00 00 02 ff 00 00 00"
    "07 05 01 02 40 00 00"
    "07 05 81 02 40 00 00"
)
MS_OS_PROPERTY_NAME = "DeviceInterfaceGUIDs\0".encode("utf-16le")
MS_OS_PROPERTY_DATA = "{0C15D503-D017-46CE-9016-7B3F978721CC}\0\0".encode("utf-16le")
MS_OS_REGISTRY_PROPERTY = (
    struct.pack("<HHHH", 10 + len(MS_OS_PROPERTY_NAME) + len(MS_OS_PROPERTY_DATA), 4, 7, len(MS_OS_PROPERTY_NAME))
    + MS_OS_PROPERTY_NAME
    + struct.pack("<H", len(MS_OS_PROPERTY_DATA))
    + MS_OS_PROPERTY_DATA
)
MS_OS_20 = (
    struct.pack("<HHIH", 10, 0, 0x06030000, 30 + len(MS_OS_REGISTRY_PROPERTY))
    + bytes.fromhex("14 00 03 00 57 49 4e 55 53 42 00 00 00 00 00 00 00 00 00 00")
    + MS_OS_REGISTRY_PROPERTY
)
BOS = bytes.fromhex(
    "05 0f 21 00 01"
    "1c 10 05 00 df 60 dd d8 89 45 c7 4c 9c d2 65 9d 9e 64 8a 9f"
    "00 00 03 06"
) + struct.pack("<H", len(MS_OS_20)) + bytes.fromhex("20 00")


def string_descriptor(text):
    payload = text.encode("utf-16le")
    return bytes((len(payload) + 2, 3)) + payload


STRINGS = {
    0: bytes.fromhex("04 03 09 04"),
    1: string_descriptor("DSView CI"),
    2: string_descriptor("USBIP Probe"),
    3: string_descriptor("PROBE0001"),
}


def recv_exact(conn, length):
    data = bytearray()
    while len(data) < length:
        chunk = conn.recv(length - len(data))
        if not chunk:
            raise EOFError
        data.extend(chunk)
    return bytes(data)


def fixed(text, length):
    return text + bytes(length - len(text))


def device_info():
    return struct.pack(
        "!256s32sIIIHHHBBBBBB",
        fixed(b"/sys/devices/usbip-probe/1-1", 256),
        fixed(BUS_ID, 32),
        1, 1, 2, VID, PID, 0x0100, 0, 0, 0, 1, 1, 1,
    )


def submit_reply(conn, seqnum, status=0, payload=b"", actual_length=None):
    if actual_length is None:
        actual_length = len(payload)
    header = struct.pack(
        "!IIIIIiiiii8s",
        3, seqnum, 0, 0, 0, status, actual_length, 0, 0, 0, bytes(8),
    )
    conn.sendall(header + payload)
    print(
        f"RET_SUBMIT seq={seqnum} status={status} actual_length={actual_length} "
        f"payload_length={len(payload)} number_of_packets=0",
        flush=True,
    )


class Server:
    def __init__(self, host="127.0.0.1", port=3240):
        self.host = host
        self.port = port
        self.counter = 0
        self.lock = threading.Lock()
        self.sock = None

    def start(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((self.host, self.port))
        self.port = self.sock.getsockname()[1]
        self.sock.listen()
        threading.Thread(target=self.accept_loop, daemon=True).start()

    def accept_loop(self):
        while True:
            try:
                conn, peer = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.handle, args=(conn, peer), daemon=True).start()

    def handle(self, conn, peer):
        phase = "control-header"
        try:
            version, command, status = struct.unpack("!HHI", recv_exact(conn, 8))
            print(f"control peer={peer[0]} version={version:04x} command={command:04x}", flush=True)
            if version != VERSION or status != 0:
                return
            if command == 0x8005:
                conn.sendall(struct.pack("!HHII", VERSION, 0x0005, 0, 1) + device_info() + b"\xff\x00\x00\x00")
                print(f"server close peer={peer[0]} phase=devlist-complete", flush=True)
                return
            if command != 0x8003:
                return
            phase = "import-busid"
            bus_id = recv_exact(conn, 32).split(b"\0", 1)[0]
            if bus_id != BUS_ID:
                conn.sendall(struct.pack("!HHI", VERSION, 0x0003, 1))
                return
            conn.sendall(struct.pack("!HHI", VERSION, 0x0003, 0) + device_info())
            phase = "urb"
            try:
                self.urb_loop(conn, peer)
            except EOFError:
                raise
            except BaseException as exc:
                print(f"urb_loop BaseException peer={peer[0]}: {exc!r}", flush=True)
                traceback.print_exc()
                raise
        except EOFError:
            print(f"EOF peer={peer[0]} phase={phase} remote client closed connection", flush=True)
        except Exception as exc:
            print(f"connection error: {exc!r}", flush=True)
        finally:
            conn.close()

    def urb_loop(self, conn, peer):
        while True:
            raw = recv_exact(conn, 48)
            command, seqnum, _devid, direction, endpoint = struct.unpack("!IIIII", raw[:20])
            if command == 2:
                unlink_seqnum = struct.unpack("!I", raw[20:24])[0]
                print(f"UNLINK peer={peer[0]} seq={seqnum} target={unlink_seqnum}", flush=True)
                conn.sendall(struct.pack("!IIIIIi24s", 4, seqnum, 0, 0, 0, 0, bytes(24)))
                print(f"RET_UNLINK seq={seqnum} status=0", flush=True)
                continue
            if command != 1:
                raise ValueError(f"unsupported URB command {command}")
            length = struct.unpack("!i", raw[24:28])[0]
            if length < 0 or length > 1048576:
                raise ValueError(f"invalid transfer length {length}")
            outgoing = recv_exact(conn, length) if direction == 0 and length else b""
            setup = raw[40:48]
            print(
                f"SUBMIT peer={peer[0]} seq={seqnum} direction={direction} endpoint={endpoint} "
                f"length={length} setup={setup.hex()}",
                flush=True,
            )
            if endpoint == 0:
                self.control(conn, seqnum, setup, outgoing)
            elif endpoint == 1 and direction == 0:
                print(f"bulk OUT seq={seqnum} length={len(outgoing)}", flush=True)
                submit_reply(conn, seqnum, actual_length=len(outgoing))
            elif endpoint == 1 and direction == 1:
                with self.lock:
                    payload = bytes((self.counter + i) & 0xff for i in range(length))
                    self.counter = (self.counter + length) & 0xff
                print(f"bulk IN seq={seqnum} length={len(payload)}", flush=True)
                submit_reply(conn, seqnum, payload=payload)
            else:
                submit_reply(conn, seqnum, status=-32)

    def control(self, conn, seqnum, setup, outgoing):
        request_type, request, value, index, length = struct.unpack("<BBHHH", setup)
        payload = b""
        status = 0
        if request_type == 0x80 and request == 6:
            descriptor_type = value >> 8
            descriptor_index = value & 0xff
            if descriptor_type == 1:
                payload = DEVICE
            elif descriptor_type == 2:
                payload = CONFIG
            elif descriptor_type == 3 and descriptor_index in STRINGS:
                payload = STRINGS[descriptor_index]
            elif descriptor_type == 15:
                payload = BOS
            else:
                status = -32
        elif request_type == 0xc0 and request == 0x20 and index == 7:
            payload = MS_OS_20
        elif request_type == 0x80 and request == 8:
            payload = b"\x01"
        elif request_type == 0x81 and request == 10:
            payload = b"\x00"
        elif request_type & 0x80 and request == 0:
            payload = b"\x00\x00"
        elif request_type & 0x80:
            status = -32
        print(
            f"CONTROL seq={seqnum} bmRequestType=0x{request_type:02x} bRequest=0x{request:02x} "
            f"wValue=0x{value:04x} wIndex=0x{index:04x} wLength={length} "
            f"outLength={len(outgoing)} status={status} returnLength={min(len(payload), length)}",
            flush=True,
        )
        submit_reply(conn, seqnum, status=status, payload=payload[:length])


def send_control(conn, seqnum, setup, length):
    request_type = setup[0]
    direction = 1 if request_type & 0x80 else 0
    header = struct.pack("!IIIIIiiiii8s", 1, seqnum, 0x00010001, direction, 0, 0, length, 0, -1, 0, setup)
    conn.sendall(header)
    reply = recv_exact(conn, 48)
    status, actual = struct.unpack("!ii", reply[20:28])
    payload = recv_exact(conn, actual) if actual else b""
    if status != 0:
        raise AssertionError(f"control status {status}")
    return payload


def attach_vhci(host, port, vhci_port, attach_path="/sys/devices/platform/vhci_hcd.0/attach"):
    with socket.create_connection((host, port)) as conn:
        conn.sendall(struct.pack("!HHI32s", VERSION, 0x8003, 0, fixed(BUS_ID, 32)))
        reply = recv_exact(conn, 8 + 312)
        version, command, status = struct.unpack("!HHI", reply[:8])
        if version != VERSION or command != 0x0003 or status != 0:
            raise RuntimeError(f"import failed: version={version:04x} command={command:04x} status={status}")
        value = f"{vhci_port} {conn.fileno()} 65537 2"
        pathlib.Path(attach_path).write_text(value, encoding="ascii")
        print(f"attached via vhci sysfs: {value}", flush=True)


def self_test():
    server = Server(port=0)
    server.start()
    with socket.create_connection((server.host, server.port)) as conn:
        conn.sendall(struct.pack("!HHI", VERSION, 0x8005, 0))
        reply = recv_exact(conn, 12 + 312 + 4)
        assert struct.unpack("!HHII", reply[:12]) == (VERSION, 5, 0, 1)
        assert reply[12 + 312:12 + 316] == bytes((0xff, 0, 0, 0))
    with socket.create_connection((server.host, server.port)) as conn:
        conn.sendall(struct.pack("!HHI32s", VERSION, 0x8003, 0, fixed(BUS_ID, 32)))
        reply = recv_exact(conn, 8 + 312)
        assert struct.unpack("!HHI", reply[:8]) == (VERSION, 3, 0)
        device = send_control(conn, 1, struct.pack("<BBHHH", 0x80, 6, 0x0100, 0, 18), 18)
        config = send_control(conn, 2, struct.pack("<BBHHH", 0x80, 6, 0x0200, 0, len(CONFIG)), len(CONFIG))
        bos = send_control(conn, 3, struct.pack("<BBHHH", 0x80, 6, 0x0f00, 0, len(BOS)), len(BOS))
        os_desc = send_control(conn, 4, struct.pack("<BBHHH", 0xc0, 0x20, 0, 7, len(MS_OS_20)), len(MS_OS_20))
        assert device == DEVICE and config == CONFIG and bos == BOS and os_desc == MS_OS_20
        outgoing = bytes(range(64))
        conn.sendall(struct.pack("!IIIIIiiiii8s", 1, 5, 0x00010001, 0, 1, 0, len(outgoing), 0, -1, 0, bytes(8)) + outgoing)
        reply = recv_exact(conn, 48)
        assert struct.unpack("!iiiii", reply[20:40]) == (0, len(outgoing), 0, 0, 0)
        conn.sendall(struct.pack("!IIIIIiiiii8s", 1, 6, 0x00010001, 1, 1, 0, 512, 0, -1, 0, bytes(8)))
        reply = recv_exact(conn, 48)
        assert struct.unpack("!iiiii", reply[20:40]) == (0, 512, 0, 0, 0)
        assert recv_exact(conn, 512) == bytes(i & 0xff for i in range(512))
        conn.sendall(struct.pack("!IIIIII24s", 2, 7, 0x00010001, 0, 0, 6, bytes(24)))
        reply = recv_exact(conn, 48)
        assert struct.unpack("!IIIIIi", reply[:24]) == (4, 7, 0, 0, 0, 0)
    with tempfile.TemporaryDirectory() as directory:
        attach_path = pathlib.Path(directory) / "attach"
        attach_vhci(server.host, server.port, 0, attach_path)
        port, sockfd, devid, speed = map(int, attach_path.read_text(encoding="ascii").split())
        assert port == 0 and sockfd >= 0 and devid == 65537 and speed == 2
    server.sock.close()
    print("self-test passed: devlist, import, descriptors, bulk OUT/IN, unlink, vhci attach", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=3240)
    parser.add_argument("--attach-vhci", action="store_true")
    parser.add_argument("--vhci-port", type=int, default=0)
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    if args.attach_vhci:
        attach_vhci(args.host, args.port, args.vhci_port)
        return
    server = Server(args.host, args.port)
    server.start()
    print(f"listening on {server.host}:{server.port} busid={BUS_ID.decode()} vid={VID:04x} pid={PID:04x}", flush=True)
    atexit.register(lambda: print("atexit USB/IP server", flush=True))

    def handle_signal(signum, _frame):
        print(f"signal {signal.Signals(signum).name} USB/IP server", flush=True)
        raise SystemExit(128 + signum)

    for name in ("SIGINT", "SIGTERM"):
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), handle_signal)
    while True:
        time.sleep(1)
        print(f"heartbeat active_threads={threading.active_count()}", flush=True)


if __name__ == "__main__":
    main()
