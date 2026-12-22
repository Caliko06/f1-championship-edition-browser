#!/usr/bin/env python3
"""tools/sample_hot.py — where the browser's GPU process main thread (CrGpuMain) spends its time, from macOS `sample`.

  sample <gpu-process-pid> 6 1 -file out.txt        # during a race; the pid is the child with --type=gpu-process
  python3 tools/sample_hot.py out.txt

Prints self time by library and the inclusive time of every Metal / AGX / IOGPU / objc entry point (named in system
frameworks even though Chrome's ANGLE is stripped): newRenderPipelineState (pipeline-cache misses), descriptor
alloc/dealloc, AGXBuffer creation, drawIndexedPrimitives, renderCommandEncoder. See web/plan/plan.json step 10.
(Pick the pid of YOUR Chrome: `ps -axo pid,ppid,command` and match the parent; other apps have gpu-process helpers too.)
"""
import collections
import re
import sys

lines = open(sys.argv[1]).read().split("\n")
start = next(i for i, l in enumerate(lines) if re.match(r"^\s+\d+ Thread_\d+: CrGpuMain", l))
end = next((i for i in range(start + 1, len(lines)) if re.match(r"^\s{4}\d+ Thread_", lines[i])), len(lines))
nodes = []
for l in lines[start + 1:end]:
    m = re.match(r"^([ +!:|]*?)(\d+) (.*)$", l)
    if not m:
        continue
    rest = m.group(3)
    lib = re.search(r"\(in ([^)]*)\)", rest)
    nodes.append((len(m.group(1)), int(m.group(2)), re.sub(r"\s+\(in [^)]*\).*$", "", rest), lib.group(1) if lib else "?"))
total = int(re.match(r"^\s+(\d+)", lines[start]).group(1))
selfc, incl = collections.Counter(), collections.Counter()
stack = []
for i, (d, c, n, lib) in enumerate(nodes):
    ch = 0
    j = i + 1
    first = nodes[i + 1][0] if i + 1 < len(nodes) and nodes[i + 1][0] > d else None
    while j < len(nodes) and nodes[j][0] > d:
        if nodes[j][0] == first:
            ch += nodes[j][1]
        j += 1
    selfc[lib] += c - ch
    while stack and stack[-1][0] >= d:
        stack.pop()
    if n not in [x[1] for x in stack]:
        incl[(n, lib)] += c
    stack.append((d, n))
print(f"CrGpuMain samples: {total} (1 ms each)")
print("== self time by library")
for lib, v in selfc.most_common(10):
    print(f"{v:6d} {100 * v / total:5.1f}%  {lib}")
print("== inclusive, Metal/AGX/IOGPU/objc entry points")
shown = 0
for (n, lib), v in incl.most_common(400):
    if lib in ("Metal", "AGXMetalG17G", "IOGPU", "libobjc.A.dylib", "libsystem_c.dylib") and shown < 30:
        print(f"{v:6d} {100 * v / total:5.1f}%  [{lib[:12]}] {n[:105]}")
        shown += 1
