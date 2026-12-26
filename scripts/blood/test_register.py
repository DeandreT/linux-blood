# SPDX-License-Identifier: GPL-2.0-only
"""Descriptor and generated interface tests. No compiler required."""

import json
import unittest
from unittest.mock import patch
from pathlib import Path

import register


I2C = dict(version=1, bus="i2c", name="bk_therm", read="smbus_byte", register=0)
PLATFORM = dict(version=1, bus="platform", name="bk_tick", delay_ms=20)


def parse(spec):
    return register.descriptor(json.dumps(spec).encode(), spec.get("name", "bk_missing"))


class RegistrationTest(unittest.TestCase):
    def test_transport(self):
        for kind, op, fn, decoder in (
            ("smbus_byte", "SMBUS_READ_BYTE", "smbus_read_byte", "smbus_byte_result"),
            ("smbus_word", "SMBUS_READ_WORD", "smbus_read_word", "smbus_word_result"),
        ):
            for reg in (0, 255):
                spec = parse(dict(I2C, read=kind, register=reg))
                native = register.native(spec)
                policy = register.binding(spec)
                self.assertIn(f"#define BK_DRIVER_READ_OP BK_OP_{op}\n", native)
                self.assertIn(f"#define BK_DRIVER_REGISTER {reg}\n", native)
                self.assertIn(f"bk.{fn}({reg}u8, 2u8)", policy)
                self.assertIn(f"bk.{decoder}(reply)", policy)
                self.assertIn("bk.publish_temp(2u8)", policy)
                self.assertNotIn("queue_delayed_work", policy)

    def test_platform(self):
        for delay in (0, 60000):
            spec = parse(dict(PLATFORM, delay_ms=delay))
            self.assertIn(f"#define BK_DRIVER_DELAY_MS {delay}\n", register.native(spec))
            policy = register.binding(spec)
            self.assertIn(f"bk.queue_delayed_work({delay}u16, 2u8)", policy)
            self.assertNotIn("driver_read", policy)
            self.assertNotIn("driver_sample", policy)

    def test_identity_and_order(self):
        for spec in (I2C, PLATFORM):
            a, b = parse(spec), parse(dict(reversed(list(spec.items()))))
            self.assertEqual(register.native(a), register.native(b))
            self.assertEqual(register.binding(a), register.binding(b))
            name = spec["name"]
            entry = name + "_step_v1"
            self.assertIn(f'#define BK_DRIVER_NAME "{name}"\n', register.native(a))
            self.assertIn(f"#define BK_DRIVER_POLICY {entry}\n", register.native(a))
            self.assertIn(f'@c_fn("{entry}",', register.binding(a))
            self.assertIn(f'symbols: ["{entry}"]', register.manifest(name))
            self.assertIn("decide(event, reply)", register.binding(a))
            self.assertIn("bk.propagate(reply)", register.binding(a))
            self.assertNotIn("extern service", register.binding(a))

    def test_reject_names(self):
        for name in ("", "bk_", "bk_1", "bk_ABC", "bk_" + "a" * 16,
                     'bk_a"\n#include "bad"', "bk_a/b", "bk_é", "bk_a\x00", "bk_a\n"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                parse(dict(I2C, name=name))
        with self.assertRaises(ValueError):
            register.descriptor(json.dumps(I2C).encode(), "bk_other")

    def test_reject_fields(self):
        for spec in (I2C, PLATFORM):
            for key in spec:
                with self.assertRaises(ValueError):
                    parse({k: v for k, v in spec.items() if k != key})
            for patch_fields in ({"include": "entry.h"}, {"version": True},
                                 {"version": 1.0}, {"version": 2}, {"bus": []},
                                 {"bus": "usb"}, {"ops": ["call"]}):
                with self.assertRaises(ValueError):
                    parse(dict(spec, **patch_fields))
        for kind in ("word", "smbus_byte()", "be16", "be16\n", None, {}):
            with self.assertRaises(ValueError):
                parse(dict(I2C, read=kind))
        for spec, key, overflow in ((I2C, "register", 256), (PLATFORM, "delay_ms", 60001)):
            for bad in (-1, overflow, 1.0, "1", False, None, [], "1 + 2"):
                with self.assertRaises(ValueError):
                    parse(dict(spec, **{key: bad}))

    def test_reject_input(self):
        for data in (b"null", b"[]", b"\xff", b"{}", b" " * 1025,
                     b'{"name":"a","name":"b"}', b'{"version":1,"\\u0076ersion":1}',
                     json.dumps(I2C).encode() + b" #include"):
            with self.assertRaises(ValueError):
                register.descriptor(data, "bk_therm")

    def test_namespace_before_output(self):
        for text in (b"namespace bk_therm2\n", b"namespace bk_other\n", b"\xff"):
            with patch.object(register, "read_source", side_effect=[json.dumps(I2C).encode(), text]), \
                    patch.object(Path, "mkdir") as mkdir, self.assertRaises(ValueError):
                register.generate(Path("driver.json"), Path("policy.blood"), "bk_therm", Path("."))
            mkdir.assert_not_called()

    def test_registered_drivers(self):
        root = Path(__file__).resolve().parents[2] / "samples/blood"
        for suffix, name, operation in (
            ("i2c", "bk_therm", b"bk.smbus_read_byte(0u8, 2u8)"),
            ("word", "bk_word", b"bk.smbus_read_word(2u8, 2u8)"),
            ("now", "bk_now", b"bk.queue_delayed_work(0u16, 2u8)"),
            ("platform", "bk_tick", b"bk.queue_delayed_work(20u16, 2u8)"),
        ):
            path = root / ("registered_" + suffix)
            policy = path / "policy.blood"
            expected = register.render(path / "driver.json", policy, name)
            self.assertIn(operation, expected["binding-src/driver.blood"])
            self.assertEqual(expected["binding-src/policy.blood"], policy.read_bytes())
            self.assertEqual(register.reconcile(expected, expected.copy(), True), {})

    def test_generated_drift(self):
        expected = {"binding.c": b"native", "binding-src/package.blood": b"package",
                    "binding-src/driver.blood": b"driver", "binding-src/policy.blood": b"policy"}
        self.assertEqual(register.reconcile(expected, expected.copy(), False), {})
        for key in expected:
            with self.subTest(key=key):
                changed = dict(expected)
                changed[key] = expected[key].upper()  # Same name and length.
                with self.assertRaisesRegex(ValueError, "modified"):
                    register.reconcile(expected, changed, True)
                self.assertEqual(register.reconcile(expected, changed, False),
                                 {key: expected[key]})
                del changed[key]
                with self.assertRaisesRegex(ValueError, "missing"):
                    register.reconcile(expected, changed, True)
        for verify in (False, True):
            with self.assertRaisesRegex(ValueError, "unexpected"):
                register.reconcile(expected, {**expected, "binding-src/other.blood": b""}, verify)


if __name__ == "__main__":
    unittest.main()
