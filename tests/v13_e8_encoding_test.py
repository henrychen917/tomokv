"""Serverless controls for the live encoding and accounting oracles."""
import unittest
from unittest.mock import patch, call

from rel11_encoding import live_mutation
from v13_e8_encoding import encoding, good_size


class LayoutChecks(unittest.TestCase):
    def setUp(self):
        self.server = {}

    def test_header_selection(self):
        for k, db, ttl, header in ((1, 0, False, 9), (1, 1, False, 13), (1, 0, True, 17),
                                  (1, 1, True, 21), (254, 0, True, 270), (255, 0, True, 275),
                                  (256, 1, True, 276)):
            with patch("v13_e8_encoding.good_size", wraps=good_size) as rounded:
                self.assertEqual(encoding(self.server, k, 1024, db=db, ttl=ttl), b"embstr")
                self.assertEqual(rounded.call_args_list,
                                 [call(header + 1024), call(header + 8), call(1024)])
            self.assertEqual(encoding(self.server, k, 1025, db=db, ttl=ttl), b"raw")
            self.assertEqual(encoding(self.server, k, 0, db=db, ttl=ttl), b"embstr")

    def test_quarter_premium(self):
        for one, expected in ((125, b"embstr"), (126, b"raw")):
            with patch("v13_e8_encoding.good_size", side_effect=[one, 20, 80]):
                self.assertEqual(encoding(self.server, 1, 80), expected)

    def test_retired_probe(self):
        with self.assertRaises(AssertionError):
            encoding({"inline_boot_status": "ok"}, 1, 1)

    def test_mutation_and_reserved_ttl(self):
        for index in (0, 1, 3, 4, 5, 7, 8):
            self.assertEqual(live_mutation(self.server, "a", index, b"a"),
                             (b"raw", b"embstr", b"embstr"))
        self.assertEqual(live_mutation(self.server, "missing", 0, None), (b"embstr",) * 3)
        for index in (2, 6):
            self.assertEqual(live_mutation(self.server, "missing", index, None), (None,) * 3)
            self.assertEqual(live_mutation(self.server, "int5", index, b"5"), (b"int",) * 3)


if __name__ == "__main__":
    unittest.main()
