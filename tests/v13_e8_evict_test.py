"""Serverless controls for the LFU premise. No socket is opened."""
import unittest
from v13_e8_evict import keys, select


class Cohort(unittest.TestCase):
    def setUp(self):
        self.data = {}
        self.seen = set()
        self.limits = {key: len(key) for key in keys()}

    def command(self, op, *args):
        if op == "SET":
            key, data = args
            self.assertNotIn(key, self.data)
            self.data[key] = len(data)
            return b"+OK"
        if op == "DEL":
            del self.data[args[0]]
            return b":1"
        self.assertEqual((op, args[0]), ("OBJECT", "ENCODING"))
        key = args[1]
        self.seen.add(key)
        return b"embstr" if self.data[key] <= self.limits[key] else b"raw"

    def test_every_header_and_both_transitions(self):
        all_lengths = {len(f"{prefix}:{i}") for prefix, n in
                       (("lfucalibration",3000),("lfuhot",20),("lfucold",18000))
                       for i in range(n)}
        for enc, correct in ((b"raw",max(all_lengths)+1),(b"embstr",min(all_lengths))):
            self.seen.clear()
            self.assertEqual(select(self.command,max(all_lengths),enc), correct)
            self.assertEqual(all_lengths, set(map(len,self.seen)))
            self.assertFalse(self.data)

    def test_one_unpriced_header_fails(self):
        self.limits["lfucold:10000"] = 0
        with self.assertRaisesRegex(AssertionError, "no shared"):
            select(self.command,max(self.limits.values()),b"embstr")
        self.assertFalse(self.data)

    def test_missing_receipt_or_no_raw_fails(self):
        with self.assertRaisesRegex(AssertionError, "missing C"):
            select(self.command,None,b"raw")
        with self.assertRaisesRegex(AssertionError, "no shared"):
            select(self.command,0,b"raw")
        self.assertFalse(self.data)


if __name__ == "__main__":
    unittest.main()
