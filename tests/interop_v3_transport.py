"""Exercise the real serve adapter using a separately started, isolated KnotLink 3.2 relay."""
import argparse
import json
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import uuid


def send(sock, payload):
    sock.sendall(b"KK\x00\x02" + struct.pack(">I", len(payload)) + payload)


def read(sock):
    def exact(size):
        data = bytearray()
        while len(data) < size:
            part = sock.recv(size - len(data))
            if not part:
                raise EOFError("The fixture peer disconnected")
            data.extend(part)
        return bytes(data)
    assert exact(4) == b"KK\x00\x02"
    length = struct.unpack(">I", exact(4))[0]
    assert 0 < length <= 256 * 1024
    return json.loads(exact(length))


def verify(work, ports):
    instance = json.loads((work / "ready.json").read_bytes())["instanceId"]
    session = str(uuid.uuid4())

    def call(kind, body):
        rid = str(uuid.uuid4())
        request = dict(v=3, type=kind, rid=rid, instanceId=instance, body=body)
        wire = json.dumps(request, ensure_ascii=False).replace("&", r"\u0026").encode()
        with socket.create_connection(("127.0.0.1", ports["6376"]), 5) as channel:
            send(channel, ("frmc3-q." + instance + "&*&").encode() + wire)
            answer = read(channel)
        assert answer["ok"] and answer["rid"] == rid and answer["instanceId"] == instance, answer
        return answer["body"]

    assert call("hello", {})["product"] == "minebackup"
    binding = dict(sessionId=session, worldRoot=str(work / "source"), environment="integrated")
    binding["targetRef"] = call("match", binding)["targets"][0]["targetRef"]
    with socket.create_connection(("127.0.0.1", ports["6372"]), 5) as signals:
        send(signals, ("frmc3-s." + instance + "." + session).encode())
        owner = call("bind", binding)
        def run(kind, options):
            op = str(uuid.uuid4())
            request = dict(operationId=op, kind=kind, sessionId=session, bindingId=owner["bindingId"],
                           admissionRef=owner["admissionRef"], targetRef=binding["targetRef"], options=options)
            call("submit", request)
            call("submit", request)
            seen = set()
            limit = time.monotonic() + 45
            while time.monotonic() < limit:
                snapshot = call("get", dict(operationId=op, sessionId=session))
                step = snapshot.get("step")
                if step and step["stepId"] not in seen:
                    seen.add(step["stepId"])
                    action = dict(operationId=op, sessionId=session, stepId=step["stepId"], verb="claim")
                    call("step", action)
                    action.update(verb="ack", outcome={"saveAndFreeze": "frozen", "thaw": "thawed",
                                                      "saveAndExit": "released", "open": "opened"}[step["kind"]])
                    if step["kind"] == "thaw":
                        action["continuous"] = True
                    call("step", action)
                elif snapshot["state"] == "finished" and snapshot.get("followUp") != "waiting":
                    assert snapshot["result"]["outcome"] == "succeeded", snapshot
                    return snapshot
                time.sleep(0.02)
            raise TimeoutError(f"Operation {op} never settled")

        result = run("backup", {"protect": True, "comment": "岩&*&矿"})["result"]
        assert result["important"] and read(signals)["sessionId"] == session
        marker = work / "source" / "marker.txt"
        marker.write_text("after")
        restored = run("restore", {"backupRef": result["backupRef"]})
        assert restored["disk"] == "committed" and restored["followUp"] == "opened"
        assert marker.read_text() == "before"
        call("leave", dict(sessionId=session, bindingId=owner["bindingId"]))


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("driver", type=Path)
    p.add_argument("sevenzip", type=Path)
    p.add_argument("ports", type=Path)
    args = p.parse_args()
    ports = json.loads(args.ports.read_text())
    assert not ({6370, 6372, 6376, 6378} & set(ports.values()))
    with tempfile.TemporaryDirectory() as root:
        work = Path(root).resolve() / "candidate"
        command = [args.driver.resolve(), args.sevenzip.resolve(), work, "--interop-listen", args.ports.resolve()]
        with subprocess.Popen(command) as process:
            try:
                limit = time.monotonic() + 25
                while not (work / "ready.json").is_file():
                    if process.poll() is not None or time.monotonic() >= limit:
                        raise RuntimeError("The isolated endpoint did not start")
                    time.sleep(0.05)
                verify(work, ports)
            finally:
                if work.exists():
                    (work / "stop").touch()
                try:
                    process.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    process.kill()
        print("Real relay / protected backup / restore passed")
