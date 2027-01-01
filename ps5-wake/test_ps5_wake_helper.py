#!/usr/bin/env python3
"""ps5_wake_helper.sh with stand-ins for the Hub's tools: the steps on a Hub with hci0, and on one with
hub_sup, where hub_btstack has the UART itself. The stand-ins keep the state (hci0, modules)."""
import pathlib
import re
import subprocess
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
HOST, CTRL = "AA:BB:CC:DD:EE:FF", "11:22:33:44:55:66"
STUBS = {
    "hciconfig": '[ -f @/hci0 ] || exit 1; [ $# = 1 ] || echo "hciconfig $*" >> @/calls',
    "hciattach": 'echo "hciattach $*" >> @/calls; [ -f @/module ] && touch @/hci0',
    "killall": 'echo "killall $*" >> @/calls; [ "$2" != hciattach ] || rm -f @/hci0',
    "modprobe": 'echo "modprobe $*" >> @/calls; if [ "$1" = -r ]; then rm @/module; else touch @/module; fi',
    # which address the keys hold, and how they were loaded; the first @/bad calls fail
    "bccmd": 'for f; do :; done; echo "bccmd $2 $(sed -n "s/^&0x0001 = //p" "$f")" >> @/calls\n'
             'n=$(cat @/bad); [ "$n" = 0 ] || { echo $((n - 1)) > @/bad; exit 1; }',
    "sleep": ":",
    "uname": "echo Linux",
}
OWN = "0x0d 0x0e0f 0x0c 0x0a0b"
SPOOF = "0x44 0x5566 0x33 0x1122"


class HelperTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = pathlib.Path(tmp.name)
        for d in ("tmp", "usr/sbin", "bin"):
            (self.root / d).mkdir(parents=True)
        for name, body in STUBS.items():
            self.script(self.root / "usr/sbin" / name, body)
        self.script(self.root / "bin/ps5_page", 'echo "page $* $(cat @/calls | sed -n "s/^bccmd [a-z]* //p" | tail -n 1)" >> @/calls; [ -f @/hci0 ]')
        text = (HERE / "ps5_wake_helper.sh").read_text()
        text = re.sub(r"(?<![\w.])/(tmp|usr/sbin|data|lib/firmware)/", lambda m: f"{self.root}/{m.group(1)}/", text)
        self.helper = self.root / "bin/ps5_wake_helper.sh"
        self.helper.write_text(text)
        (self.root / "tmp/pskeys.psr").write_text(f"&0x01ea = 0x0001 0xc200\n&0x0001 = {OWN}\n")
        (self.root / "bad").write_text("0")

    def script(self, path, body):
        path.write_text("#!/bin/sh\n" + body.replace("@", str(self.root)) + "\n")
        path.chmod(0o755)

    def wake(self):
        res = subprocess.run(["sh", str(self.helper), HOST, CTRL], capture_output=True, text=True, timeout=30,
                             env={"PATH": f"{self.root}/usr/sbin:/usr/bin:/bin"})
        self.assertFalse((self.root / "tmp/hub_btstack.lock").exists(), "the lock stays")
        return res.returncode, (self.root / "calls").read_text().splitlines()

    def hub_with_hci0(self):
        (self.root / "module").touch()
        (self.root / "hci0").touch()

    def hub_with_sup(self):
        (self.root / "tmp/harmony_sup").touch()

    def test_hub_with_hci0(self):
        """Firmware before hub_sup, or with the kernel's Bluetooth: hci0 is there before and after"""
        self.hub_with_hci0()
        attach = ["killall -9 hciattach", "hciattach ttyS0 bcsp", "hciconfig hci0 up", "hciconfig hci0 sspmode 1"]
        code, calls = self.wake()
        self.assertEqual(code, 0)
        self.assertEqual(calls, ["killall -9 hub_btstack", "hciconfig hci0 up", f"bccmd hci {SPOOF}", *attach,
                                 f"page {HOST} 2 10 {SPOOF}", "hciconfig hci0 up", f"bccmd hci {OWN}", *attach])
        self.assertTrue((self.root / "hci0").exists())

    def test_hub_with_sup(self):
        self.hub_with_sup()
        code, calls = self.wake()
        self.assertEqual(code, 0)
        page = calls.index(f"page {HOST} 2 10 {SPOOF}")
        self.assertLess(calls.index("killall -9 hub_btstack"), calls.index(f"bccmd bcsp {SPOOF}"))
        self.assertLess(calls.index("modprobe hci_uart"), calls.index("hciattach ttyS0 bcsp"))
        self.assertIn(f"bccmd hci {OWN}", calls[page:])
        self.assertEqual(calls[-2:], ["killall -9 hciattach", "modprobe -r hci_uart"])
        self.assertFalse((self.root / "hci0").exists() or (self.root / "module").exists())

    def test_sup_first_load_fails(self):
        self.hub_with_sup()
        (self.root / "bad").write_text("1")
        code, calls = self.wake()
        self.assertEqual(code, 0)
        self.assertEqual(calls.count(f"bccmd bcsp {SPOOF}"), 2)

    def test_silent_chip(self):
        """No page, and the Hub is left as it was"""
        self.hub_with_sup()
        (self.root / "bad").write_text("99")
        code, calls = self.wake()
        self.assertEqual(code, 1)
        self.assertFalse([c for c in calls if c.startswith("page")])
        self.assertEqual(calls[-1], "modprobe -r hci_uart")

    def test_hci0_load_is_not_repeated(self):
        self.hub_with_hci0()
        (self.root / "bad").write_text("99")
        code, calls = self.wake()
        self.assertEqual(code, 1)
        self.assertEqual([c for c in calls if c.startswith("bccmd")], [f"bccmd hci {SPOOF}", f"bccmd hci {OWN}"])


if __name__ == "__main__":
    unittest.main()
