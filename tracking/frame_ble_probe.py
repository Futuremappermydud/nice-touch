"""Count native Frame controller GATT notifications on a Linux BLE adapter.

Roy can keep running Pulsar while this probe uses the Frame's separate adapter.
The controller must be advertising to this adapter. The probe uses an ordinary
LE ATT connection, discovers the Valve service and its notification
characteristic, and writes the standard CCC descriptor to subscribe.
"""

import argparse
import concurrent.futures
import socket
import struct
import threading
import time
from uuid import UUID

ATT_CID = 4
LE_PUBLIC = 1
LE_RANDOM = 2
VALVE_SERVICE = UUID("75c276c3-8f97-20bc-a143-b354244886d4")
VALVE_DATA = UUID("d3d46a35-4394-e9aa-5a43-e7921120aaed")


class AttError(RuntimeError):
    def __init__(self, opcode: int, handle: int, error: int):
        self.code = error
        super().__init__(f"ATT request {opcode:#04x}, handle {handle:#06x}: error {error:#04x}")


def request(sock: socket.socket, opcode: int, response: int, payload: bytes) -> bytes:
    sock.sendall(bytes([opcode]) + payload)
    while True:
        packet = sock.recv(517)
        if not packet:
            raise ConnectionError("controller closed the ATT link")
        if packet[0] == 0x01 and len(packet) == 5:
            raise AttError(*struct.unpack_from("<BHB", packet, 1))
        if packet[0] == response:
            return packet[1:]
        if packet[0] == 0x1D:  # indication, including Service Changed
            sock.sendall(b"\x1e")


def records(sock: socket.socket, opcode: int, end: int, kind: int, first: int = 1):
    """Iterate the fixed-length groups returned by Read By Group Type / Read By Type."""
    while first <= end:
        try:
            result = request(sock, opcode, opcode + 1, struct.pack("<HHH", first, end, kind))
        except AttError as error:
            if error.code == 0x0A:  # Attribute Not Found marks the end of discovery.
                return
            raise
        size = result[0] if result else 0
        if size < 4 or len(result) < size + 1 or (len(result) - 1) % size:
            raise RuntimeError("malformed ATT discovery response")
        for start in range(1, len(result), size):
            record = result[start:start + size]
            yield record
        next_handle, = struct.unpack_from("<H", record, 2 if opcode == 0x10 else 0)
        if next_handle < first:
            raise RuntimeError("ATT discovery did not advance")
        first = next_handle + 1


def discover(sock: socket.socket) -> tuple[int, int]:
    for record in records(sock, 0x10, 0xFFFF, 0x2800):
        if record[4:] == VALVE_SERVICE.bytes[::-1]:
            service_start, service_end = struct.unpack_from("<HH", record)
            break
    else:
        raise RuntimeError("Valve primary service not found")

    declarations = list(records(sock, 0x08, service_end, 0x2803, service_start))
    for index, record in enumerate(declarations):
        if record[5:] != VALVE_DATA.bytes[::-1]:
            continue
        _, properties, value = struct.unpack_from("<HBH", record)
        if not properties & 0x10:
            raise RuntimeError("Valve characteristic does not advertise notifications")
        end = service_end
        if index + 1 < len(declarations):
            end = struct.unpack_from("<H", declarations[index + 1])[0] - 1
        # Read By Type with the CCC UUID finds the descriptor for this value.
        for entry in records(sock, 0x08, end, 0x2902, value + 1):
            descriptor, = struct.unpack_from("<H", entry)
            return value, descriptor
        raise RuntimeError("Valve notification descriptor not found")
    raise RuntimeError("Valve notification characteristic not found")


def open_att(adapter: str, source_type: int, address: str, timeout: float) -> socket.socket:
    sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP)
    try:
        sock.settimeout(timeout)
        sock.bind((adapter, 0, ATT_CID, source_type))
        sock.connect((address, 0, ATT_CID, LE_RANDOM))
    except BaseException:
        sock.close()
        raise
    return sock


