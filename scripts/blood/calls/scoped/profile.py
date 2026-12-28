# SPDX-License-Identifier: GPL-2.0-only
"""Closed input schema. An author selects a policy, never a destination."""
from dataclasses import dataclass
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parent
SNAPSHOT = "bk_value_snapshot_v3"
PROPOSE = "bk_value_propose_v3"
OPERATIONS = (SNAPSHOT, PROPOSE)
DOMAINS = {"alarm": (4095, 1), "budget": (4095, 100)}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def unique(pairs):
    obj = dict(pairs)
    require(len(pairs) == len(obj), "duplicate profile field")
    return obj


@dataclass(frozen=True)
class Binding:
    key: str
    input_max: int
    output_max: int
    outcomes: frozenset

    @property
    def package(self):
        return "bk_" + self.key

    @property
    def entry(self):
        return self.package + "_policy_v3"

    @property
    def wrapper(self):
        return self.package + "_invoke_v3"


def admit(key):
    schema = json.loads((ROOT / "profiles.json").read_text(), object_pairs_hook=unique)
    require(set(schema) == {"schema", "toolchain", "service", "consumers"}
            and type(schema["schema"]) is int and schema["schema"] == 1
            and schema["toolchain"] == "0.0.23" and schema["service"] == "scoped_value_v1",
            "unknown service contract")
    require(key in DOMAINS and set(schema["consumers"]) == DOMAINS.keys(), "unregistered consumer")
    for name, limits in schema["consumers"].items():
        require(set(limits) == {"input_max", "output_max"}
                and all(type(v) is int for v in limits.values())
                and (limits["input_max"], limits["output_max"]) == DOMAINS[name],
                "limits differ from reviewed C authority")
    source = ROOT / "consumers" / (key + ".blood")
    require(source.is_file() and source.resolve() == source and source.stat().st_size <= 8192,
            "invalid policy source")
    data = source.read_bytes()
    text = data.decode("ascii")
    require(not re.search(r"[^\x20-\x7e\n\t]", text), "unexpected character")
    # Full-file grammar: no extra items, macros, comptime, imports, directives,
    # alternate signatures, token manipulation, or application-controlled FFI.
    normalized = " ".join(re.sub(r"//[^\n]*", "", text).split())
    namespace = "bk_" + key
    entry = namespace + "_policy_v3"
    prefix = f"namespace {namespace} fn decide(value: i64) -> u32 {{ "
    suffix = (f' }} @c_fn("{entry}", signal_safe: true) '
              f'pub fn {entry}(scope: u64) -> i64 needs {{ ScopedValue }} {{ '
              'let value = ScopedValue.snapshot(scope) if value < 0i64 { return value } '
              'ScopedValue.propose(scope, decide(value)) }')
    require(normalized.startswith(prefix) and normalized.endswith(suffix), "fixed entry mismatch")
    body = normalized[len(prefix):-len(suffix)]
    limit, maximum = DOMAINS[key]
    outcomes = set()
    count = 0
    while body.startswith("if "):
        m = re.match(r"if value (?:<|<=|==|>=|>) (\d{1,4})i64 \{ return (\d{1,3})u32 \} ", body)
        require(m and int(m[1]) <= limit and int(m[2]) <= maximum and count < 4,
                "expected bounded scalar decision")
        outcomes.add(int(m[2]))
        count += 1
        body = body[m.end():]
    require(count and re.fullmatch(r"\d{1,3}u32", body) and int(body[:-3]) <= maximum,
            "expected bounded default")
    outcomes.add(int(body[:-3]))
    return Binding(key, limit, maximum, frozenset(outcomes)), data


def stage(key, private_directory):
    binding, data = admit(key)
    package = private_directory / "package"
    package.mkdir(mode=0o700)
    manifest = f'''Package {{
    name: "{binding.package}"
    src: "."
    toolchain: "0.0.23"
    caps: []
    ffi: Ffi {{ symbols: ["{binding.entry}", "{SNAPSHOT}", "{PROPOSE}"] }}
}}
'''
    service = f'''extern service ScopedValue {{
    fn snapshot(scope: u64) -> i64 = "{SNAPSHOT}";
    fn propose(scope: u64, candidate: u32) -> i64 = "{PROPOSE}";
}}
'''
    (package / "package.blood").write_text(manifest)
    # Keep the declaration in the same file as its uses. No cross-file
    # visibility assumption, duplicate namespace, or package-level FFI grant.
    namespace = f"namespace {binding.package}\n".encode("ascii")
    require(data.count(namespace) == 1 and namespace in data.splitlines(keepends=True),
            "expected one namespace line")
    (package / "policy.blood").write_bytes(
        data.replace(namespace, namespace + b"\n" + service.encode("ascii"), 1))
    return binding, package
