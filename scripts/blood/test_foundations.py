# SPDX-License-Identifier: GPL-2.0-only
"""Source controls for the integrated generator and Kbuild fragment."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import foundations as bf


ROOT = Path(__file__).resolve().parents[2]
SAMPLE = ROOT / "samples/blood/foundations"
NAME = "blood_numbers"
BAD_NAMES = ("binding", "policy", "obj", "numbers", "blood_", "blood_A",
             "blood_a.b", "blood_a/b", "blood_a b", "blood_a-b",
             "blood_" + "a" * 26, "blood_$(error expanded)")


class Foundations(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.src = self.root / "src"
        self.out = self.root / "out"
        self.src.mkdir()
        self.out.mkdir()
        self.decl = (SAMPLE / "module.blood").read_text()
        self.policy = (SAMPLE / "policy.blood").read_text()
        self.source()

    def source(self, name=NAME, seed=1, capacity=3, radix=10):
        text = self.decl.replace(NAME, name).replace("1u16", f"{seed}u16")
        text = text.replace("3u8", f"{capacity}u8").replace("10u8", f"{radix}u8")
        (self.src / "module.blood").write_text(text)
        (self.src / "policy.blood").write_text(self.policy.replace(NAME, name))

    def test_names(self):
        for name in BAD_NAMES:
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "module name"):
                bf.render(name, self.src)
        for name in ("blood_x", "blood_0", "blood_" + "a" * 25):
            self.source(name)
            self.assertIn("binding.c", bf.render(name, self.src))

    def inspect_make(self, name, mode):
        # Only expand the object lists. No kernel rule or generator is invoked.
        rules = f"""srctree := {ROOT}
src := src
obj := out
blood-link := {mode}
blood-module = {name}
include $(srctree)/scripts/Makefile.blood-foundations
inspect:
\t@echo '$(obj-y)|$(obj-m)|$($(bf-name)-y)'
"""
        return subprocess.run(["make", "-rR", "-s", "-f", "-", "inspect"],
                              input=rules, text=True, capture_output=True,
                              cwd=self.root, env={"PATH": os.environ["PATH"], "LC_ALL": "C"})

    def test_composition(self):
        for mode in ("y", "m"):
            for name in BAD_NAMES:
                with self.subTest(mode=mode, name=name):
                    proc = self.inspect_make(name, mode)
                    self.assertNotEqual(proc.returncode, 0)
                    self.assertIn("blood-module", proc.stderr)
                    self.assertNotIn("*** expanded", proc.stderr)
            for name in (NAME, "blood_" + "z" * 25):
                with self.subTest(mode=mode, name=name):
                    proc = self.inspect_make(name, mode)
                    self.assertEqual(proc.returncode, 0, proc.stderr)
                    obj = f"{name}.o|" if mode == "y" else f"|{name}.o"
                    self.assertEqual(proc.stdout.strip(), obj + "|binding.o policy.o")
        disabled = self.inspect_make(NAME, "n")
        self.assertEqual(disabled.returncode, 0, disabled.stderr)
        self.assertEqual(disabled.stdout.strip(), "||")

    def test_grammar(self):
        for original, replacement in (
            ("seed: 1u16, capacity: 3u8", "capacity: 3u8, seed: 1u16"),
            ("radix: 10u8", "radix: 10u8, extra: 1u8"),
            ("1u16", "01u16"), ("1u16", "1u32"), ("1u16", "0u16 + 1u16"),
            ("3u8", "0u8"), ("3u8", "33u8"), ("1u16", "65536u16"),
            ("10u8", "8u8"), (NAME, "blood_other"),
        ):
            with self.subTest(change=replacement), self.assertRaises(ValueError):
                (self.src / "module.blood").write_text(self.decl.replace(original, replacement))
                bf.render(NAME, self.src)
        self.source()
        (self.src / "policy.blood").write_text(self.policy.replace(NAME, "blood_other"))
        with self.assertRaises(ValueError):
            bf.render(NAME, self.src)

    def test_declaration_and_grant(self):
        for seed, capacity, radix, packed in (
            (1, 3, 10, "030001"), (0, 1, 10, "010000"),
            (65535, 32, 10, "20ffff"), (65535, 32, 16, "60ffff"),
        ):
            with self.subTest(packed=packed):
                self.source(NAME, seed, capacity, radix)
                files = bf.render(NAME, self.src)
                self.assertEqual(set(files), {"binding.c", "binding-src/entry.blood",
                                 "binding-src/package.blood", "binding-src/module.blood",
                                 "binding-src/policy.blood"})
                native = files["binding.c"].decode().splitlines()
                for key, value in (("SEED", seed), ("CAPACITY", capacity), ("RADIX", radix),
                                   ("DECLARATION", f"0x{packed}U"),
                                   ("POLICY", "blood_numbers_step_v1")):
                    self.assertIn(f"#define BK_F_{key} {value}", native)
                for member in ("module.blood", "policy.blood"):
                    self.assertEqual(files["binding-src/" + member], (self.src / member).read_bytes())
                entry = files["binding-src/entry.blood"]
                self.assertIn(b'@c_fn("blood_numbers_step_v1", signal_safe: true)', entry)
                self.assertIn(b"bk.module_begin(definition())", entry)
                pkg = files["binding-src/package.blood"]
                self.assertEqual(pkg.count(b"symbols:"), 1)
                self.assertIn(b'name: "blood_numbers"', pkg)
                self.assertIn(b'symbols: ["blood_numbers_step_v1"]', pkg)
                self.assertIn(b'deps: [Dep { name: "bk", caps: [] }]', pkg)

    def generate(self, verify=False):
        bf.generate(NAME, self.src, self.out, verify)

    def test_cache_and_rollover(self):
        self.generate()
        self.generate(True)
        for key in bf.render(NAME, self.src):
            path = self.out / key
            path.write_bytes(b"drift")
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.generate(True)
            self.assertEqual(path.read_bytes(), b"drift")
            self.generate()
            self.generate(True)
        self.source(NAME, 65535, 32, 16)
        with self.assertRaises(ValueError):
            self.generate(True)
        self.generate()
        self.generate(True)
        self.assertIn(b"0x60ffffU", (self.out / "binding.c").read_bytes())
        extra = self.out / "binding-src/extra.blood"
        extra.write_bytes(b"unexpected")
        for verify in (True, False):
            with self.assertRaises(ValueError):
                self.generate(verify)
        self.assertEqual(extra.read_bytes(), b"unexpected")

    def test_output_ownership(self):
        self.generate()
        for key in ("binding.c", "binding-src/package.blood", "binding.stamp"):
            path = self.out / key
            saved = self.root / "separate"
            path.touch()
            path.rename(saved)
            original = saved.read_bytes()
            for link in (os.symlink, os.link):
                link(saved, path)
                for verify in (True, False):
                    with self.subTest(key=key, link=link, verify=verify), self.assertRaises(ValueError):
                        self.generate(verify)
                self.assertEqual(saved.read_bytes(), original)
                path.unlink()
            saved.rename(path)
        dest = self.out / "binding-src"
        dest.rename(self.root / "elsewhere")
        dest.symlink_to(self.root / "elsewhere")
        for verify in (True, False):
            with self.assertRaises(ValueError):
                self.generate(verify)


if __name__ == "__main__":
    unittest.main()
