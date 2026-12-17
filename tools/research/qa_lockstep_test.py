"""Integration checks for a Windows QA build and a user-supplied Dreamcast disc.

Requires Pillow. Run with python tools/research/qa_lockstep_test.py <helper.exe> <disc.cue>.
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

from PIL import Image


def video_mmio(fb_r_ctrl, spg_control, scaler=1024):
    mmio = bytearray(0x10000)
    struct.pack_into("<I", mmio, 0x8044, fb_r_ctrl)
    struct.pack_into("<I", mmio, 0x80D0, spg_control)
    struct.pack_into("<I", mmio, 0x80F4, scaler)
    return mmio


def check_strip(path, doubled=False):
    with Image.open(path) as image:
        assert image.size == (640, 480)
        rgb = image.convert("RGB").tobytes()
    bg, red = b"\x00\x30\x60", b"\xff\x00\x00"
    for y in range(480):
        x = 16 + ((y + 1) // 2 if doubled else y)
        expected = bg * x + red * 128 + bg * (640 - x - 128)
        assert rgb[y * 1920 : (y + 1) * 1920] == expected, (path, y)


def make_snapshot(path, video=(), translucent=False, split=False, shadow=False, layers=1):
    def words(*values):
        return struct.pack(f"<{len(values)}I", *values)

    def point(x, y, end=False, z=0.5, color=0xFFFF0000):
        return struct.pack(
            "<I3f4I", 0xF0000000 if end else 0xE0000000, x, y, z, 0, 0, color, 0
        )

    def registers(top, opens_frame):
        # Toy Commander stores the diagonal first. A duplicate fourth corner
        # leaves the upper left of this background uncovered.
        xy = ((0, 480), (640, 0), (640, 480)) if shadow else ((0, 0), (640, 0), (0, 480))
        return (
            bytes(268)
            + b"".join(struct.pack("<3f", x, y, 0.001) for x, y in xy)
            + words(*([0xFF003060] * 3), 0, top, 639, 479, opens_frame, 640, 128, 0, 0, 0xFFFFFFFF)
        )

    def submission(regs, ta, tr=b""):
        tr_volume = b""
        if shadow:
            # A single final inclusion triangle nearer than the blue receiver.
            tr_volume = (
                words(0x83820040, 0x20000000, 0, 0, 0, 0, 0, 0)
                + struct.pack("<I9f24x", 0xF0000000, 0, 0, 0.4, 640, 0, 0.4, 0, 480, 0.4)
                + bytes(32)
            )
        return (
            b"DCTA"
            + words(2, 43, 1)
            + regs
            + bytes(4100)
            + words(int(shadow or layers > 1), 1, len(ta), 0, len(tr), len(tr_volume), 0)
            + ta
            + tr
            + tr_volume
        )

    # The strip advances one pixel per scanline from y=0 through y=479.
    def strip(pcw, color):
        return (
            words(pcw, 0xE0000000, 0x20800000, 0, 0, 0, 0, 0)
            + point(16, 0, color=color)
            + point(144, 0, color=color)
            + point(496, 480, color=color)
            + point(624, 480, True, color=color)
            + bytes(32)
        )

    ta = strip(0x80840002, 0xFFFF0000)
    # Half-alpha blue behind the strip, in front of the background. GEQUAL
    # should leave a black hole in every isolated translucent channel.
    tr = b""
    if translucent or shadow or layers > 1:
        tr = words(0x82840082 if shadow else 0x82840002, 0xC0000000, 0x94900000, 0, 0, 0, 0, 0)
        # Keep the layer-limit stress case local to an 8x8 patch.
        w, h = (8, 8) if layers > 1 else (640, 480)
        for x, y in ((0, 0), (w, 0), (0, h), (w, h)):
            tr += point(x, y, bool(x and y), 0.25, 0x800000FF)
        tr = tr * layers + bytes(32)
    regs = registers(0, 1)
    fifo = submission(regs, ta, tr)
    second = fifo
    if split:
        # The second strip is green. Its user tile starts at y=224, but
        # framebuffer writes start at y=241, leaving row 240 untouched.
        green = words(0x20000000, 0, 0, 0, 0, 7, 19, 14)
        green += strip(0x80860002, 0xFF00FF00)
        second = submission(registers(241, 0), green)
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
    chunks.extend(("MMIO", i, data) for i, data in enumerate(video))
    for i in range(2):
        chunks.extend(
            [
                ("GPU0", i, regs),
                ("VRAM", i, bytes(8388608)),
                ("ARAM", i, bytes(2097152)),
                ("AUD0", i, bytes(32768 + 64 * 36)),
                ("FIFO", i, fifo + (second if i else b"")),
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


def check_channels(invoke, root, snap, pack):
    make_snapshot(snap, translucent=True)
    plain = invoke("plain", *pack)
    folder = root / "channels"
    tapped = invoke("tapped", *pack, "--qa-channel-dump", "all", "--qa-channel-dir", str(folder))
    for path in plain.rglob("*"):
        rel = path.relative_to(plain)
        if path.is_file() and not rel.parts[0].startswith(".state-"):
            assert (tapped / rel).read_bytes() == path.read_bytes(), rel
    for i in (1, 2):
        frame = folder / f"frame_{i:06}"
        assert len(list(frame.glob("*.png"))) == 18
        check_strip(frame / "pass_opaque_isolated.png")
        for name, value in {
            "isolated": (0, 0, 255), "base_col": (0, 0, 255), "tex": (255, 255, 255),
            "alpha": (128, 128, 128), "offset_col": (0, 0, 0), "fog": (0, 0, 0),
        }.items():
            with Image.open(frame / f"pass_punch_through_{name}.png") as image:
                assert image.getbbox() is None
            with Image.open(frame / f"pass_translucent_{name}.png") as image:
                assert image.mode == "RGB" and image.size == (640, 480)
                for y in range(480):
                    x = 16 + y
                    assert image.getpixel((x, y)) == (0, 0, 0), (name, x, y)
                    assert image.getpixel((x + 128, y)) == value, (name, x, y)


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
    # The port's VGA mode with an unprogrammed scaler and then unit scale.
    make_snapshot(
        snap, [video_mmio(0x00800005, 0, scaler=0), video_mmio(0x00800005, 0)]
    )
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
    assert meta["gpu_backend"] == "d3d11_oit_hidden"
    assert meta["oit"] == {"layers": 256, "buffer_bytes": 2**31, "modifier_volumes": True}
    for i in (1, 2):
        folder = out / f"passes/frame_{i:06}"
        passes = json.loads((folder / "passes.json").read_text())["passes"]
        assert len(passes) == 6 * i
        assert passes[1]["list_type"] == "opaque" and passes[1]["draws_in_pass"] == 2
        assert passes[1]["changed_pixels"] > 0
        check_strip(folder / passes[1]["png"])
        final = out / f"frames/frame_{i:06}.png"
        check_strip(final)
        assert (folder / passes[-1]["png"]).read_bytes() == final.read_bytes()
    # With vclk_div clear, only the progressive frame is capped at 240 lines.
    make_snapshot(snap, [video_mmio(5, 0), video_mmio(5, 0x10)])
    modes = invoke("modes", *pack)
    check_strip(modes / "frames/frame_000001.png", doubled=True)
    check_strip(modes / "frames/frame_000002.png")
    # A half-height source must not leak into a legacy frame without MMIO.
    make_snapshot(snap, [video_mmio(0x00800005, 0, scaler=512)])
    scaled = invoke("scaled", *pack)
    check_strip(scaled / "frames/frame_000001.png", doubled=True)
    check_strip(scaled / "frames/frame_000002.png")
    make_snapshot(snap, [bytes(0x8000)])
    invoke("short-mmio", *pack, fail=True)
    make_snapshot(snap)
    legacy = invoke("legacy", *pack)
    check_strip(legacy / "frames/frame_000001.png")
    make_snapshot(snap, split=True)
    split = invoke("split", *pack)
    with Image.open(split / "frames/frame_000002.png") as image:
        image = image.convert("RGB")
        for y in range(480):
            expected = (255, 0, 0) if y < 241 else (0, 255, 0)
            assert image.getpixel((16 + y, y)) == expected, y
    make_snapshot(snap, shadow=True)
    shadow = invoke("shadow", *pack)
    check_strip(shadow / "passes/frame_000001/pass_01.png")
    with Image.open(shadow / "frames/frame_000001.png") as image:
        image = image.convert("RGB")
        # Identical background and half-alpha blue, inside vs outside the volume.
        assert image.getpixel((200, 40)) == (0, 24, 112)
        assert image.getpixel((600, 100)) == (0, 24, 176)
        assert image.getpixel((80, 40)) == (255, 0, 0)
    make_snapshot(snap, layers=256)
    limit = invoke("layer-limit", *pack)
    with Image.open(limit / "frames/frame_000001.png") as image:
        assert image.convert("RGB").getpixel((1, 1)) == (0, 0, 255)
    make_snapshot(snap, layers=257)
    overflow = invoke("layer-overflow", *pack, fail=True)
    assert not json.loads((overflow / "meta.json").read_text())["complete"]
    check_channels(invoke, root, snap, pack)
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
        "PASS GPU pack replay, split clipping, OIT shadows and layer limits, "
        "channel dumps, checksum rejection, paused controls and state round trip"
    )
