"""Exercise package.py stage and manifest (contract 2) on local fixtures and this repository's own code.

The manifest's provides must equal the code constants, the requires ranges in interfaces.json must agree with the
decoders' floors and ceilings in code and dependencies.lock, and the settings must be the processes' strict settings
tables (each process's config test holds its table equal to the names its reader accepts). No binary runs."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("package.py")
REPO = SCRIPT.resolve().parent.parent.parent
SHA = "a" * 40
FEATURE = "market-catalog-v1"
MONEY_SHA256 = "f" * 64
CONTRACT_2_KEYS = ["contract", "repo", "sha", "shortSha", "ref", "tag", "channel", "version", "builtAt", "runId",
                   "provides", "requires", "moneySchemaSha256", "settings", "artifacts"]
# The files package.py reads from --source (a mutated copy of them is a fixture tree).
SOURCE_FILES = [
    "interfaces.json",
    "client/include/cluster_tools/client/Protocol.h",
    "app/genesis/GenesisPlan.h",
    "app/genesis/GenesisRunner.cpp",
    "app/forwarder/ForwarderConfig.cpp",
    "app/bridge/BridgeConfig.cpp",
    "app/genesis/GenesisSettings.cpp",
]


def text(rel):
    return (REPO / rel).read_text(encoding="utf-8")


def one(rel, pattern):
    """The integer of the one match of `pattern` in `rel`."""
    found = re.findall(pattern, text(rel))
    if len(found) != 1:
        raise AssertionError(f"{rel}: {len(found)} matches of {pattern}")
    return int(found[0])


def lock():
    return json.loads(text("dependencies.lock"))


def key_table(rel, function):
    """The string literals between `keys = {` and `};` of `function` (a looser read than package.py's)."""
    src = text(rel)
    start = src.index(f"&{function}()")
    body = src[src.index("keys = {", start):src.index("};", start)]
    return re.findall(r'"([A-Z0-9_]+)"', body)


def exact(name, values):
    """Exact decoders: every value is the same version v, and the interface's range is [v, v]."""
    if len(set(values)) != 1:
        raise AssertionError(f"{name}: the code disagrees with itself: {values}")
    return [values[0], values[0]]


def spanning(name, lowest, newest):
    """Decoders of several versions: every lowest agrees, every newest agrees, and the range is [lowest, newest]."""
    if len(set(lowest)) != 1 or len(set(newest)) != 1 or lowest[0] > newest[0]:
        raise AssertionError(f"{name}: the code disagrees with itself: {lowest} to {newest}")
    return [lowest[0], newest[0]]


def code_requires():
    """The requires range of each interface as the decoders and writers in code (and the lock floors) define it."""
    pins = lock()
    fwd = "adapters/sbe/include/cluster_tools/adapters/sbe/ForwarderCodec.h"
    bridge = "adapters/sbe/include/cluster_tools/adapters/sbe/BridgeCodec.h"
    peek = "archive/include/cluster_tools/archive/FramePeek.h"
    trade = "adapters/sbe/include/cluster_tools/adapters/sbe/JournalTradeCodec.h"
    plan = "app/genesis/GenesisPlan.h"
    engine = "domain/src/EngineConfig.cpp"
    client = "client/include/cluster_tools/client/ClusterClient.h"
    archive = "archive/aeron/src/ArchiveSource.cpp"
    protocol = "client/include/cluster_tools/client/Protocol.h"
    return {
        # the forwarder and the bridge decode exactly one money version; genesis writes it as the core's ceiling
        "money-wire": exact("money-wire", [
            pins["money_schema_min_version"],
            one(fwd, r"MONEY_VERSION = ([0-9]+);"),
            one(bridge, r"MONEY_VERSION = ([0-9]+);"),
            one(plan, r"CORE_MAX_WIRE_VERSION = ([0-9]+);"),
        ]),
        # the forwarder decodes exactly one order version; genesis and the EngineConfig codec write it as the ME's
        "order-wire": exact("order-wire", [
            pins["match_schema_min_version"],
            one(fwd, r"MATCH_VERSION = ([0-9]+);"),
            one(plan, r"ME_MAX_WIRE_VERSION = ([0-9]+);"),
            one(engine, r"WIRE_VERSION = ([0-9]+);"),
        ]),
        # one archive holds both versions; the lock pins the schema of the newest
        "me-journal": spanning("me-journal", [
            one(bridge, r"JOURNAL_VERSION_MIN = ([0-9]+);"),
            one(peek, r"\bJOURNAL_SCHEMA_VERSION_MIN = ([0-9]+);"),
            one(trade, r"JOURNAL_VERSION_MIN = ([0-9]+);"),
        ], [
            pins["me_journal_schema_min_version"],
            one(bridge, r"JOURNAL_VERSION = ([0-9]+);"),
            one(peek, r"\bJOURNAL_SCHEMA_VERSION = ([0-9]+);"),
            one(trade, r"JOURNAL_VERSION = ([0-9]+);"),
        ]),
        "order-journal": exact("order-journal", [one(peek, r"CORE_ORDER_JOURNAL_SCHEMA_VERSION = ([0-9]+);")]),
        # OE-AUTH2 with hello byte 2 (cluster sessions), OE-ARCH2 with credential byte 2 (archive connects)
        "cluster-auth": exact("cluster-auth", [
            one(client, r'"OE-AUTH([0-9]+)"'),
            one(client, r"m_hello\[0\] = ([0-9]+);"),
            one(archive, r'"OE-ARCH([0-9]+)"'),
            one(archive, r"copy\[0\] = ([0-9]+);"),
            one(archive, r"bytes\[8\] != ([0-9]+)"),
        ]),
        "core-behaviour": exact("core-behaviour", [one(plan, r"CORE_BEHAVIOR = ([0-9]+);")]),
        "match-behaviour": exact("match-behaviour", [
            one(plan, r"ME_GENESIS_BEHAVIOR = ([0-9]+);"),
            one(engine, r"BEHAVIOR_VERSION = ([0-9]+);"),
        ]),
        "aeron-protocol": exact("aeron-protocol", [one(protocol, r"AERON_PROTOCOL_VERSION = ([0-9]+);")]),
    }


class PackageTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.source = REPO

    def package(self, *args, sha=SHA, error=None):
        run = subprocess.run([sys.executable, "-I", SCRIPT, *args], cwd=self.root, capture_output=True, text=True,
                             env=dict(os.environ, SOURCE_SHA=sha))
        if error:
            self.assertNotEqual(0, run.returncode, run.stdout)
            self.assertIn(error, run.stderr)
        else:
            self.assertEqual(0, run.returncode, run.stderr)

    def manifest(self, error=None, money=("15", MONEY_SHA256)):
        money_args = ["--money-version", money[0], "--money-sha256", money[1]] if money else []
        self.package("manifest", "--pkg", "pkg", "--source", str(self.source), "--repo", "cluster-tools",
                     "--sha", SHA, "--short-sha", SHA[:8], "--ref", "refs/heads/main", "--channel", "edge",
                     "--built-at", "2026-01-01T00:00:00Z", "--run-id", "1", *money_args,
                     "--arch", "amd64", "--arch", "arm64", error=error)
        path = self.root / "pkg/files/manifest.json"
        if error:
            self.assertFalse(path.exists())
            return None
        return json.loads(path.read_text())

    def stage(self, arch, catalog=True, forwarder=True, sha=SHA, selected=None, error=None):
        # A tiny ELF64 fixture with one empty section. No binaries run.
        header = bytearray(128)
        header[:6] = b"\x7fELF\x02\x01"
        header[18] = 0x3E if arch == "amd64" else 0xB7
        header[40], header[58], header[60] = 64, 64, 1
        for binary in ("ct-genesis", "ct-forwarder"):
            payload = header
            if catalog and (binary == "ct-genesis" or forwarder):
                payload = header + f"oe-feature:{FEATURE}:{binary}:{sha}\0".encode()
            (self.root / binary).write_bytes(payload)
        self.package("stage", "--dist", ".", "--out", "pkg", "--files", "ct-genesis ct-forwarder",
                     "--goarch", arch, sha=selected or sha, error=error)

    def staged(self):
        self.stage("amd64")
        self.stage("arm64")

    def mutated(self, rel, old, new):
        """A copy of the files package.py reads, with `old` replaced by `new` in `rel`; the copy becomes --source."""
        tree = self.root / "src"
        for f in SOURCE_FILES:
            (tree / f).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(REPO / f, tree / f)
        body = (tree / rel).read_text()
        self.assertIn(old, body)
        (tree / rel).write_text(body.replace(old, new, 1))
        self.source = tree

    def requires_file(self, requires):
        self.mutated("interfaces.json", text("interfaces.json"), json.dumps({"requires": requires}))

    # ---- the catalog build record (stage) becomes provides market-catalog

    def test_both_architectures_support_catalog(self):
        self.staged()
        self.assertEqual(1, self.manifest()["provides"]["market-catalog"])

    def test_build_without_catalog_record_is_refused(self):
        self.stage("amd64", catalog=False)
        self.stage("arm64", catalog=False)
        self.manifest(error="no market-catalog-v1 build record")

    def test_mixed_architectures(self):
        self.stage("amd64")
        self.stage("arm64", catalog=False)
        self.manifest(error="same build on every architecture")

    def test_forwarder_missing_marker(self):
        self.stage("amd64")
        self.stage("arm64", forwarder=False)
        self.manifest(error="same build on every architecture")

    def test_wrong_source_at_staging(self):
        self.stage("amd64", selected="b" * 40, error="does not match SOURCE_SHA")

    def test_mixed_revisions(self):
        self.stage("amd64")
        self.stage("arm64", sha="b" * 40)
        self.manifest(error="catalog build does not match")

    def test_malformed_marker(self):
        self.stage("amd64", sha="unknown", error="invalid or repeated")

    # ---- contract 2 shape

    def test_contract_2_fields_exactly(self):
        self.staged()
        m = self.manifest()
        self.assertEqual(CONTRACT_2_KEYS, list(m))
        self.assertEqual(2, m["contract"])
        self.assertEqual(MONEY_SHA256, m["moneySchemaSha256"])
        for gone in ("features", "moneySchemaVersion", "moneySchemaRef"):
            self.assertNotIn(gone, m)

    def test_provides_equal_the_code_constants(self):
        self.staged()
        self.assertEqual({
            "aeron-protocol": one("client/include/cluster_tools/client/Protocol.h",
                                  r"AERON_PROTOCOL_VERSION\s*=\s*([0-9]+)\s*;"),
            "genesis-input": one("app/genesis/GenesisPlan.h", r"GENESIS_INPUT_VERSION\s*=\s*([0-9]+)\s*;"),
            "genesis-activation": one("app/genesis/GenesisRunner.cpp", r"ct-genesis-activation/([0-9]+)"),
            "market-catalog": 1,
        }, self.manifest()["provides"])
        # the catalog record package.py looks for is the one both programs carry
        for program in ("app/genesis/main.cpp", "app/forwarder/main.cpp"):
            self.assertIn(f'"oe-feature:{FEATURE}:', text(program))

    def test_requires_agree_with_the_decoders(self):
        expected = code_requires()
        self.assertEqual(expected, json.loads(text("interfaces.json"))["requires"])
        self.staged()
        self.assertEqual(expected, self.manifest()["requires"])

    def test_aeron_protocol_names_the_pinned_aeron(self):
        pins = lock()
        named = re.findall(r'AERON_PROTOCOL_AERON_VERSION = "([0-9.]+)";',
                           text("client/include/cluster_tools/client/Protocol.h"))
        self.assertEqual([pins["aeron_version"]], named)
        self.assertEqual(pins["aeron_version"], pins["aeron_all_version"])

    def test_settings_are_the_process_tables(self):
        tables = [
            key_table("app/forwarder/ForwarderConfig.cpp", "forwarderConfigKeys"),
            key_table("app/bridge/BridgeConfig.cpp", "configKeys"),
            key_table("app/genesis/GenesisSettings.cpp", "genesisSettingKeys"),
        ]
        self.staged()
        settings = self.manifest()["settings"]
        self.assertEqual(sorted(set().union(*tables)), settings)
        # the shared names each process reads, and aeronmd's one variable
        for name in ("AERON_DIR", "CORE_AUTH_CREDENTIAL", "ME_AUTH_CREDENTIAL", "ME_JOURNAL_READER_CREDENTIAL"):
            self.assertIn(name, settings)
        # a name parse refuses by its own line is not a setting
        self.assertNotIn("BRIDGE_HALT_ON_GAP", settings)

    # ---- refusals

    def test_unknown_interface_is_refused(self):
        self.requires_file({"money-wire": [12, 12], "money-wires": [1, 1]})
        self.staged()
        self.manifest(error="names 'money-wires', which is not an interface")

    def test_min_above_max_is_refused(self):
        self.requires_file({"money-wire": [13, 12]})
        self.staged()
        self.manifest(error="money-wire min 13 is above its max 12")

    def test_malformed_ranges_are_refused(self):
        for requires, error in (
            ({"money-wire": [12]}, "must be [min, max]"),
            ({"money-wire": [0, 12]}, "money-wire min must be a positive integer"),
            ({"money-wire": [12, "12"]}, "money-wire max must be a positive integer"),
            ({"money-wire": [True, 12]}, "money-wire min must be a positive integer"),
        ):
            with self.subTest(requires=requires):
                self.setUp()
                self.requires_file(requires)
                self.staged()
                self.manifest(error=error)

    def test_interfaces_file_shape_is_strict(self):
        for body, error in (
            ('{"requires": {}, "provides": {}}', "must be exactly"),
            ('{"requires": {"money-wire": [12, 12], "money-wire": [12, 12]}}', "given twice"),
            ('{"requires": ', "is not JSON"),
        ):
            with self.subTest(body=body):
                self.setUp()
                self.mutated("interfaces.json", text("interfaces.json"), body)
                self.staged()
                self.manifest(error=error)

    def test_a_provides_constant_missing_or_twice_is_refused(self):
        line = "inline constexpr int AERON_PROTOCOL_VERSION = 1;"
        self.mutated("client/include/cluster_tools/client/Protocol.h", line, "")
        self.staged()
        self.manifest(error="0 definitions of the aeron-protocol version")
        self.setUp()
        self.mutated("client/include/cluster_tools/client/Protocol.h", line, line + "\n" + line)
        self.staged()
        self.manifest(error="2 definitions of the aeron-protocol version")

    def test_a_settings_table_package_py_cannot_read_is_refused(self):
        for new, error in (
            ('"FWD_HTTP_BIND",\n#if defined(X)\n        "FWD_X",\n#endif', "something other than string literals"),
            ('"FWD_HTTP_BIND",\n        "FWD_HTTP_BIND",', "names a variable twice"),
            ('"fwd_http_bind",', "not an environment variable name"),
        ):
            with self.subTest(new=new):
                self.setUp()
                self.mutated("app/forwarder/ForwarderConfig.cpp", '"FWD_HTTP_BIND",', new)
                self.staged()
                self.manifest(error=error)

    def test_money_schema_pin_is_checked_against_money_wire(self):
        self.staged()
        self.manifest(money=("14", MONEY_SHA256), error="money schema version 14, outside money-wire 15..15")
        self.manifest(money=("16", MONEY_SHA256), error="money schema version 16, outside money-wire 15..15")
        self.manifest(money=("15", "f" * 63), error="--money-sha256 must be 64 hex")
        self.manifest(money=None, error="--money-sha256 must be 64 hex")

    def test_a_money_pin_without_money_wire_is_refused(self):
        self.requires_file({"order-wire": [15, 15]})
        self.staged()
        self.manifest(error="neither provides nor requires money-wire")


if __name__ == "__main__":
    unittest.main()
