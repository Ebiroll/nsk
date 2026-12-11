#!/usr/bin/env python3
"""Compare net_run (built for the PC: make host-net_run) with TensorFlow Lite.

    tools/net_run_check.py <model.tflite> [more models]

For each model: three random inputs through TensorFlow's interpreter with
its reference kernels, the same through build/host/net_run, and the outputs
compared byte for byte. Needs the tensorflow Python package.
"""
import os, subprocess, sys, tempfile
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import tensorflow as tf

NET_RUN = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build", "host", "net_run")

def check(model):
    ref = tf.lite.Interpreter(model, experimental_op_resolver_type=tf.lite.experimental.OpResolverType.BUILTIN_REF)
    ref.allocate_tensors()
    inputs, outputs = ref.get_input_details(), ref.get_output_details()
    rng = np.random.default_rng(1)
    worst = 0
    with tempfile.TemporaryDirectory() as d:
        expected, lines = [], []
        for n in range(3):
            names = []
            for i, t in enumerate(inputs):
                data = rng.integers(0, 256, size=t["shape"], dtype=np.uint8).astype(t["dtype"])
                path = os.path.join(d, "in%d_%d.raw" % (n, i))
                data.tofile(path)
                names.append(path)
                ref.set_tensor(t["index"], data)
            ref.invoke()
            expected.append([ref.get_tensor(t["index"]).copy() for t in outputs])
            lines.append(" ".join(names))
        open(os.path.join(d, "list.txt"), "w").write("\n".join(lines) + "\n")
        run = subprocess.run([NET_RUN, "--container", model, "--input_list", os.path.join(d, "list.txt"),
                              "--output_dir", os.path.join(d, "out")], capture_output=True, text=True)
        if run.returncode:
            print(run.stdout + run.stderr)
            return None
        for n in range(3):
            for want, t in zip(expected[n], outputs):
                name = t["name"].replace("/", "_").replace(":", "_").replace(" ", "_")
                got = np.fromfile(os.path.join(d, "out", "Result_%d" % n, name + ".raw"), dtype=t["dtype"])
                diff = np.abs(got.astype(np.int64) - want.reshape(-1).astype(np.int64))
                worst = max(worst, int(diff.max()))
    return worst

bad = 0
for model in sys.argv[1:] or sys.exit(__doc__):
    worst = check(model)
    if worst is None:
        print("%s: net_run failed" % model); bad = 1
    else:
        print("%s: largest difference from TensorFlow's reference kernels: %d%s" %
              (os.path.basename(model), worst, "" if worst else " (the same bytes)"))
        bad |= worst > 1
sys.exit(bad)