def stream(sock: socket.socket, address: str, deadline: float | None, on_packet) -> None:
    request(sock, 0x02, 0x03, struct.pack("<H", 247))
    value, descriptor = discover(sock)
    request(sock, 0x12, 0x13, struct.pack("<HH", descriptor, 1))
    print(f"{address}: subscribed to Valve data at handle {value:#06x}", flush=True)
    while deadline is None or time.monotonic() < deadline:
        sock.settimeout(5 if deadline is None else max(0.001, deadline - time.monotonic()))
        try:
            packet = sock.recv(517)
        except TimeoutError:
            if deadline is None:
                raise ConnectionError("no notifications in five seconds") from None
            return
        if not packet:
            raise ConnectionError("controller closed the ATT link")
        if len(packet) >= 3 and packet[0] == 0x1B and struct.unpack_from("<H", packet, 1)[0] == value:
            on_packet(address)


def probe(adapter: str, source_type: int, address: str, duration: float, timeout: float,
          retries: int, connect_lock: threading.Lock, on_packet) -> None:
    attempt = 0
    while True:
        try:
            # The HCI adapter initiates one connection at a time. Keep the link
            # open for streaming after releasing the connection setup lock.
            with connect_lock:
                sock = open_att(adapter, source_type, address, timeout)
            with sock:
                deadline = time.monotonic() + duration if duration else None
                stream(sock, address, deadline, on_packet)
            return
        except (OSError, RuntimeError) as error:
            message = "timed out establishing the BLE link" if isinstance(error, TimeoutError) else str(error)
            if duration and attempt == retries:
                raise ConnectionError(message) from error
            if not duration:
                print(f"{address}: {message}; reconnecting", flush=True)
            attempt += 1
            time.sleep(0.2)

def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("adapter", help="local address of the Linux LE adapter")
    parser.add_argument("--random-source", action="store_true", help="bind to the adapter's static random address")
    parser.add_argument("controller", nargs="+", help="static random addresses of the Frame controllers")
    parser.add_argument("--duration", type=float, default=10, help="seconds to count notifications after discovery (0 keeps receiving and reconnecting)")
    parser.add_argument("--timeout", type=float, default=8, help="timeout for connection and individual ATT requests")
    parser.add_argument("--retries", type=int, default=0, help="extra BLE connection attempts for each controller")
    parser.add_argument("--report-interval", type=float, default=0,
                        help="report per-controller notification deltas at this interval in seconds")
    args = parser.parse_args()
    if not 0 <= args.duration <= 120 or not 0 < args.timeout <= 60:
        parser.error("expected a duration of 0–120 seconds and a timeout of 0–60 seconds")

    if not 0 <= args.retries <= 20 or not 0 <= args.report_interval <= 60:
        parser.error("expected 0–20 retries and a report interval of 0–60 seconds")
    if len(set(args.controller)) != len(args.controller):
        parser.error("controller addresses must be distinct")
    source_type = LE_RANDOM if args.random_source else LE_PUBLIC
    all_streaming = True
    connect_lock = threading.Lock()
    counts_lock = threading.Lock()
    counts = dict.fromkeys(args.controller, 0)

    def on_packet(address: str) -> None:
        with counts_lock:
            counts[address] += 1

    def report() -> None:
        with counts_lock:
            snapshot = counts.copy()
        delta = {addr: count - previously[addr] for addr, count in snapshot.items()}
        previously.update(snapshot)
        print("Frame notifications since last report: " +
              ", ".join(f"{address}={count}" for address, count in delta.items()), flush=True)

    with concurrent.futures.ThreadPoolExecutor(max_workers=len(args.controller)) as pool:
        remaining = {
            pool.submit(probe, args.adapter, source_type, addr, args.duration, args.timeout,
                        args.retries, connect_lock, on_packet): addr for addr in args.controller
        }
        previously = counts.copy()
        while remaining:
            ready, _ = concurrent.futures.wait(remaining, timeout=args.report_interval or None,
                                               return_when=concurrent.futures.FIRST_COMPLETED)
            if args.report_interval:
                report()
            for job in ready:
                addr = remaining.pop(job)
                try:
                    job.result()
                except (OSError, RuntimeError, ValueError) as error:
                    print(f"{addr}: {error or type(error).__name__}", flush=True)
                    all_streaming = False
                else:
                    with counts_lock:
                        count = counts[addr]
                    print(f"{addr}: {count} Valve notifications", flush=True)
                    all_streaming &= count > 0
    raise SystemExit(0 if all_streaming else 1)


if __name__ == "__main__":
    main()
