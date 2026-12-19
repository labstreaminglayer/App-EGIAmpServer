#!/usr/bin/env python3
"""Capture SpO2 auxiliary fields from an EGI AmpServer (PacketFormat2).

Self-contained Python 3.8+ standard-library script for diagnosing SpO2 input
behavior on NA500 and NA400/NA410 + Physio16 amplifiers. Connects over IPv4 to
command/notification/data ports, logs command replies and notifications, records
every change to PacketFormat2 ``pib1_aux`` / ``pib2_aux``, and saves a JSON
report (plus an optional raw PacketFormat2 binary dump).

Unlink Net Station and any other AmpServer clients before running.
"""

from __future__ import annotations

import argparse
import datetime
import json
import pathlib
import re
import socket
import struct
import sys
import threading
import time
from typing import Dict, List, Optional, Tuple

FRAME_HEADER = struct.Struct(">qQ")  # big-endian: amp_id (int64), length (uint64)
PACKET2_SIZE = 1264
# First 42 bytes of little-endian PacketFormat2:
#   digitalInputs (u16), tr (u8), pib1_aux (11B), pib2_aux (11B),
#   packetCounter (u64), timeStamp (u64), netCode (u8)
PKT_META = struct.Struct("<HB11s11sQQB")
# PacketFormat2_PIB_AUX (11 bytes):
#   digitalInputs (u8), status (u8), batteryLevel[3], temperature[3],
#   sp02 (u8), heartRate[2] (uint16 LE)
PIB_AUX = struct.Struct("<BB3s3sBH")

MAX_FRAME_BYTES = PACKET2_SIZE * 65536
MAX_AUX_CHANGES = 10000
MAX_UNIQUE_PER_PHASE = 256

STATUS_BITS: Tuple[Tuple[int, str], ...] = (
    (0x80, "VALID_BIT7"),
    (0x40, "SNSD"),
    (0x20, "OOT"),
    (0x10, "LPRF"),
    (0x08, "MPRF"),
    (0x04, "ARTF"),
    (0x02, "BIT1"),
    (0x01, "BIT0"),
)

DETAIL_PATTERNS: Dict[str, re.Pattern] = {
    "amp_type": re.compile(r"\(amp_type\s+([^)\s]+)\)"),
    "packet_format": re.compile(r"\(packet_format\s+(\d+)\)"),
    "system_version": re.compile(r"\(system_version\s+([^)\s]+)\)"),
    "serial_number": re.compile(r"\(serial_number\s+([^)\s]+)\)"),
    "number_of_channels": re.compile(r"\(number_of_channels\s+(\d+)\)"),
}


def decode_status_flags(status: int) -> List[str]:
    return [name for bit, name in STATUS_BITS if status & bit]


def decode_pib_aux(raw: bytes) -> Dict[str, object]:
    digital_inputs, status, battery, temperature, spo2, heart_rate = PIB_AUX.unpack(raw)
    return {
        "raw_hex": raw.hex(),
        "digital_inputs": digital_inputs,
        "status": status,
        "status_hex": f"0x{status:02x}",
        "status_flags": decode_status_flags(status),
        "battery_hex": battery.hex(),
        "temperature_hex": temperature.hex(),
        "spo2": spo2,
        "heart_rate": heart_rate,
    }


def parse_amp_details(reply: str) -> Dict[str, object]:
    parsed: Dict[str, object] = {}
    for key, pattern in DETAIL_PATTERNS.items():
        match = pattern.search(reply)
        if not match:
            continue
        value = match.group(1)
        if key in ("packet_format", "number_of_channels"):
            parsed[key] = int(value)
        else:
            parsed[key] = value
    return parsed


