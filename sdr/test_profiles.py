"""Synthetic files only. No firmware or hardware required."""
import tempfile
import unittest
from pathlib import Path
from s2_profile_preflight import inspect_local, PLAIN_CHECKSUMS


class ProfileChecks(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "pigeon_current_type").write_text("za530_pro\r\n")
        self.profile = self.root / "za530_pro"
        self.profile.mkdir()
        for name, value in zip(("ap.img", "l1c.img"), PLAIN_CHECKSUMS["za530_pro"]):
            (self.profile / name).write_bytes(b"IM*H" + bytes(0x94) + bytes.fromhex(value)[::-1])

    def test_auto_and_wrong_pair(self):
        self.assertIs(inspect_local(self.root, "auto")["header_matches_reference"], True)
        self.assertIsNone(inspect_local(self.profile, "root")["header_matches_reference"])
        (self.profile / "ap.img").write_bytes(b"IM*H" + bytes(0x98))
        self.assertIs(inspect_local(self.root, "za530_pro")["header_matches_reference"], False)

    def test_reject_traversal_and_short_headers(self):
        with self.assertRaises(ValueError):
            inspect_local(self.root, "../../")
        (self.profile / "ap.img").write_bytes(b"IM*H")
        with self.assertRaises(ValueError):
            inspect_local(self.root, "auto")

    def test_incomplete_profile_does_not_fall_back(self):
        (self.profile / "l1c.img").rename(self.root / "l1c.img")
        with self.assertRaises(FileNotFoundError):
            inspect_local(self.root, "auto")


if __name__ == "__main__":
    unittest.main()
