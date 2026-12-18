# SPDX-License-Identifier: GPL-2.0-only
"""Offline wire-format checks, without a device or a mounted partition."""
import io
import struct
import unittest
import zlib

from parse_freeze import PAGE, RING, SLOT, extract
from parse_kernel_log import HEAD, FOOTER, LIMIT


def sample(boot=9, sid=42):
    name = b"op_kernel_log".ljust(16, b"\0").hex()
    body = (f"OPFZ1 sid={sid:016x} boot={boot} ns=5000000000 cpu=2 pid=17 "
            f"comm={name} stale=80 wb_ns=123 ready=1 stack=irq fn+0x4/0x8 ").encode()
    return b"<6>[ 5.000] " + body + b" crc=%08x\n" % zlib.crc32(body)


def page(line, seq=0):
    buf = bytearray(PAGE)
    buf[:len(line)] = line
    FOOTER.pack_into(buf, LIMIT, b"OPK515R1", 9, 42, seq, seq, seq, len(line), 0)
    struct.pack_into("<I", buf, PAGE - 4, zlib.crc32(buf))
    return buf


def image(payload, offset=0, slot=1):
    stream = io.BytesIO()
    stream.seek(offset)
    stream.write(struct.pack("<Q10s", 10, b"PHOENIX2.0"))
    stream.seek(offset + RING - 1)
    stream.write(b"\0")
    stream.seek(offset + PAGE + slot * SLOT)
    stream.write(payload)
    stream.seek(0)
    return stream


class FreezeTests(unittest.TestCase):
    def test_console_crc_and_unbound_early_sample(self):
        bad = sample().replace(b"pid=17", b"pid=18")
        rows = list(extract(io.BytesIO(bad + sample(0) + sample()[:-5]), "console"))
        self.assertEqual(len(rows), 1)
        self.assertIsNone(rows[0]["boot"])
        self.assertEqual(rows[0]["comm"], "op_kernel_log")
        self.assertEqual(rows[0]["stale_mask"], 128)

    def test_legacy_slot_reuse_and_wrong_slot(self):
        data = sample() + sample(1, 43) + sample(8) + sample(0)
        rows = list(extract(image(data, HEAD), "reserve5"))
        self.assertEqual([(r["boot"], int(r["sid"], 16)) for r in rows], [(9, 42), (1, 43)])

    def test_session_mismatch_torn_page_and_early_binding(self):
        bad = page(sample(), 1)
        bad[1000] ^= 1
        data = page(sample(0) + sample(1) + sample(9, 99)) + bad
        rows = list(extract(image(data), "kernel_log-ring"))
        self.assertEqual([r["boot"] for r in rows], [9])

    def test_wrap_and_old_frame(self):
        stream = image(page(sample(), 512) + page(sample(), 513) + page(sample(), 2), HEAD)
        self.assertEqual(len(list(extract(stream, "kernel_log"))), 3)

    def test_wrong_slot_and_wrong_page_position(self):
        self.assertFalse(list(extract(image(page(sample()), slot=0), "kernel_log-ring")))
        self.assertFalse(list(extract(image(page(sample(), 1)), "kernel_log-ring")))

    def test_geometry(self):
        with self.assertRaises(ValueError):
            list(extract(image(sample()), "reserve5"))
        with self.assertRaises(ValueError):
            list(extract(io.BytesIO(bytes(RING)), "reserve5-ring"))


if __name__ == "__main__":
    unittest.main()
