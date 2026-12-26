#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate a fixed bus binding and scalar Blood entry for one descriptor."""

import argparse
import json
import os
from pathlib import Path
import re
import sys
import tempfile


# Each transport fixes the C operation, Blood constructor and reply decoder.
READS = {
    "smbus_byte": ("BK_OP_SMBUS_READ_BYTE", "smbus_read_byte", "smbus_byte_result"),
    "smbus_word": ("BK_OP_SMBUS_READ_WORD", "smbus_read_word", "smbus_word_result"),
}
USB_READS = {
    "control_le16": ("BK_OP_USB_CONTROL_READ_LE16", "usb_control_read_le16",
                     "control", 0, 0x50),
    "bulk_le16": ("BK_OP_USB_BULK_READ_LE16", "usb_bulk_read_le16",
                  "bulk", 0x81, 0x51),
}
BUSES = {"i2c": 2, "usb": 3, "platform": 4}
LICENSE = "// SPDX-License-Identifier: GPL-2.0-only\n"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def unique_object(pairs):
    fields = {}
    for key, value in pairs:
        require(key not in fields, "duplicate descriptor key")
        fields[key] = value
    return fields


def integer(value, maximum):
    require(type(value) is int and 0 <= value <= maximum,
            f"expected an integer in 0..{maximum}")


def descriptor(data, name):
    require(len(data) <= 1024, "oversized descriptor")
    spec = json.loads(data.decode("ascii"), object_pairs_hook=unique_object)
    require(type(spec) is dict, "expected a descriptor object")
    bus = spec.get("bus")
    require(type(bus) is str and bus in BUSES, "unknown bus")
    keys = {"version", "name", "bus"}
    if bus == "usb":
        kind = spec.get("read")
        require(type(kind) is str and kind in USB_READS, "unknown USB read")
        keys.update({"read", "endpoint", "length", "timeout_ms"})
        if kind == "control_le16":
            keys.add("request")
    else:
        keys.update({"read", "register"} if bus == "i2c" else {"delay_ms"})
    require(spec.keys() == keys, "incorrect descriptor fields")
    require(type(spec["version"]) is int and spec["version"] == 1, "expected version 1")
    require(re.fullmatch(r"bk_[a-z][a-z0-9_]{0,14}", name) and spec["name"] == name,
            "invalid or mismatched driver name")
    if bus == "i2c":
        require(type(spec["read"]) is str and spec["read"] in READS, "unknown read")
        integer(spec["register"], 255)
    elif bus == "usb":
        fixed = {"endpoint": USB_READS[kind][3], "length": 2, "timeout_ms": 500}
        if kind == "control_le16":
            fixed["request"] = 1
        for key, value in fixed.items():
            require(type(spec[key]) is int and spec[key] == value, f"invalid USB {key}")
    else:
        integer(spec["delay_ms"], 60000)
    return spec


def native(spec):
    name, bus = spec["name"], spec["bus"]
    symbol = name + "_step_v1"
    if bus == "i2c":
        op = READS[spec["read"]][0]
        settings = (f"#define BK_DRIVER_READ_OP {op}\n"
                    f"#define BK_DRIVER_REGISTER {spec['register']}")
    elif bus == "usb":
        settings = (f"#define BK_DRIVER_READ_OP {USB_READS[spec['read']][0]}\n"
                    f"#define BK_DRIVER_ENDPOINT {spec['endpoint']}\n"
                    f"#define BK_DRIVER_LENGTH {spec['length']}\n"
                    f"#define BK_DRIVER_TIMEOUT_MS {spec['timeout_ms']}\n"
                    f"#define BK_DRIVER_USB_INSTANCE {name}_usb_driver")
        if "request" in spec:
            settings += f"\n#define BK_DRIVER_REQUEST {spec['request']}"
    else:
        settings = f"#define BK_DRIVER_DELAY_MS {spec['delay_ms']}"
    return LICENSE + f"""#include <linux/module.h>
#include <linux/blood/registration.h>

#define BK_DRIVER_NAME "{name}"
#define BK_DRIVER_POLICY {symbol}
extern u64 {symbol}(u64 event, u64 reply);
{settings}
#include <linux/blood/register_{bus}.h>

MODULE_DESCRIPTION("Blood {bus} driver {name}");
MODULE_LICENSE("GPL");
"""


def manifest(name):
    return LICENSE + f"""Package {{
    name: "{name}"
    src: "."
    caps: []
    deps: [Dep {{ name: "bk", caps: [] }}]
    ffi: Ffi {{ symbols: ["{name}_step_v1"] }}
}}
"""


