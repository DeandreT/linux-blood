# SPDX-License-Identifier: GPL-2.0-only
"""Generator controls; separate from the in-kernel runner controls."""

import json
from pathlib import Path
import re
import tempfile
import unittest

import check_kunit_compile as checks
import kunit_gen as gen

SAMPLES = Path(__file__).resolve().parents[2] / "samples/blood"


class DeclarationTests(unittest.TestCase):
    def test_examples(self):
        for name in ("bkt_bias", "bkt_flags"):
            src = SAMPLES / name
            source = (src / "cases.blood").read_bytes()
            data = (src / "suite.json").read_bytes()
            files = gen.render(name, data, source)
            self.assertEqual(files["suite-src/cases.blood"], source)
            native = files["suite.c"].decode()
            blood = files["suite-src/entry.blood"].decode()
            cases = json.loads(data)["cases"]
            self.assertEqual(native.count(".run_case = "), len(cases))
            self.assertIn("kunit_test_suite(suite)", native)
            self.assertIn("bk.request(0xf0u8, 16u8, 1u8", blood)
            for i, spec in enumerate(cases, 1):
                case = spec["case"]
                self.assertIn(f'.name = "{case}"', native)
                self.assertIn(f".channel = {i}, .input = {spec['input']},", native)
                self.assertIn(f"== {i}u8 {{ return {case}(bk.saved(event))", blood)
            self.assertEqual(gen.render(name, data, source + b'// "bad";\n')["suite.c"],
                             files["suite.c"])

    def test_private_table_bounds(self):
        for count in (1, 8):
            cases = [{"case": f"test_item{i}", "input": i} for i in range(count)]
            data = json.dumps(dict(version=1, suite="bkt_bias", cases=cases))
            source = "namespace bkt_bias\n" + "".join(
                f'pub fn {c["case"]}(input: u16) -> u64 {{ assert_eq(input.to_i32(), {c["input"]}i32) }}\n'
                for c in cases)
            files = gen.render("bkt_bias", data, source.encode())
            native = files["suite.c"].decode()
            self.assertIn("static const struct bkt_case bkt_bias_cases[]", native)
            self.assertEqual(native.count(".location = "), count)
            self.assertEqual(re.findall(r"&bkt_bias_cases\[(\d+)\]", native),
                             [str(i) for i in range(count)])
            self.assertIn(f"bk.channel(event) > {count}u8", files["suite-src/entry.blood"].decode())
        controls = (SAMPLES / "bkt_controls/controls.c").read_text()
        self.assertNotRegex(controls, r"\bbkt_\w+_cases\b")
        self.assertIn("bkt_fixture_v1", controls)

    def test_type_diagnostics(self):
        for _, _, expected in checks.ERRORS:
            message = (f"[check] rejected type_mismatch: expected `{expected}`, found `bool`"
                       " at driver/cases.blood:3:42")
            checks.require_diagnostic(message, expected)
            for wrong in (message.replace("type_mismatch", "unused_argument"),
                          message.replace("cases.blood", "entry.blood"),
                          message.replace(":3:", ":4:"),
                          message.replace(expected, "u64" if expected == "i32" else "i32"),
                          message.replace("bool", "u16"), "",
                          message + "\n[check] rejected unknown_name"):
                with self.assertRaisesRegex(RuntimeError, f"type_mismatch .*{expected} vs bool"):
                    checks.require_diagnostic(wrong, expected)

    def test_closed_schema(self):
        text = checks.FIXTURE.decode()
        source = (b"namespace bkt_types\npub fn test_value(input: u16) -> u64 "
                  b"{ assert_eq(input.to_i32(), 5i32) }\n")
        doc = json.loads(text)
        item = doc["cases"][0]
        gen.render("bkt_types", text, source)

        def denied(reason, data=text, body=source):
            with self.subTest(reason=reason, data=data), self.assertRaisesRegex(
                    ValueError, "^" + re.escape(reason) + "$"):
                gen.render("bkt_types", data, body)

        for changes in (dict(version=True), dict(suite="bkt_other"), dict(include="x")):
            denied("invalid suite descriptor", json.dumps(dict(doc, **changes)))
        for cases in ([], None, [item] * 9):
            denied("need 1..8 cases", json.dumps(dict(doc, cases=cases)))
        for cases in ([item, item], [dict(item, case='x";')], [dict(item, case=2)]):
            denied("invalid or repeated case", json.dumps(dict(doc, cases=cases)))
        for bad in ({"case": item["case"]}, dict(item, line=9)):
            denied("bad case fields", json.dumps(dict(doc, cases=[bad])))
        for value in (-1, 65536, True, 1.0, "1", None):
            denied("need u16 input", json.dumps(dict(doc, cases=[dict(item, input=value)])))
        denied("duplicate field", text.replace('"input":5', '"input":5,"input":8'))
        denied("wrong namespace", body=source.replace(b"bkt_types", b"other"))
        denied("need one public test_missing(input: u16) -> u64",
               text.replace("test_value", "test_missing"))
        for body in (source.replace(b"input: u16", b"input: i32"), source + source):
            denied("need one public test_value(input: u16) -> u64", body=body)

    def test_verify_outputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = ("bkt_flags", SAMPLES / "bkt_flags", Path(tmp))
            gen.generate(*args, False)
            gen.generate(*args, True)
            native = Path(tmp) / "suite.c"
            native.write_text("stale")
            with self.assertRaisesRegex(ValueError, r"^missing or stale suite\.c$"):
                gen.generate(*args, True)
            gen.generate(*args, False)
            (Path(tmp) / "suite-src/extra.blood").touch()
            with self.assertRaisesRegex(ValueError, "^missing package or unexpected generated source$"):
                gen.generate(*args, False)


if __name__ == "__main__":
    unittest.main()
