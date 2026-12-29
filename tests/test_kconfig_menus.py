"""Check repository chooser entries and service option placement without hardware.

Run with the workspace Python: python -m unittest discover -s kfsw-services/tests
"""

from pathlib import Path
import sys
import unittest

WORKSPACE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(WORKSPACE / "zephyr/scripts/kconfig"))
import kconfiglib  # noqa: E402


class KconfigMenus(unittest.TestCase):
    def test_service_options_have_submenus(self):
        for repository in ("kfsw-services", "kfsw-comms"):
            with self.subTest(repository=repository):
                config = kconfiglib.Kconfig(str(WORKSPACE / repository / "Kconfig"),
                                           warn=False)
                root = config.top_node.list
                self.assertEqual(root.item, kconfiglib.MENU)
                with self.subTest(location="repository"):
                    self.assertIsNone(root.next, "Options escaped the repository menu")
                for symbol in config.unique_defined_syms:
                    for node in symbol.nodes:
                        if node.item.name == "SYSTEM_WORKQUEUE_PRIORITY":
                            continue  # Zephyr default override, not a service option.
                        with self.subTest(symbol=symbol.name):
                            parent = node.parent
                            while parent not in (root, config.top_node):
                                if parent.item == kconfiglib.MENU or parent.is_menuconfig:
                                    break
                                parent = parent.parent
                            self.assertTrue(node.is_menuconfig or parent not in
                                            (root, config.top_node),
                                            "Option is flat in the repository chooser")

    def test_firmware_options_are_contiguous(self):
        config = kconfiglib.Kconfig(str(WORKSPACE / "kfsw-services/Kconfig"), warn=False)
        firmware = config.syms["KFSW_FWU"].nodes[0]
        for symbol in config.unique_defined_syms:
            if symbol.name.startswith("KFSW_FWU_") or symbol.name == "KFSW_FTP_FIRMWARE_PATH":
                with self.subTest(symbol=symbol.name):
                    parent = symbol.nodes[0].parent
                    while parent not in (firmware, config.top_node):
                        parent = parent.parent
                    self.assertIs(parent, firmware)

    def test_evidence_options_stay_with_their_services(self):
        config = kconfiglib.Kconfig(str(WORKSPACE / "kfsw-services/Kconfig"), warn=False)
        for owner in ("KFSW_EVENT", "KFSW_JOURNAL", "KFSW_LOG_HISTORY"):
            with self.subTest(service=owner):
                parent = config.syms[owner + "_EVIDENCE_DEPTH"].nodes[0].parent
                service = config.syms[owner].nodes[0]
                if owner == "KFSW_JOURNAL":
                    service = service.parent
                    self.assertEqual(service.prompt[0], "Event journal")
                while parent not in (service, config.top_node):
                    parent = parent.parent
                self.assertIs(parent, service)


if __name__ == "__main__":
    unittest.main()
