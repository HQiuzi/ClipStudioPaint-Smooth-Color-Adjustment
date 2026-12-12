import sqlite3
import struct
import tempfile
import unittest
from pathlib import Path

from clip_cleanup import Unsupported, clean_copy


def chunk(tag, data):
    return tag + struct.pack(">Q", len(data)) + data


def fixture(path, sparse_rowids=False):
    video = b"opaque timelapse data" * 8
    key = b"extrnlid" + b"A" * 32
    external = chunk(b"CHNKExta", struct.pack(">Q", len(key)) + key + struct.pack(">Q", len(video)) + video)
    db = sqlite3.connect(":memory:")
    try:
        db.executescript("""
            CREATE TABLE Canvas (Id INTEGER PRIMARY KEY);
            CREATE TABLE Layer (Id INTEGER PRIMARY KEY, Name TEXT);
            CREATE TABLE ExternalChunk (ExternalID BLOB, Offset INTEGER);
            CREATE TABLE TimeLapseBlob (BlobData BLOB);
            CREATE TABLE Scratch (Id INTEGER PRIMARY KEY, Data BLOB);
            INSERT INTO Canvas VALUES (1);
            INSERT INTO Layer VALUES (3, '图层');
            INSERT INTO Scratch VALUES (1, zeroblob(163840));
            DELETE FROM Scratch;
        """)
        db.execute("INSERT INTO ExternalChunk VALUES (?, 80)", (key,))
        db.execute("INSERT INTO TimeLapseBlob(rowid, BlobData) VALUES (?, ?)", (8 if sparse_rowids else 1, key))
        db.commit()
        database = db.serialize()
    finally:
        db.close()
    head = chunk(b"CHNKHead", struct.pack(">QQQ", 256, 80 + len(external), 16) + bytes(16))
    body = head + external + chunk(b"CHNKSQLi", database) + chunk(b"CHNKFoot", b"")
    path.write_bytes(b"CSFCHUNK" + struct.pack(">QQ", 24 + len(body), 24) + body)


class CleanupTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.src = Path(tmp.name) / "原稿.clip"
        self.dst = self.src.with_name("清理.clip")
        fixture(self.src)

    def test_preserves_external_bytes_and_is_idempotent(self):
        before = self.src.read_bytes()
        saved = clean_copy(self.src, self.dst)
        after = self.dst.read_bytes()
        self.assertGreater(saved, 0)
        self.assertEqual(len(before) - len(after), saved)
        offset = struct.unpack_from(">Q", before, 48)[0]
        self.assertEqual(before[16:offset], after[16:offset])
        self.assertEqual(self.src.read_bytes(), before)
        second = self.dst.with_name("second.clip")
        self.assertEqual(clean_copy(self.dst, second), 0)
        self.assertFalse(second.exists())

    def test_existing_output_is_untouched(self):
        self.dst.write_bytes(b"existing")
        with self.assertRaises(Unsupported):
            clean_copy(self.src, self.dst)
        self.assertEqual(self.dst.read_bytes(), b"existing")

    def test_unrecognized_layout_is_rejected(self):
        damaged = bytearray(self.src.read_bytes())
        damaged[80:88] = b"CHNK????"
        self.src.write_bytes(damaged)
        with self.assertRaises(Unsupported):
            clean_copy(self.src, self.dst)
        self.assertFalse(self.dst.exists())

    def test_vacuum_must_preserve_implicit_rowids(self):
        fixture(self.src, sparse_rowids=True)
        try:
            clean_copy(self.src, self.dst)
        except Unsupported:
            self.assertFalse(self.dst.exists())
            return
        # SQLite versions that retain implicit rowids may produce a copy.
        copy = self.dst.read_bytes()
        offset = struct.unpack_from(">Q", copy, 48)[0]
        db = sqlite3.connect(":memory:")
        try:
            db.deserialize(copy[offset + 16:-16])
            self.assertEqual(db.execute("SELECT rowid FROM TimeLapseBlob").fetchone(), (8,))
        finally:
            db.close()


if __name__ == "__main__":
    unittest.main()
