# This file is a part of Julia. License is MIT: https://julialang.org/license

from argparse import Namespace
from collections import defaultdict
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import generate
from receipt import digest


class NoticeTests(unittest.TestCase):
    def setUp(self):
        scratch = TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        root = Path(scratch.name)
        self.args = Namespace(julia_dir=root / "share/julia", host_dir=None,
                              revision="fixture", work=root / "cli/wasm-release",
                              build_prefix=root, build_libdir=root / "lib",
                              built_llvm=False, sdk_root=root / "sdk",
                              image=None, triple="wasm64-wasip1")
        self.notices = defaultdict(lambda: (set(), {}))

    def test_uncovered_base_payload(self):
        base = self.args.julia_dir / "base"
        base.mkdir(parents=True)
        generate.bundled_notices(self.notices, self.args, set(), {})
        (base / "review-uncovered-widget.js").write_text("/* fixture */\n")
        with self.assertRaisesRegex(ValueError, "no notice for bundled file: base/review-uncovered-widget.js"):
            generate.bundled_notices(self.notices, self.args, set(), {})

    def test_copied_builtins_require_provenance(self):
        archive = self.args.sdk_root / "libclang_rt.builtins.a"
        archive.parent.mkdir()
        archive.write_bytes(b"fixture builtins")
        receipt = self.args.sdk_root / ".compiler-rt-notices.json"
        with patch.object(generate, "driver_inputs", return_value={archive}):
            with self.assertRaisesRegex(ValueError, "no notice for link input"):
                generate.linked_notices(self.notices, self.args, {})
            receipt.write_text(json.dumps({"revision": generate.llvm_pin(),
                                           "files": {archive.name: digest(archive)}}))
            generate.linked_notices(self.notices, self.args, {})
            self.assertTrue(any(key[0] == "compiler-rt builtins" for key in self.notices))
            archive.write_bytes(b"replacement builtins")
            with self.assertRaisesRegex(ValueError, "no notice for link input"):
                generate.linked_notices(self.notices, self.args, {})

    def test_external_llvm_requires_explicit_notice(self):
        archive = self.args.build_libdir / "libLLVMCore.a"
        archive.parent.mkdir()
        archive.write_bytes(b"fixture llvm")
        receipt = archive.parent / ".wasi-llvm-notices.json"
        revision = generate.pinned("llvm", "LLVM_SHA1") + " " + generate.llvm_pin()
        receipt.write_text(json.dumps({"revision": revision, "files": {archive.name: digest(archive)}}))
        with patch.object(generate, "driver_inputs", return_value={archive}):
            with self.assertRaisesRegex(ValueError, "no notice for link input"):
                generate.linked_notices(self.notices, self.args, {})
            self.args.built_llvm = True
            generate.linked_notices(self.notices, self.args, {})
            self.assertTrue(any(key[0] == "LLVM" for key in self.notices))


if __name__ == "__main__":
    unittest.main()
