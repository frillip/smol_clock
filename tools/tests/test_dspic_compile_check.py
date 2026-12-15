"""tools/dspic_compile_check.py: what it reads from the projects, and the
one change it makes to XC16's builtins.h. Needs no XC16 install."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import dspic_compile_check as check  # noqa: E402


class ProjectSources(unittest.TestCase):
    def test_application(self):
        files, macros, device = check.project_sources("dspic_src")
        self.assertEqual(device, "dsPIC33EP256GP504")
        self.assertIn("main.c", files)
        self.assertIn("gnss/gnss_aid.c", files)
        self.assertIn("../common/sml.c", files)
        self.assertTrue(all(name.endswith(".c") for name in files))
        self.assertEqual(macros, [])

    def test_spl_macros(self):
        files, macros, _ = check.project_sources("dspic_spl")
        self.assertIn("SML_NO_MESSAGES", macros)
        self.assertTrue(files)


class Headers(unittest.TestCase):
    def test_builtins_static_assert_removed(self):
        with tempfile.TemporaryDirectory() as xc16, tempfile.TemporaryDirectory() as out:
            with open(os.path.join(xc16, "builtins.h"), "w") as header:
                header.write("void __builtin_clrwdt( \n        void);\nvoid _Static_assert( \n"
                             "        uint16_t,\n        const char *);\nuint16_t __builtin_ff1l(uint16_t);\n")
            check.prepared_builtins(xc16, out)
            with open(os.path.join(out, "builtins.h")) as prepared:
                text = prepared.read()
            self.assertNotIn("_Static_assert", text)
            self.assertIn("__builtin_clrwdt", text)
            self.assertIn("__builtin_ff1l", text)

    def test_header_folders(self):
        saved = {name: os.environ.pop(name, None) for name in ("XC16_INCLUDE", "DFP_INCLUDE")}
        try:
            with tempfile.TemporaryDirectory() as empty:
                # Not an install: a reason, no folders.
                folders, reason = check.header_folders(empty, empty, "dsPIC33EP256GP504")
                self.assertIsNone(folders)
                self.assertTrue(reason)
                # The header folders given directly, checked for their headers.
                os.environ["XC16_INCLUDE"] = empty
                os.environ["DFP_INCLUDE"] = empty
                folders, reason = check.header_folders(None, None, "dsPIC33EP256GP504")
                self.assertIsNone(folders)
                self.assertIn("xc.h", reason)
                open(os.path.join(empty, "xc.h"), "w").close()
                open(os.path.join(empty, "p33EP256GP504.h"), "w").close()
                folders, reason = check.header_folders(None, None, "dsPIC33EP256GP504")
                self.assertEqual(folders, (empty, empty))
        finally:
            for name, value in saved.items():
                os.environ.pop(name, None)
                if value is not None:
                    os.environ[name] = value


if __name__ == "__main__":
    unittest.main()
