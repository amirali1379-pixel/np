import importlib.util
import struct
import tempfile
import unittest
from pathlib import Path

MODULE_PATH = Path(__file__).resolve().parents[1] / "gbmem_dump.py"
SPEC = importlib.util.spec_from_file_location("gbmem_dump", MODULE_PATH)
gbmem_dump = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(gbmem_dump)


class GameBubbleTraceDumpTests(unittest.TestCase):
    def make_trace(self, records, footer=True):
        header = gbmem_dump.HEADER.pack(
            gbmem_dump.MAGIC, gbmem_dump.VERSION,
            gbmem_dump.HEADER.size, gbmem_dump.RECORD.size, 0, 12345, 0
        )
        body = b"".join(gbmem_dump.RECORD.pack(*record) for record in records)
        tail = (gbmem_dump.FOOTER.pack(gbmem_dump.FOOTER_MAGIC,
                                       gbmem_dump.FOOTER.size,
                                       len(records), 2) if footer else b"")
        handle = tempfile.NamedTemporaryFile(delete=False)
        handle.write(header + body + tail)
        handle.close()
        self.addCleanup(Path(handle.name).unlink, missing_ok=True)
        return Path(handle.name)

    def test_decode_and_directional_gaps(self):
        path = self.make_trace([
            (1_000, 0x1234, 64, 0, 17, 0),
            (25_000, 0x1234, 70, 0, 17, 0),
            (80_000, 0x1234, 90, 1, 17, 0),
        ])
        records, footer, truncated, _ = gbmem_dump.decode(path)
        rows, groups = gbmem_dump.add_gaps(records)
        self.assertEqual(len(rows), 3)
        self.assertEqual(footer[2], 3)
        self.assertEqual(truncated, 0)
        self.assertEqual(groups[("00001234", "OUT")], [24_000])
        self.assertEqual(groups[("00001234", "IN")], [])

    def test_interrupted_trace_without_footer(self):
        path = self.make_trace([(1_000, 1, 64, 1, 17, 0)], footer=False)
        records, footer, truncated, _ = gbmem_dump.decode(path)
        self.assertEqual(len(records), 1)
        self.assertIsNone(footer)
        self.assertEqual(truncated, 0)

    def test_rejects_bad_magic(self):
        path = self.make_trace([(1_000, 1, 64, 1, 17, 0)])
        data = bytearray(path.read_bytes())
        data[0] = 0
        path.write_bytes(data)
        with self.assertRaises(ValueError):
            gbmem_dump.decode(path)


if __name__ == "__main__":
    unittest.main()
