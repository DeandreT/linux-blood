# SPDX-License-Identifier: GPL-2.0-only
"""USB profile and generated API checks; no compiler or USB access."""

import json
from pathlib import Path
import unittest

import register


CONTROL = dict(version=1, bus="usb", name="bk_control", read="control_le16",
               endpoint=0, request=1, length=2, timeout_ms=500)
BULK = dict(version=1, bus="usb", name="bk_bulk", read="bulk_le16",
            endpoint=129, length=2, timeout_ms=500)


class UsbRegistrationTest(unittest.TestCase):
    def test_fixed_fields(self):
        for profile in (CONTROL, BULK):
            name = profile["name"]
            for field in profile:
                broken = profile.copy()
                del broken[field]
                with self.subTest(name=name, missing=field), self.assertRaises(ValueError):
                    register.descriptor(json.dumps(broken).encode(), name)
            for field in ("endpoint", "length", "timeout_ms", "request"):
                for value in (-1, 0, 1, 2, 127, 128, 129, 255, 500, 501,
                              False, True, 1.0, "2", None, []):
                    if type(value) is int and value == profile.get(field):
                        continue
                    spec = {**profile, field: value}
                    with self.subTest(spec=spec), self.assertRaises(ValueError):
                        register.descriptor(json.dumps(spec).encode(), name)

    def test_no_authority_extensions(self):
        for profile in (CONTROL, BULK):
            for extra in ({"vendor": 0}, {"product": 0}, {"override": True},
                          {"read": "bulk_out"}, {"read": "control_le16\n"},
                          {"read": []}, {"direction": "out"}, {"register": 0},
                          {"bus": "i2c"}, {"delay_ms": 0}, {"interface": 1}):
                with self.subTest(extra=extra), self.assertRaises(ValueError):
                    register.descriptor(json.dumps({**profile, **extra}).encode(),
                                        profile["name"])
        duplicate = json.dumps(CONTROL)[:-1] + ', "request": 1}'
        with self.assertRaises(ValueError):
            register.descriptor(duplicate.encode(), "bk_control")

    def test_typed_drivers(self):
        root = Path(__file__).resolve().parents[2] / "samples/blood"
        for spec, kind, other, opcode in ((CONTROL, "control", "bulk", 80),
                                          (BULK, "bulk", "control", 81)):
            name = spec["name"]
            leaf = root / ("registered_" + kind)
            desc, policy = leaf / "driver.json", leaf / "policy.blood"
            self.assertEqual(register.descriptor(desc.read_bytes(), name), spec)
            generated = register.render(desc, policy, name)
            self.assertEqual(generated["binding-src/policy.blood"], policy.read_bytes())
            native = generated["binding.c"].decode()
            driver = generated["binding-src/driver.blood"].decode()
            self.assertIn(f"#define BK_DRIVER_READ_OP BK_OP_USB_{kind.upper()}_READ_LE16\n",
                          native)
            self.assertIn(f"#define BK_DRIVER_ENDPOINT {spec['endpoint']}\n", native)
            self.assertIn("#define BK_DRIVER_LENGTH 2\n", native)
            self.assertIn("#define BK_DRIVER_TIMEOUT_MS 500\n", native)
            self.assertEqual("#define BK_DRIVER_REQUEST 1\n" in native, kind == "control")
            self.assertIn(f"#define BK_DRIVER_USB_INSTANCE {name}_usb_driver\n", native)
            self.assertIn("#include <linux/blood/register_usb.h>", native)
            self.assertIn(f"bk.usb_{kind}_read_le16(1u8)", driver)
            self.assertIn(f"driver_{kind}_sample(reply: u64) -> i32", driver)
            self.assertIn(f"bk.previous_op(reply) != {opcode}u8", driver)
            self.assertIn("bk.previous_role(reply) != 6u8", driver)
            self.assertIn("bk.bus(event) != 3u8", driver)
            self.assertNotIn(other, driver)
            self.assertNotIn("driver_store", driver)
            self.assertIn(f'@c_fn("{name}_step_v1", signal_safe: true)', driver)
            self.assertEqual(generated["binding-src/package.blood"],
                             register.manifest(name).encode())
            reordered = dict(reversed(list(spec.items())))
            self.assertEqual(native, register.native(reordered))
            self.assertEqual(driver, register.binding(reordered))
            self.assertEqual(register.reconcile(generated, generated.copy(), True), {})


if __name__ == "__main__":
    unittest.main()