def connect_ipv4(host: str, port: int, timeout: float = 5.0) -> socket.socket:
    """Connect over IPv4 only so .local mDNS names do not stall on IPv6."""
    infos = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_STREAM)
    if not infos:
        raise OSError(f"No IPv4 address found for {host}:{port}")
    last_err: Optional[OSError] = None
    for family, socktype, proto, _canonname, sockaddr in infos:
        sock = socket.socket(family, socktype, proto)
        sock.settimeout(timeout)
        try:
            sock.connect(sockaddr)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            return sock
        except OSError as exc:
            last_err = exc
            sock.close()
    assert last_err is not None
    raise last_err


def format_pib_summary(label: str, aux: Dict[str, object]) -> str:
    flags = ",".join(aux["status_flags"]) if aux["status_flags"] else "none"
    return (
        f"{label}: SpO2={aux['spo2']}% HR={aux['heart_rate']}bpm "
        f"status={aux['status_hex']} ({flags}) raw={aux['raw_hex']}"
    )


def default_out_path() -> pathlib.Path:
    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    return pathlib.Path(f"spo2_capture_{stamp}.json")


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument(
        "--host",
        default="10.10.10.51",
        help="AmpServer IP address or hostname, e.g. NA500-256ch-0001.local (default: %(default)s)",
    )
    ap.add_argument("--cmd-port", type=int, default=9877, help="Command port (default: %(default)s)")
    ap.add_argument("--notify-port", type=int, default=9878, help="Notification port (default: %(default)s)")
    ap.add_argument("--data-port", type=int, default=9879, help="Data port (default: %(default)s)")
    ap.add_argument("--amp-id", type=int, default=0, help="Amplifier ID (default: %(default)s)")
    ap.add_argument(
        "--rate",
        type=int,
        default=250,
        choices=(250, 500, 1000),
        help="Decimated sample rate in Hz (default: %(default)s)",
    )
    ap.add_argument(
        "--out",
        type=pathlib.Path,
        default=None,
        help="Output JSON file path (default: spo2_capture_YYYYMMDD_HHMMSS.json)",
    )
    ap.add_argument(
        "--raw",
        type=pathlib.Path,
        default=None,
        help="Optional output path for raw 1264-byte PacketFormat2 payloads (no frame headers)",
    )
    ap.add_argument(
        "--no-prompt",
        action="store_true",
        help="Run a single non-interactive timed capture instead of guided phases",
    )
    ap.add_argument(
        "--duration",
        type=float,
        default=20.0,
        help="Seconds for the on-finger phase, or the single phase with --no-prompt (default: %(default)s)",
    )
    ap.add_argument(
        "--baseline-duration",
        type=float,
        default=5.0,
        help="Seconds for the NA500 before_enable baseline phase (default: %(default)s)",
    )
    ap.add_argument(
        "--step-duration",
        type=float,
        default=8.0,
        help="Seconds for unplugged/off_finger guided phases (default: %(default)s)",
    )
    ap.add_argument(
        "--no-enable-spo2",
        action="store_true",
        help="Skip sending cmd_SetSpo2Enable on NA500",
    )
    args = ap.parse_args(argv)
    if args.duration <= 0 or args.baseline_duration <= 0 or args.step_duration <= 0:
        ap.error("durations must be positive")
    if args.out is None:
        args.out = default_out_path()
    return args


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)

    meta: Dict[str, object] = {
        "schema_version": 1,
        "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "host": args.host,
        "ports": {
            "command": args.cmd_port,
            "notification": args.notify_port,
            "data": args.data_port,
        },
        "amp_id": args.amp_id,
        "rate_hz": args.rate,
        "interactive": not args.no_prompt,
        "raw_dump_path": str(args.raw) if args.raw is not None else None,
        "amplifier_details_raw": None,
        "amplifier_details": {},
        "commands": [],
        "notifications": [],
        "phases": [],
        "snapshots": [],
        "aux_changes": [],
        "aux_changes_dropped": 0,
        "samples": 0,
        "counter_restarts": 0,
        "counter_gaps": 0,
        "errors": [],
        "warnings": [],
        "complete": False,
    }

    lock = threading.Lock()
    stop = threading.Event()
    power_on = threading.Event()
    sockets: List[socket.socket] = []
    workers: List[threading.Thread] = []
    raw_file = None
    cmd_sock: Optional[socket.socket] = None
    cmd_file = None
    identified = False

    state: Dict[str, object] = {
        "phase": "startup",
        "force_record": True,
        "prev_pib_pair": None,
        "last_counter": None,
        "wrong_amp_warned": False,
        "latest_pib1": None,
        "latest_pib2": None,
        "latest_pib2_nonzero": False,
        "phase_unique_pib1": [],
        "phase_unique_pib1_set": set(),
        "phase_unique_pib2": [],
        "phase_unique_pib2_set": set(),
    }

    def track_unique(raw: bytes, list_key: str, set_key: str) -> None:
        hx = raw.hex()
        seen = state[set_key]
        if hx not in seen and len(seen) < MAX_UNIQUE_PER_PHASE:
            seen.add(hx)
            state[list_key].append(hx)

    def read_exact(sock: socket.socket, count: int) -> bytearray:
        buf = bytearray()
        while len(buf) < count:
            if stop.is_set():
                raise EOFError("stopped")
            try:
                chunk = sock.recv(count - len(buf))
            except socket.timeout:
                continue
            if not chunk:
                raise EOFError("socket closed")
            buf.extend(chunk)
        return buf

    def data_reader(sock: socket.socket) -> None:
        try:
            while not stop.is_set():
                amp_id, length = FRAME_HEADER.unpack(read_exact(sock, FRAME_HEADER.size))
                if length == 0 or length % PACKET2_SIZE != 0 or length > MAX_FRAME_BYTES:
                    raise ValueError(f"Invalid frame header: amp_id={amp_id}, length={length}")
                payload = read_exact(sock, length)
                now_mono = time.monotonic()

                if amp_id != args.amp_id:
                    with lock:
                        if not state["wrong_amp_warned"]:
                            state["wrong_amp_warned"] = True
                            meta["warnings"].append(
                                f"Ignored frame with amp_id={amp_id} (expected {args.amp_id})"
                            )
                    continue

                if raw_file is not None:
                    raw_file.write(payload)

                with lock:
                    for offset in range(0, length, PACKET2_SIZE):
                        (
                            _din,
                            _tr,
                            pib1_raw,
                            pib2_raw,
                            packet_counter,
                            timestamp_us,
                            net_code,
                        ) = PKT_META.unpack_from(payload, offset)

                        sample_idx = meta["samples"]
                        meta["samples"] = sample_idx + 1

                        last_counter = state["last_counter"]
                        if last_counter is not None and packet_counter != last_counter + 1:
                            if packet_counter == 0:
                                meta["counter_restarts"] += 1
                            else:
                                meta["counter_gaps"] += 1
                        state["last_counter"] = packet_counter

                        pair = (pib1_raw, pib2_raw)
                        pib1_decoded = decode_pib_aux(pib1_raw)
                        pib2_decoded = decode_pib_aux(pib2_raw)
                        state["latest_pib1"] = pib1_decoded
                        state["latest_pib2"] = pib2_decoded
                        state["latest_pib2_nonzero"] = any(pib2_raw)
                        track_unique(pib1_raw, "phase_unique_pib1", "phase_unique_pib1_set")
                        track_unique(pib2_raw, "phase_unique_pib2", "phase_unique_pib2_set")

                        if state["force_record"] or pair != state["prev_pib_pair"]:
                            state["force_record"] = False
                            state["prev_pib_pair"] = pair
                            if len(meta["aux_changes"]) < MAX_AUX_CHANGES:
                                meta["aux_changes"].append(
                                    {
                                        "phase": state["phase"],
                                        "sample_index": sample_idx,
                                        "monotonic": now_mono,
                                        "packet_counter": packet_counter,
                                        "timestamp_us": timestamp_us,
                                        "net_code": net_code,
                                        "pib1_aux": pib1_decoded,
                                        "pib2_aux": pib2_decoded,
                                    }
                                )
                            else:
                                meta["aux_changes_dropped"] += 1
        except (EOFError, OSError, ValueError) as exc:
            if not stop.is_set():
                with lock:
                    meta["errors"].append(f"data reader: {exc!r}")

    def notification_reader(sock: socket.socket) -> None:
        buf = b""
        try:
            while not stop.is_set():
                try:
                    chunk = sock.recv(4096)
                except socket.timeout:
                    continue
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    text = line.decode(errors="replace").strip()
                    if not text:
                        continue
                    with lock:
                        meta["notifications"].append({"monotonic": time.monotonic(), "text": text})
                    if "ntn_AmpPowerOn" in text:
                        power_on.set()
        except OSError:
            pass

    def send(
        name: str,
        value: int = 0,
        channel: int = 0,
        require_ok: bool = True,
    ) -> str:
        assert cmd_sock is not None and cmd_file is not None
        with lock:
            phase_now = state["phase"]
            sample_before = meta["samples"]
        entry: Dict[str, object] = {
            "command": name,
            "port": "command",
            "amp_id": args.amp_id,
            "channel": channel,
            "value": value,
            "phase": phase_now,
            "monotonic_before": time.monotonic(),
            "sample_before": sample_before,
        }
        cmd_sock.sendall(f"(sendCommand {name} {args.amp_id} {channel} {value})\n".encode())
        raw_reply = cmd_file.readline()
        reply = raw_reply.decode(errors="replace").strip() if raw_reply else ""
        with lock:
            sample_after = meta["samples"]
            entry.update(
                {
                    "reply": reply,
                    "monotonic_after": time.monotonic(),
                    "sample_after": sample_after,
                }
            )
            meta["commands"].append(entry)
        if require_ok and "(status complete)" not in reply:
            raise RuntimeError(f"{name} failed: {reply!r}")
        return reply

    def send_data_listen(data_sock: socket.socket) -> None:
        with lock:
            phase_now = state["phase"]
            sample_before = meta["samples"]
        msg = f"(sendCommand cmd_ListenToAmp {args.amp_id} 0 0)\n"
        t0 = time.monotonic()
        data_sock.sendall(msg.encode())
        with lock:
            meta["commands"].append(
                {
                    "command": "cmd_ListenToAmp",
                    "port": "data",
                    "amp_id": args.amp_id,
                    "channel": 0,
                    "value": 0,
                    "phase": phase_now,
                    "monotonic_before": t0,
                    "monotonic_after": time.monotonic(),
                    "sample_before": sample_before,
                    "sample_after": meta["samples"],
                    "reply": None,
                }
            )

    def wait_for_samples(timeout_s: float = 5.0) -> None:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            with lock:
                if meta["samples"] > 0:
                    return
                if meta["errors"]:
                    raise RuntimeError(f"Data stream error while waiting for samples: {meta['errors']}")
            time.sleep(0.05)
        raise RuntimeError(f"No packets received on data port within {timeout_s:.1f} s")

    def record_phase(phase_name: str, duration_s: float, prompt_text: Optional[str] = None) -> None:
        if prompt_text:
            print(f"\n--- Phase: {phase_name} ({duration_s:g} s) ---", flush=True)
            print(prompt_text, flush=True)
            input("Press Enter when ready (or Ctrl+C to abort)... ")
        else:
            print(f"\n--- Phase: {phase_name} ({duration_s:g} s) ---", flush=True)

        with lock:
            start_sample = meta["samples"]
            state["phase"] = phase_name
            state["force_record"] = True
            state["phase_unique_pib1"] = []
            state["phase_unique_pib1_set"] = set()
            state["phase_unique_pib2"] = []
            state["phase_unique_pib2_set"] = set()

        t_start = time.monotonic()
        t_end = t_start + duration_s
        tick = 0
        while True:
            now = time.monotonic()
            remaining = t_end - now
            if remaining <= 0:
                break
            time.sleep(min(1.0, remaining))
            tick += 1
            elapsed = time.monotonic() - t_start
            with lock:
                samples_now = meta["samples"]
                pib1 = dict(state["latest_pib1"]) if state["latest_pib1"] is not None else None
                pib2 = dict(state["latest_pib2"]) if state["latest_pib2"] is not None else None
                pib2_nonzero = bool(state["latest_pib2_nonzero"])
                errors_now = list(meta["errors"])
                meta["snapshots"].append(
                    {
                        "phase": phase_name,
                        "elapsed_s": round(elapsed, 3),
                        "samples": samples_now,
                        "pib1_aux": pib1,
                        "pib2_aux": pib2,
                    }
                )
            if errors_now:
                raise RuntimeError(f"Stream error during phase {phase_name}: {errors_now}")
            if pib1 is not None:
                line = f"[{phase_name} {elapsed:4.1f}/{duration_s:g}s] samples={samples_now}  {format_pib_summary('pib1', pib1)}"
                if pib2_nonzero and pib2 is not None:
                    line += f"  |  {format_pib_summary('pib2', pib2)}"
            else:
                line = f"[{phase_name} {elapsed:4.1f}/{duration_s:g}s] samples={samples_now}  (waiting for packet)"
            print(line, flush=True)

        amp_status_reply = send("cmd_GetAmpStatus", require_ok=False)
        with lock:
            end_sample = meta["samples"]
            unique_pib1 = list(state["phase_unique_pib1"])
            unique_pib2 = list(state["phase_unique_pib2"])
            meta["phases"].append(
                {
                    "name": phase_name,
                    "start_sample": start_sample,
                    "end_sample": end_sample,
                    "duration_s": round(time.monotonic() - t_start, 3),
                    "amp_status_reply": amp_status_reply,
                    "unique_pib1_hex": unique_pib1,
                    "unique_pib2_hex": unique_pib2,
                }
            )
        print(
            f"Phase {phase_name} done: {end_sample - start_sample} samples, "
            f"{len(unique_pib1)} unique pib1_aux, {len(unique_pib2)} unique pib2_aux",
            flush=True,
        )

    try:
        if args.raw is not None:
            args.raw.parent.mkdir(parents=True, exist_ok=True)
            raw_file = args.raw.open("wb")

        print(f"Connecting to {args.host} ({args.cmd_port}/{args.notify_port}/{args.data_port})...", flush=True)
        cmd_sock = connect_ipv4(args.host, args.cmd_port, timeout=5.0)
        sockets.append(cmd_sock)
        cmd_sock.settimeout(12.0)
        cmd_file = cmd_sock.makefile("rb")

        notify_sock = connect_ipv4(args.host, args.notify_port, timeout=5.0)
        sockets.append(notify_sock)
        notify_sock.settimeout(1.0)

        data_sock = connect_ipv4(args.host, args.data_port, timeout=5.0)
        sockets.append(data_sock)
        data_sock.settimeout(1.0)

        for target, sock in ((notification_reader, notify_sock), (data_reader, data_sock)):
            worker = threading.Thread(target=target, args=(sock,), daemon=True)
            workers.append(worker)
            worker.start()
        time.sleep(0.2)

        details_reply = send("cmd_GetAmpDetails")
        details = parse_amp_details(details_reply)
        meta["amplifier_details_raw"] = details_reply
        meta["amplifier_details"] = details
        print(f"Amplifier: {details_reply}", flush=True)

        if details.get("packet_format") != 2:
            raise RuntimeError(
                f"Expected PacketFormat2 (packet_format 2), got: {details.get('packet_format')!r}"
            )
        identified = True
        amp_type = str(details.get("amp_type", ""))
        is_na500 = amp_type == "NA500"

        send("cmd_Stop", require_ok=False)
        send("cmd_SetPower", 0, require_ok=False)
        send("cmd_ReceiveNotifications", require_ok=False)

        if is_na500:
            send("cmd_SetAmpTime", time.time_ns() // 1000, require_ok=False)
            send("cmd_SetPower", 1)
            print("Waiting for NA500 power-on notification...", flush=True)
            if power_on.wait(30.0):
                print("Amplifier powered on.", flush=True)
            else:
                print("Warning: no ntn_AmpPowerOn within 30 s; continuing.", flush=True)
                with lock:
                    meta["warnings"].append("No ntn_AmpPowerOn notification within 30 s")
            time.sleep(0.3)
            send("cmd_SetDecimatedRate", args.rate)
            send("cmd_DefaultAcquisitionState", require_ok=False)
            send("cmd_SetBufferedReference", 1)
            send("cmd_Start")
        else:
            send("cmd_GetPhysioConnectionStatus", require_ok=False)
            send("cmd_SetDecimatedRate", args.rate)
            send("cmd_SetPower", 1)
            send("cmd_DefaultAcquisitionState", require_ok=False)
            send("cmd_Start")
            send_data_listen(data_sock)

        wait_for_samples(5.0)
        print(f"Streaming active at {args.rate} Hz decimated ({amp_type or 'unknown'}).", flush=True)

        if args.no_prompt:
            if is_na500 and not args.no_enable_spo2:
                send("cmd_SetSpo2Enable", 1, require_ok=False)
            record_phase("capture", args.duration)
        else:
            if is_na500:
                record_phase("before_enable", args.baseline_duration)
                if not args.no_enable_spo2:
                    send("cmd_SetSpo2Enable", 1, require_ok=False)
                record_phase(
                    "unplugged",
                    args.step_duration,
                    "Ensure the SpO2 sensor is UNPLUGGED from the amplifier.",
                )
            else:
                record_phase(
                    "unplugged",
                    min(args.step_duration, 6.0),
                    "Ensure the SpO2 sensor is UNPLUGGED from Physio16.",
                )
            record_phase(
                "off_finger",
                args.step_duration,
                "Plug the SpO2 sensor into the amplifier, keeping it OFF any finger.",
            )
            record_phase(
                "on_finger",
                args.duration,
                "Place the SpO2 sensor on a finger and wait a few seconds for it to settle.",
            )

        meta["complete"] = True
        return 0
    except KeyboardInterrupt:
        print("\nCapture interrupted by user.", flush=True)
        with lock:
            meta["warnings"].append("Interrupted by user")
        return 130
    except BaseException as exc:
        with lock:
            meta["errors"].append(repr(exc))
        print(f"Error: {exc}", file=sys.stderr, flush=True)
        return 1
    finally:
        if cmd_sock is not None and identified:
            for cleanup_cmd, cleanup_val in (("cmd_Stop", 0), ("cmd_SetPower", 0)):
                try:
                    send(cleanup_cmd, cleanup_val, require_ok=False)
                except Exception as exc:
                    with lock:
                        meta["errors"].append(f"cleanup {cleanup_cmd}: {exc!r}")

        stop.set()
        if cmd_file is not None:
            try:
                cmd_file.close()
            except OSError:
                pass
        for sock in sockets:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass
        for worker in workers:
            worker.join(timeout=3.0)
        if raw_file is not None:
            raw_file.close()

        meta["finished_utc"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
        print(
            f"\nSaved {args.out} "
            f"({meta['samples']} samples, {len(meta['aux_changes'])} aux transitions, "
            f"complete={meta['complete']})",
            flush=True,
        )
        if args.raw is not None:
            print(f"Saved raw PacketFormat2 payloads to {args.raw}", flush=True)


if __name__ == "__main__":
    raise SystemExit(main())
