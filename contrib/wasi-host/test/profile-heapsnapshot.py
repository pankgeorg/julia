#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import time


CAPTURE = """
using Profile
@assert Sys.KERNEL === :WASI && ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0
const live_snapshot_marker = ARGS[2]
Profile.take_heap_snapshot(ARGS[1]; streaming=true, redact_data=false)
println(Sys.WORD_SIZE)
"""

ASSEMBLE = """
using Profile
@assert Sys.KERNEL !== :WASI && Sys.WORD_SIZE == parse(Int, ARGS[3])
@assert ENDIAN_BOM == 0x04030201
Profile.HeapSnapshot.assemble_snapshot(ARGS[1], ARGS[2])
"""


def check_snapshot(prefix, output, word_size, marker):
    metadata = json.loads(prefix.with_suffix(".metadata.json").read_bytes())["snapshot"]
    snapshot = json.loads(output.read_bytes())
    assert snapshot["snapshot"] == metadata, "assembled metadata differs from the guest metadata"
    nodes, edges, strings = (snapshot[key] for key in ("nodes", "edges", "strings"))
    node_fields = metadata["meta"]["node_fields"]
    edge_fields = metadata["meta"]["edge_fields"]
    node_count, edge_count = metadata["node_count"], metadata["edge_count"]
    node_width, edge_width = len(node_fields), len(edge_fields)
    assert node_count > 0 and len(nodes) == node_count * node_width, "wrong node count"
    assert edge_count > 0 and len(edges) == edge_count * edge_width, "wrong edge count"
    assert sum(nodes[node_fields.index("edge_count")::node_width]) == edge_count, "wrong outgoing edge count"
    targets = edges[edge_fields.index("to_node")::edge_width]
    assert all(0 <= target < len(nodes) and target % node_width == 0 for target in targets), "invalid edge target"

    # Each valid UTF-8 record must survive JSON escaping in its original slot.
    length_field = struct.Struct({32: "<I", 64: "<Q"}[word_size])
    with prefix.with_suffix(".strings").open("rb") as source:
        for index, value in enumerate(strings):
            length = source.read(length_field.size)
            assert len(length) == length_field.size, "extra string table entries"
            size, = length_field.unpack(length)
            raw = source.read(size)
            assert len(raw) == size and isinstance(value, str), f"invalid string entry {index}"
            try:
                expected = raw.decode("utf-8")
            except UnicodeDecodeError:
                continue
            assert value == expected, f"string entry {index} differs from the guest record"
        assert not source.read(1), "missing string table entries"
    names = nodes[node_fields.index("name")::node_width]
    assert all(0 <= index < len(strings) for index in names), "invalid node name index"
    assert any(strings[index] == marker for index in names), "missing live marker string"
    print(f"ok assembled {node_count} nodes, {edge_count} edges, {len(strings)} strings")


def main():
    parser = argparse.ArgumentParser(description="Assemble a live lean WASI heap snapshot on native Julia.")
    parser.add_argument("lean_julia", type=Path, help="installed lean WASI Julia launcher")
    parser.add_argument("native_julia", type=Path, help="native little-endian Julia of the same word size")
    args = parser.parse_args()
    marker = 'lean heap snapshot "marker"\n'
    with tempfile.TemporaryDirectory() as work:
        prefix = Path(work) / "live"
        output = prefix.with_suffix(".heapsnapshot")
        start = time.monotonic()
        capture = subprocess.run(
            [args.lean_julia.resolve(), "--startup-file=no", "--compiled-modules=no", "-e", CAPTURE, prefix, marker],
            check=True, stdout=subprocess.PIPE, text=True, timeout=90,
        )
        word_size = int(capture.stdout)
        print(f"ok lean WASI capture ({time.monotonic() - start:.2f}s)", flush=True)
        start = time.monotonic()
        subprocess.run(
            [args.native_julia.resolve(), "--startup-file=no", "-e", ASSEMBLE, prefix, output, str(word_size)],
            check=True, timeout=90,
        )
        check_snapshot(prefix, output, word_size, marker)
        print(f"ok native assembly and validation ({time.monotonic() - start:.2f}s)")


if __name__ == "__main__":
    main()
