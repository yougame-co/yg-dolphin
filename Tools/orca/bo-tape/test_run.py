import unittest

from run import complete


class Report(unittest.TestCase):
    def test_rejects_missing_hidden_or_incomplete_passes(self):
        summary = ("BO tape frames 361 depth 3 rollbacks 2 reruns 6 hidden 4 "
                   "ms/rollback 13.000 ms/rerun 4.333\nDiag passes, first runs: 1200;\n")
        drawn = "Diag passes, re-runs shown to no one, drawn: 2;\n"
        hidden = "Diag passes, re-runs hidden (RerunHide): 4;\n"
        report = summary + drawn + hidden
        self.assertTrue(complete(report, 361, 3, True))
        self.assertFalse(complete(report, 361, 3, False))
        self.assertFalse(complete(report, 361, 2, True))
        self.assertFalse(complete(summary + drawn, 361, 3, True))
        self.assertFalse(complete(report, 362, 3, True))

    def test_one_deep_has_no_hidden_pass(self):
        report = ("BO tape frames 360 depth 1 rollbacks 1 reruns 1 hidden 0 "
                  "ms/rollback 3.000 ms/rerun 3.000\nDiag passes, first runs: 1200;\n"
                  "Diag passes, re-runs shown to no one, drawn: 1;")
        for hide in (False, True):
            self.assertTrue(complete(report, 360, 1, hide))
