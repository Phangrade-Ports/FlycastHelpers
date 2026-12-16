"""Integration checks for a Windows QA build and a user-supplied Dreamcast disc.

Run with python tools/research/qa_lockstep_test.py <helper.exe> <disc.cue>.
No game data is shipped with the synthetic two-frame GPU pack.
"""

import hashlib
import json
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def make_snapshot(path):
    def words(*values):
        return struct.pack(f"<{len(values)}I", *values)

    def point(x, y, end=False):
        return struct.pack(
            "<I3f4I", 0xF0000000 if end else 0xE0000000, x, y, 0.5, 0, 0, 0xFFFF0000, 0
        )

    regs = (
        bytes(268)
        + struct.pack("<9f", 0, 0, 0.001, 640, 0, 0.001, 0, 480, 0.001)
        + words(*([0xFF003060] * 3), 0, 0, 639, 479, 1, 640, 128, 0, 0, 0xFFFFFFFF)
    )
    ta = (
        words(0x80840002, 0xE0000000, 0x20800000, 0, 0, 0, 0, 0)
        + point(100, 100)
        + point(400, 100)
        + point(250, 340, True)
        + bytes(32)
    )
    fifo = (
        b"DCTA"
        + words(2, 43, 1)
        + regs
        + bytes(4100)
        + words(0, 1, len(ta), 0, 0, 0, 0)
        + ta
    )
    meta = json.dumps(
        {
            "schema": "phangrade.qa_snapshot.v1",
            "console": "dreamcast_sh4",
            "tier": 2,
            "base_vblank": 42,
            "ram_byte_order": "little",
        }
    ).encode()
    chunks = [("META", 0, meta)]
    for i in range(2):
        chunks.extend(
            [
                ("GPU0", i, regs),
                ("VRAM", i, bytes(8388608)),
                ("ARAM", i, bytes(2097152)),
                ("AUD0", i, bytes(32768 + 64 * 36)),
                ("FIFO", i, fifo * (1 + i)),
            ]
        )
    data = bytearray(64 + 32 * len(chunks))
    for j, (tag, i, payload) in enumerate(chunks):
        struct.pack_into(
            "<8sIHHQII",
            data,
            64 + j * 32,
            tag.encode(),
            1,
            0,
            i,
            len(data),
            len(payload),
            len(payload),
        )
        data += payload + bytes(-len(payload) % 16)
    struct.pack_into(
        "<8sIHHIIQIIQ",
        data,
        0,
        b"QASNAP01",
        1,
        1,
        2,
        42,
        2,
        946684811,
        len(chunks),
        0,
        len(data) + 32,
    )
    data += hashlib.sha256(data).digest()
    path.write_bytes(data)


def control(cmd, root):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        addr = sock.getsockname()
    state = str(root / "control.state")
    proc = subprocess.Popen(
        cmd
        + [
            "--qa-control",
            f"tcp:127.0.0.1:{addr[1]}",
            "--qa-start-paused",
            "--qa-stop-vblank",
            "20",
            "--qa-export",
            "cpu,audio",
            "--qa-export-dir",
            "control",
        ],
        cwd=root,
    )
    try:
        for _ in range(120):
            assert proc.poll() is None, proc.returncode
            try:
                sock = socket.create_connection(addr, 0.3)
                break
            except OSError:
                time.sleep(0.05)
        else:
            raise TimeoutError("Control endpoint did not start")
        sock.settimeout(20)
        with sock, sock.makefile("rwb") as stream:

            def call(command, **args):
                stream.write(
                    json.dumps({"cmd": command, "args": args}).encode() + b"\n"
                )
                stream.flush()
                response = json.loads(stream.readline())
                assert response["ok"], response
                return response["result"]

            assert call("status")["paused"]
            call("set_pad", player=0, buttons=4, lx=-32, ly=65)
            assert call("step_vblanks", count=2, capture=True)["vblank"] == 2
            assert call("status")["paused"]
            call("savestate", path=state)
            saved = call("regs")
            assert call("step_vblanks", count=1)["vblank"] == 3
            call("loadstate", path=state)
            assert call("regs") == saved
            assert call("capture_now")["vblank"] == 3
            call("exit")
        assert proc.wait(20) == 0
        out = root / "control"
        assert json.loads((out / "meta.json").read_text())["complete"]
        assert (out / "frames/frame_000002.png").is_file()
        assert (out / "capture_000003.json").is_file()
        pad = json.loads((out / "vblank_digests.jsonl").read_text().splitlines()[0])[
            "pad0"
        ]
        assert (pad["buttons"], pad["lx"], pad["ly"]) == ("0x0004", -32, 65)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def run(cmd, root):
    def invoke(name, *args, fail=False):
        result = subprocess.run(
            cmd + ["--qa-export-dir", name, *args], cwd=root, timeout=45, check=False
        )
        assert bool(result.returncode) == fail, (name, result.returncode)
        return root / name

    snap = root / "sample.qasnap"
    make_snapshot(snap)
    pack = [
        "--qa-export",
        "all",
        "--qa-step-frames",
        "2",
        "--qa-load-snapshot",
        str(snap),
        "--qa-pass-dump-frame",
        "1-2",
    ]
    out = invoke("gpu", *pack)
    meta = json.loads((out / "meta.json").read_text())
    assert meta["complete"] and meta["snapshot_base_vblank"] == 42
    assert meta["audio_total_frames"] == 1470
    for i in (1, 2):
        folder = out / f"passes/frame_{i:06}"
        passes = json.loads((folder / "passes.json").read_text())["passes"]
        assert len(passes) == 6 * i
        assert passes[1]["list_type"] == "opaque" and passes[1]["draws_in_pass"] == 2
        assert passes[1]["changed_pixels"] > 0
        assert (folder / passes[-1]["png"]).read_bytes() == (
            out / f"frames/frame_{i:06}.png"
        ).read_bytes()
    with snap.open("r+b") as f:
        f.seek(24)
        f.write(b"\xff")
    invoke("corrupt", *pack, fail=True)
    control(cmd, root)
    out = invoke(
        "cold",
        "--qa-step-frames",
        "5",
        "--qa-save-state-vblanks",
        "2",
        "--qa-export",
        "cpu,audio",
    )
    restored = invoke(
        "restored",
        "--qa-step-frames",
        "3",
        "--qa-load-state",
        str(out / "states/vblank_000002.state"),
        "--qa-export",
        "cpu,audio",
    )

    def timeline(folder):
        for row in map(
            json.loads, (folder / "vblank_digests.jsonl").read_text().splitlines()
        ):
            yield (
                row["emu_tick"],
                row["cpu_digest"],
                row["fpu_simd_digest"],
                row["audio"]["pcm_vblank_digest"],
            )

    assert list(timeline(out))[2:] == list(timeline(restored))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(
            [
                str(Path(sys.argv[1]).resolve()),
                "--qa-headless",
                str(Path(sys.argv[2]).resolve()),
            ],
            Path(tmp),
        )
    print(
        "PASS GPU pack replay, checksum rejection, paused controls and state round trip"
    )