def usb_binding(spec):
    name = spec["name"]
    _, constructor, method, _, opcode = USB_READS[spec["read"]]
    return LICENSE + f"""namespace {name}

pub fn driver_{method}_read() -> u64 {{ bk.{constructor}(1u8) }}

pub fn driver_{method}_sample(reply: u64) -> i32 {{
    if bk.previous_op(reply) != {opcode}u8 || bk.previous_role(reply) != 6u8 ||
        (reply >> 32u64).to_u16() != 0u16 {{ return -71i32 }}
    let value = bk.result(reply)
    if value < -4095i32 || value > 65535i32 {{ return -71i32 }}
    value
}}

@c_fn("{name}_step_v1", signal_safe: true)
pub fn {name}_step_v1(event: u64, reply: u64) -> u64 {{
    if bk.version(event) != 1u8 || bk.bus(event) != 3u8 ||
        bk.channel(event) != 0u8 || bk.saved(event) != 0u16 ||
        bk.flags(event) != 0u8 {{ return 0u64 }}
    if bk.pc(event) == 0u8 {{
        if reply != 0u64 {{ return 0u64 }}
    }} else {{
        if bk.entry(event) != 128u8 || bk.pc(event) != 1u8 {{ return 0u64 }}
        if bk.failed(reply) {{
            if driver_{method}_sample(reply) != bk.result(reply) {{ return 0u64 }}
            return bk.propagate(reply)
        }}
    }}
    decide(event, reply)
}}
"""


def binding(spec):
    name, bus = spec["name"], spec["bus"]
    if bus == "usb":
        return usb_binding(spec)
    if bus == "i2c":
        start = "bk.publish_temp(2u8)"
        _, read, decode = READS[spec["read"]]
        operations = f"""
pub fn driver_read() -> u64 {{ bk.{read}({spec['register']}u8, 2u8) }}
pub fn driver_sample(reply: u64) -> i32 {{ bk.{decode}(reply) }}
"""
    else:
        start = f"bk.queue_delayed_work({spec['delay_ms']}u16, 2u8)"
        operations = ""
    return LICENSE + f"""namespace {name}

pub fn driver_store(value: u16) -> u64 {{
    bk.request(0x90u8, 10u8, 1u8, 0u16, value.to_u32())
}}

pub fn driver_start() -> u64 {{ {start} }}

pub fn driver_load() -> u64 {{
    bk.request(0x91u8, 10u8, 1u8, 0u16, 0u32)
}}

pub fn driver_state(reply: u64) -> i32 {{
    if bk.previous_op(reply) != 0x91u8 || bk.previous_role(reply) != 10u8 ||
        (reply >> 32u64).to_u16() != 0u16 {{ return -71i32 }}
    let value = bk.result(reply)
    if value < -4095i32 || value > 65535i32 {{ return -71i32 }}
    value
}}
{operations}
@c_fn("{name}_step_v1", signal_safe: true)
pub fn {name}_step_v1(event: u64, reply: u64) -> u64 {{
    if bk.version(event) != 1u8 || bk.bus(event) != {BUSES[bus]}u8 ||
        bk.channel(event) != 0u8 || bk.saved(event) != 0u16 ||
        bk.flags(event) != 0u8 {{ return 0u64 }}
    if bk.failed(reply) {{ return bk.propagate(reply) }}
    decide(event, reply)
}}
"""


def read_source(path):
    require(path.is_file() and not path.is_symlink(), "expected regular source file")
    return path.read_bytes()


def replace(path, data):
    out = tempfile.NamedTemporaryFile(dir=path.parent, delete=False)
    try:
        with out:
            out.write(data)
        os.replace(out.name, path)
    finally:
        Path(out.name).unlink(missing_ok=True)


def render(desc, policy, name):
    spec = descriptor(read_source(desc), name)
    source = read_source(policy)
    # No author source text is ever interpolated into C or the manifest.
    require(re.match(rf"(?:\s|//[^\n]*\n)*namespace[ \t]+{name}[ \t]*\r?\n",
                     source.decode("utf-8")), "expected matching policy namespace")
    return {
        "binding-src/package.blood": manifest(name).encode("ascii"),
        "binding-src/driver.blood": binding(spec).encode("ascii"),
        "binding-src/policy.blood": source,
        "binding.c": native(spec).encode("ascii"),
    }


def reconcile(expected, actual, verify):
    extra = actual.keys() - expected.keys()
    require(not extra, f"unexpected generated inputs: {sorted(extra)}")
    changed = {key: value for key, value in expected.items() if actual.get(key) != value}
    if verify:
        require(not changed, f"missing or modified generated files: {sorted(changed)}")
    return changed


def generate(desc, policy, name, output, verify=False):
    expected = render(desc, policy, name)
    dest = output / "binding-src"
    require(not dest.is_symlink(), "invalid generated package directory")
    if not verify:
        dest.mkdir(exist_ok=True)
    actual = {}
    for path in dest.iterdir():
        key = str(path.relative_to(output))
        require(key in expected, f"unexpected generated input: {key}")
        actual[key] = read_source(path)
    target = output / "binding.c"
    if target.exists() or target.is_symlink():
        actual["binding.c"] = read_source(target)
    # Keep unchanged mtimes. Publish the native target last if it changed.
    for key, data in reconcile(expected, actual, verify).items():
        replace(output / key, data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("descriptor", "policy", "output"):
        parser.add_argument("--" + arg, required=True, type=Path)
    parser.add_argument("--name", required=True)
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    generate(args.descriptor, args.policy, args.name, args.output, args.verify)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f"blood registration: {error}")
