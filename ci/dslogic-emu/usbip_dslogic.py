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
VID = 0x2A0E
PID = 0x0001
CHANNELS = 16
SAMPLES = 4096
DATA_BYTES = SAMPLES * CHANNELS // 8

DEVICE = struct.pack(
    "<BBHBBBBHHHBBBB",
    18, 1, 0x0201, 0, 0, 0, 64, VID, PID, 0x0200, 1, 2, 3, 1,
)
CONFIG = bytes.fromhex(
    "09 02 20 00 01 01 00 80 32"
    "09 04 00 00 02 ff 00 00 00"
    "07 05 02 02 00 02 00"
    "07 05 86 02 00 02 00"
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


BOOT_STRINGS = {
    0: bytes.fromhex("04 03 09 04"),
    1: string_descriptor("Cypress"),
    2: string_descriptor("DSLogic FX2 Bootloader"),
    3: string_descriptor("DSLOGICCI"),
}
LOADED_STRINGS = {
    0: bytes.fromhex("04 03 09 04"),
    1: string_descriptor("DreamSourceLab"),
    2: string_descriptor("USB-based DSL Instrument v2"),
    3: string_descriptor("DSLOGICCI"),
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


def generate_cross_data(flip_bit=None):
    data = bytearray(DATA_BYTES)
    for base in range(0, SAMPLES, 64):
        group = base // 64
        for channel in range(CHANNELS):
            channel_offset = group * CHANNELS * 8 + channel * 8
            for relative in range(64):
                sample = base + relative
                bit = (sample // (channel + 1)) & 1
                if flip_bit == (sample, channel):
                    bit ^= 1
                if bit:
                    data[channel_offset + relative // 8] |= 1 << (relative & 7)
    return bytes(data)


def trigger_header():
    payload = struct.pack("<IIIIII", 0x55555555, SAMPLES // 2, 0, 0, 0, 0)
    return payload + bytes(512 - len(payload))


def device_info():
    return struct.pack(
        "!256s32sIIIHHHBBBBBB",
        fixed(b"/sys/devices/dslogic-emu/1-1", 256),
        fixed(BUS_ID, 32),
        1, 1, 3, VID, PID, 0x0200, 0, 0, 0, 1, 1, 1,
    )


class Connection:
    def __init__(self, sock):
        self.sock = sock
        self.send_lock = threading.Lock()
        self.read_command = (0, 0, 0)
        self.pending_in = []
        self.capture_started = False
        self.header_sent = False
        self.data_sent = False

    def submit_reply(self, seqnum, status=0, payload=b"", actual_length=None):
        if actual_length is None:
            actual_length = len(payload)
        header = struct.pack(
            "!IIIIIiiiii8s",
            3, seqnum, 0, 0, 0, status, actual_length, 0, 0, 0, bytes(8),
        )
        with self.send_lock:
            self.sock.sendall(header + payload)
        print(
            f"RET_SUBMIT seq={seqnum} status={status} actual_length={actual_length} payload_length={len(payload)}",
            flush=True,
        )

    def unlink_reply(self, seqnum, status=0):
        with self.send_lock:
            self.sock.sendall(struct.pack("!IIIIIi24s", 4, seqnum, 0, 0, 0, status, bytes(24)))
        print(f"RET_UNLINK seq={seqnum} status={status}", flush=True)


class Server:
    def __init__(self, host="127.0.0.1", port=3240, firmware_loaded=False, flip_bit=None):
        self.host = host
        self.port = port
        self.firmware_loaded = firmware_loaded
        self.flip_bit = flip_bit
        self.firmware_bytes = 0
        self.fpga_configured = False
        self.bulk_mode = None
        self.bitstream_bytes = 0
        self.arm_bytes = 0
        self.capture_data = generate_cross_data(flip_bit)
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
                sock, peer = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.handle, args=(sock, peer), daemon=True).start()

    def handle(self, sock, peer):
        phase = "control-header"
        try:
            version, command, status = struct.unpack("!HHI", recv_exact(sock, 8))
            print(f"control peer={peer[0]} version={version:04x} command={command:04x}", flush=True)
            if version != VERSION or status != 0:
                return
            if command == 0x8005:
                sock.sendall(struct.pack("!HHII", VERSION, 0x0005, 0, 1) + device_info() + b"\xff\x00\x00\x00")
                return
            if command != 0x8003:
                return
            phase = "import-busid"
            bus_id = recv_exact(sock, 32).split(b"\0", 1)[0]
            if bus_id != BUS_ID:
                sock.sendall(struct.pack("!HHI", VERSION, 0x0003, 1))
                return
            sock.sendall(struct.pack("!HHI", VERSION, 0x0003, 0) + device_info())
            phase = "urb"
            self.urb_loop(Connection(sock), peer)
        except EOFError:
            print(f"EOF peer={peer[0]} phase={phase}", flush=True)
        except Exception as exc:
            print(f"connection error peer={peer[0]}: {exc!r}", flush=True)
            traceback.print_exc()
        finally:
            sock.close()

    def urb_loop(self, connection, peer):
        while True:
            raw = recv_exact(connection.sock, 48)
            command, seqnum, _devid, direction, endpoint = struct.unpack("!IIIII", raw[:20])
            if command == 2:
                target = struct.unpack("!I", raw[20:24])[0]
                connection.pending_in = [item for item in connection.pending_in if item[0] != target]
                print(f"UNLINK peer={peer[0]} seq={seqnum} target={target}", flush=True)
                connection.unlink_reply(seqnum)
                continue
            if command != 1:
                raise ValueError(f"unsupported URB command {command}")
            length = struct.unpack("!i", raw[24:28])[0]
            if length < 0 or length > 1048576:
                raise ValueError(f"invalid transfer length {length}")
            outgoing = recv_exact(connection.sock, length) if direction == 0 and length else b""
            setup = raw[40:48]
            print(
                f"SUBMIT peer={peer[0]} seq={seqnum} direction={direction} endpoint={endpoint} length={length} setup={setup.hex()}",
                flush=True,
            )
            if endpoint == 0:
                start_capture = self.control(connection, seqnum, setup, outgoing)
                if start_capture:
                    self.flush_pending_in(connection)
            elif endpoint == 2 and direction == 0:
                self.bulk_out(connection, seqnum, outgoing)
            elif endpoint == 6 and direction == 1:
                if connection.capture_started:
                    self.bulk_in(connection, seqnum, length)
                else:
                    connection.pending_in.append((seqnum, length))
                    print(f"bulk IN queued seq={seqnum} length={length}", flush=True)
            else:
                connection.submit_reply(seqnum, status=-32)

    def control(self, connection, seqnum, setup, outgoing):
        request_type, request, value, index, length = struct.unpack("<BBHHH", setup)
        payload = b""
        status = 0
        start_capture = False
        if request_type == 0x80 and request == 6:
            descriptor_type = value >> 8
            descriptor_index = value & 0xff
            strings = LOADED_STRINGS if self.firmware_loaded else BOOT_STRINGS
            if descriptor_type == 1:
                payload = DEVICE
            elif descriptor_type == 2:
                payload = CONFIG
            elif descriptor_type == 3 and descriptor_index in strings:
                payload = strings[descriptor_index]
            elif descriptor_type == 15:
                payload = BOS
            else:
                status = -32
        elif request_type == 0xC0 and request == 0x20 and index == 7:
            payload = MS_OS_20
        elif request_type == 0x40 and request == 0xA0:
            with self.lock:
                if value == 0xE600:
                    if outgoing == b"\x00":
                        self.firmware_loaded = True
                        print(f"firmware-loaded bytes={self.firmware_bytes}", flush=True)
                else:
                    self.firmware_bytes += len(outgoing)
        elif request_type == 0x40 and request == 0xB0:
            start_capture = self.command_write(outgoing)
        elif request_type == 0x40 and request == 0xB1:
            if len(outgoing) != 4:
                status = -32
            else:
                connection.read_command = (outgoing[0], int.from_bytes(outgoing[1:3], "little"), outgoing[3])
        elif request_type == 0xC0 and request == 0xB2:
            payload = self.command_read(connection.read_command)
        elif request_type == 0x80 and request == 8:
            payload = b"\x01"
        elif request_type == 0x81 and request == 10:
            payload = b"\x00"
        elif request_type & 0x80 and request == 0:
            payload = b"\x00\x00"
        elif request_type & 0x80:
            status = -32
        print(
            f"CONTROL seq={seqnum} bmRequestType=0x{request_type:02x} bRequest=0x{request:02x} wValue=0x{value:04x} wIndex=0x{index:04x} wLength={length} outLength={len(outgoing)} status={status} returnLength={min(len(payload), length)}",
            flush=True,
        )
        connection.submit_reply(seqnum, status=status, payload=payload[:length])
        if start_capture:
            connection.capture_started = True
            connection.header_sent = False
            connection.data_sent = False
        return start_capture

    def command_write(self, outgoing):
        if len(outgoing) < 4:
            return False
        dest = outgoing[0]
        offset = int.from_bytes(outgoing[1:3], "little")
        size = outgoing[3]
        data = outgoing[4:4 + size]
        print(f"DSL_CTL_WR dest={dest} offset={offset} size={size} data={data.hex()}", flush=True)
        if dest == 10 and len(data) == 3:
            expected = int.from_bytes(data, "little")
            self.bulk_mode = "fpga" if expected > 1000 else "arm"
            print(f"bulk-mode={self.bulk_mode} expected={expected}", flush=True)
        if dest == 6 and data == b"\x80" and self.bitstream_bytes:
            self.fpga_configured = True
            print(f"fpga-configured bytes={self.bitstream_bytes}", flush=True)
        return dest == 8

    def command_read(self, command):
        dest, offset, size = command
        payload = bytearray(size)
        if dest == 0 and size >= 2:
            payload[0:2] = b"\x02\x00"
        elif dest == 2 and size:
            payload[0] = 0xE8 if self.fpga_configured else 0x20
        elif dest == 15:
            if offset <= 4 < offset + size:
                payload[4 - offset] = 0x0E
        print(f"DSL_CTL_RD dest={dest} offset={offset} size={size} data={payload.hex()}", flush=True)
        return bytes(payload)

    def bulk_out(self, connection, seqnum, outgoing):
        if self.bulk_mode == "fpga":
            self.bitstream_bytes += len(outgoing)
        elif self.bulk_mode == "arm":
            self.arm_bytes += len(outgoing)
            print(f"fpga-armed bytes={self.arm_bytes}", flush=True)
        print(f"bulk OUT seq={seqnum} mode={self.bulk_mode} length={len(outgoing)}", flush=True)
        connection.submit_reply(seqnum, actual_length=len(outgoing))

    def bulk_in(self, connection, seqnum, length):
        if not connection.header_sent and length == 512:
            connection.header_sent = True
            payload = trigger_header()
            kind = "trigger"
        elif not connection.data_sent:
            connection.data_sent = True
            payload = self.capture_data[:length]
            kind = "data"
        else:
            payload = b""
            kind = "drain"
        print(f"bulk IN seq={seqnum} kind={kind} requested={length} returned={len(payload)}", flush=True)
        connection.submit_reply(seqnum, payload=payload)

    def flush_pending_in(self, connection):
        pending = connection.pending_in
        connection.pending_in = []
        for seqnum, length in pending:
            self.bulk_in(connection, seqnum, length)


def attach_vhci(host, port, vhci_port, attach_path="/sys/devices/platform/vhci_hcd.0/attach"):
    with socket.create_connection((host, port)) as conn:
        conn.sendall(struct.pack("!HHI32s", VERSION, 0x8003, 0, fixed(BUS_ID, 32)))
        reply = recv_exact(conn, 8 + 312)
        version, command, status = struct.unpack("!HHI", reply[:8])
        if version != VERSION or command != 0x0003 or status != 0:
            raise RuntimeError(f"import failed: version={version:04x} command={command:04x} status={status}")
        value = f"{vhci_port} {conn.fileno()} 65537 3"
        pathlib.Path(attach_path).write_text(value, encoding="ascii")
        print(f"attached via vhci sysfs: {value}", flush=True)


def parse_flip_bit(value):
    if value is None:
        return None
    sample_text, channel_text = value.split(":", 1)
    sample = int(sample_text)
    channel = int(channel_text)
    if not 0 <= sample < SAMPLES or not 0 <= channel < CHANNELS:
        raise argparse.ArgumentTypeError("flip bit must be SAMPLE:CHANNEL within the generated waveform")
    return sample, channel


def self_test():
    clean = generate_cross_data()
    flipped = generate_cross_data((17, 3))
    assert len(clean) == DATA_BYTES
    assert len(trigger_header()) == 512
    differences = sum((left ^ right).bit_count() for left, right in zip(clean, flipped))
    assert differences == 1
    with tempfile.TemporaryDirectory() as directory:
        path = pathlib.Path(directory) / "attach"
        path.write_text("", encoding="ascii")
    print(f"self-test passed: samples={SAMPLES} channels={CHANNELS} flip_differences={differences}", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=3240)
    parser.add_argument("--attach-vhci", action="store_true")
    parser.add_argument("--vhci-port", type=int, default=0)
    parser.add_argument("--firmware-loaded", action="store_true")
    parser.add_argument("--flip-bit", type=parse_flip_bit)
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    if args.attach_vhci:
        attach_vhci(args.host, args.port, args.vhci_port)
        return
    server = Server(args.host, args.port, args.firmware_loaded, args.flip_bit)
    server.start()
    print(
        f"listening on {server.host}:{server.port} busid={BUS_ID.decode()} vid={VID:04x} pid={PID:04x} firmware_loaded={server.firmware_loaded} flip_bit={server.flip_bit}",
        flush=True,
    )
    atexit.register(lambda: print("atexit USB/IP DSLogic server", flush=True))

    def handle_signal(signum, _frame):
        print(f"signal {signal.Signals(signum).name} USB/IP DSLogic server", flush=True)
        raise SystemExit(128 + signum)

    for name in ("SIGINT", "SIGTERM"):
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), handle_signal)
    while True:
        time.sleep(5)
        print(f"heartbeat active_threads={threading.active_count()}", flush=True)


if __name__ == "__main__":
    main()
