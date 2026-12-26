import unittest

from convert import pairs


def message(direction, start, values):
    return {"type": "B", "direction": direction, "messages": [
        {"type": 1, "start_frame": start, "input_count": len(values), "inputs": values}]}


class Convert(unittest.TestCase):
    def setUp(self):
        self.rows = [message("A>B", 0, ["01" * 64] * 303), message("B>A", 0, ["02" * 64] * 302)]

    def test_interleaves_shared_frames_once(self):
        rows = self.rows + [self.rows[0]]
        self.assertEqual(list(pairs(rows)), [bytes([1]) * 64 + bytes([2]) * 64] * 302)

    def test_gap_conflict_and_short_pad(self):
        for bad in (message("B>A", 303, ["02" * 64]), message("B>A", 0, ["03" * 64]),
                    message("A>B", 303, ["00"])):
            with self.assertRaises(ValueError):
                list(pairs(self.rows + [bad]))


if __name__ == "__main__":
    unittest.main()
