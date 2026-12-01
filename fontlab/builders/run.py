"""Entry point for font builds. Runs in a Python that has fontTools (see toolchain.py),
so nothing here imports fontlab.

  run.py < jobs     one JSON object per line:
                    {"out": path, "src": path, "variable": path, "method": "instance"
                     or "graft", "axes": {tag: value}, "wght": number}

Rebuilds each face at `wght` from its variable font (weights.at_weight). Jobs run in parallel.
"""

import json
import sys
from concurrent.futures import ProcessPoolExecutor

import weights


def build(job):
    f = weights.at_weight(job["src"], job["variable"], job["method"], job.get("axes", {}), job["wght"])
    f.save(job["out"])


def main(argv):
    if argv:
        sys.exit(__doc__)
    jobs = [json.loads(line) for line in sys.stdin if line.strip()]
    with ProcessPoolExecutor() as pool:
        list(pool.map(build, jobs))


if __name__ == "__main__":
    main(sys.argv[1:])
