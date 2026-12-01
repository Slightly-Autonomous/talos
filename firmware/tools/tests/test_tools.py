import contextlib
import io
import pathlib
import sys
import tempfile
import unittest

TOOLS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import app_version  # noqa: E402
import check_flash as cf  # noqa: E402


class Layout(unittest.TestCase):
    def setUp(self):
        self.csv = (TOOLS.parent / "esp_idf" / "partitions.csv").read_text()

    def test_the_real_layout_is_the_frozen_one(self):
        self.assertEqual(cf.layout_problems(cf.read_layout(self.csv)), [])

    def test_any_change_is_refused(self):
        for old, new in (("0x1b0000, 0x180000", "0x1b0000, 0x170000"),
                         ("ota_2,      app,  ota_2", "recovery,   app,  factory"),
                         (",   encrypted", ""), ("talos_id,", "identity,")):
            with self.subTest(new=new):
                self.assertEqual(self.csv.count(old), 1)
                self.assertTrue(cf.layout_problems(cf.read_layout(self.csv.replace(old, new))))
        rows = cf.read_layout(self.csv)
        self.assertTrue(cf.layout_problems(rows[:-1]))
        self.assertTrue(cf.layout_problems([rows[1], rows[0], *rows[2:]]))

    def test_the_settings_must_match(self):
        good = ('CONFIG_PARTITION_TABLE_OFFSET=0xf000\nCONFIG_ESPTOOLPY_FLASHSIZE="4MB"\n'
                "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y\n")
        self.assertEqual(cf.sdkconfig_problems(good), [])
        self.assertEqual(len(cf.sdkconfig_problems(good.replace("0xf000", "0x8000"))), 1)
        self.assertEqual(len(cf.sdkconfig_problems("# CONFIG_X is not set")), 3)

    def test_only_the_bench_table_and_build_may_emulate_efuses(self):
        test_csv = (TOOLS.parent / "esp_idf" / "partitions_efuse_test.csv").read_text()
        rows = cf.read_layout(test_csv)
        self.assertEqual(cf.layout_problems(rows, cf.EFUSE_TEST_LAYOUT), [])
        self.assertTrue(cf.layout_problems(rows))  # never as the real one
        changed = cf.read_layout(test_csv.replace("0x330000, 0xD0000", "0x330000, 0xC0000"))
        self.assertTrue(cf.layout_problems(changed, cf.EFUSE_TEST_LAYOUT))
        base = ('CONFIG_PARTITION_TABLE_OFFSET=0xF000\nCONFIG_ESPTOOLPY_FLASHSIZE="4MB"\n'
                "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y\n")
        for option in cf.EMULATION:
            self.assertEqual(len(cf.sdkconfig_problems(base + option)), 1)
        self.assertEqual(cf.sdkconfig_problems(base + "\n".join(cf.EMULATION), True), [])
        self.assertEqual(len(cf.sdkconfig_problems(base, True)), 2)

    def test_every_slot_keeps_room_after_the_signature(self):
        for kind, slot in cf.SLOT.items():
            limit = int(slot * (1 - cf.MIN_FREE)) - cf.SIGNATURE
            self.assertEqual(cf.size_problem(kind, limit), "")
            self.assertTrue(cf.size_problem(kind, limit + 2))


class Version(unittest.TestCase):
    def test_the_version_comes_from_the_app_description(self):
        image = bytearray(96)
        image[0] = 0xE9
        image[32:36] = (0xABCD5432).to_bytes(4, "little")
        image[48:51] = b"17\0"
        self.assertEqual(app_version.app_version(bytes(image)), "17")
        for bad in (b"", b"\xff" * 96, bytes([0xE9]) + bytes(95)):
            with self.assertRaises(ValueError):
                app_version.app_version(bad)

    def test_the_recovery_image_must_have_the_apps_secure_version(self):
        with tempfile.TemporaryDirectory() as tmp:
            paths = []
            for i, secure in enumerate((1, 1, 2)):
                image = bytearray(96)
                image[0] = 0xE9
                image[32:36] = (0xABCD5432).to_bytes(4, "little")
                image[36:40] = secure.to_bytes(4, "little")
                path = pathlib.Path(tmp) / f"{i}.bin"
                path.write_bytes(image)
                paths.append(str(path))
            for recovery, code in ((1, 0), (2, 1)):
                with contextlib.redirect_stdout(io.StringIO()), \
                        contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(app_version.main(
                        ["--same-secure-version", paths[0], paths[recovery]]), code)


if __name__ == "__main__":
    unittest.main()
