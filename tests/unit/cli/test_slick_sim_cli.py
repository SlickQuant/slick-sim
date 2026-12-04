"""Parsing of the command line in tools/slick_sim_cli.py."""
import importlib.util
import pathlib
import unittest

SPEC = importlib.util.spec_from_file_location(
    "slick_sim_cli", pathlib.Path(__file__).resolve().parents[3] / "tools" / "slick_sim_cli.py")
cli = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(cli)


class ParseReplay(unittest.TestCase):
    def one(self, *words):
        requests = cli.parse(list(words))
        self.assertEqual(len(requests), 1)
        return requests[0]

    def test_bare_replay_has_no_speed(self):
        self.assertEqual(self.one("replay"), ("pcap", cli.REPLAY, 0, ""))

    def test_bare_replay_with_speed_goes_to_pcap(self):
        self.assertEqual(self.one("replay", "10"), ("pcap", cli.REPLAY, 0, "10"))

    def test_explicit_targets_take_a_speed(self):
        self.assertEqual(self.one("pcap", "replay", "10"), ("pcap", cli.REPLAY, 0, "10"))
        self.assertEqual(self.one("pcap/cme/f", "replay", "0"), ("pcap/cme/f", cli.REPLAY, 0, "0"))

    def test_speed_is_passed_as_text_for_the_sim_to_judge(self):
        self.assertEqual(self.one("replay", "abc")[3], "abc")

    def test_more_than_one_speed_is_refused(self):
        with self.assertRaises(ValueError):
            cli.parse(["replay", "1", "2"])

    def test_status_and_watch_take_no_argument(self):
        for name in ("status", "watch"):
            with self.assertRaises(ValueError):
                cli.parse([name, "5"])
        self.assertEqual(self.one("status")[0], "pcap")

    def test_help_mentions_the_speed(self):
        self.assertIn("replay 10", cli.USAGE)


if __name__ == "__main__":
    unittest.main()
