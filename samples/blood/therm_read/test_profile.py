# SPDX-License-Identifier: GPL-2.0-only
"""Host controls for the declaration only; never invoke the compiler."""
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from select_profile import HERE, approved, check_output, header, profile


class ThermProfile(unittest.TestCase):
    def test_choices(self):
        for key, leaf, command in (("signed_10mc", "spi_gpio", 1),
                                   ("status_125mc", "spi_status", 2)):
            data = ('{"version":1,"profile":"%s"}' % key).encode()
            name, cmd, manifest, policy = profile(data)
            self.assertEqual((name, cmd), (leaf, command))
            approved(HERE.parent / name, manifest, policy)

    def test_closed(self):
        for data in (b'{', b'[]', b'{}', b' ' * 1025,
                     b'{"version":true,"profile":"signed_10mc"}',
                     b'{"version":2,"profile":"signed_10mc"}',
                     b'{"version":1,"profile":"other"}',
                     b'{"version":1,"profile":"signed_10mc","command":2}',
                     b'{"version":1,"profile":"signed_10mc","profile":"status_125mc"}'):
            with self.subTest(data=data), self.assertRaises(ValueError):
                profile(data)

    def test_generated_bytes(self):
        with TemporaryDirectory() as tmp:
            dest = Path(tmp)
            expected = header("bk_spi_gpio_step_v1", 1)
            check_output(dest, expected, True)
            check_output(dest, expected, False)
            target = dest / "selected.h"
            target.write_bytes(header("bk_spi_status_step_v1", 2))
            with self.assertRaises(ValueError):
                check_output(dest, expected, False)
            target.unlink()
            with self.assertRaises(ValueError):
                check_output(dest, expected, False)
            (dest / "extra.h").touch()
            with self.assertRaises(ValueError):
                check_output(dest, expected, True)


if __name__ == "__main__":
    unittest.main()
