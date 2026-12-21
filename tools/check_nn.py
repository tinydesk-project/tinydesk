"""check_nn.py - the nn module (bnn, third_party/bnn) works in the firmware's MicroPython.

    python tools/check_nn.py PATH/TO/tdsim

Starts the simulated desktop (tools/tdsim.c) and runs a script that builds,
trains, saves and loads networks the way scripts and apps do: XOR with a
dense network, a classifier with class labels (a list, and a bytearray)
and input scaling, samples as lists, array('f') and bytearray, a small
CNN and an embedding/conv1d text network, an early stop from on_epoch,
and the errors a script gets for bad input. The script writes what it
saw; this fails on anything unexpected. Run by ctest.
"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

PROBE = r'''import nn, json, sys
out = {}
try:
    nn.seed(1)
    net = nn.Net(2).dense(8, 'tanh').dense(1, 'sigmoid').loss('bce')
    out["repr"] = repr(net)
    x = [[0, 0], [0, 1], [1, 0], [1, 1]]
    seen = []
    net.fit(x, [[0], [1], [1], [0]], epochs=800, batch=4, lr=0.05,
            on_epoch=lambda e, l: seen.append(e) if e % 400 == 0 else None)
    out["seen"] = seen
    out["xor"] = [round(v[0]) for v in net.predict(x)]
    out["attrs"] = [net.inputs, net.outputs, list(net.shape), net.params]
    out["layers"] = [[k, a, list(s), p] for k, a, s, p in net.layers()]
    net.save("xor.bnn3")
    out["loaded"] = [round(v[0]) for v in nn.load("/root/xor.bnn3").predict(x)]
    import array
    out["array"] = round(net.predict(array.array('f', [0, 1]))[0])
    out["bytes"] = round(net.predict(bytearray([1, 1]))[0])
    c = nn.Net(4).dense(16, 'relu').dense(3, 'softmax').loss('cross_entropy')
    xs = [[i % 3 * 100, (i // 3) % 2, 1, 50] for i in range(30)]
    ys = [i % 3 for i in range(30)]
    c.normalize(xs)
    c.fit(xs, ys, epochs=200, batch=8, lr=0.01)
    c.free_training()
    out["acc"] = c.accuracy(xs, ys)
    out["label_bytes"] = c.accuracy(xs, bytearray(ys))
    c.save("cls.bnn3")
    out["scaled"] = nn.load("cls.bnn3").classify(xs[:3])
    n = [0]
    def stop(e, l):
        n[0] = e
        return False
    c.fit(xs, ys, epochs=50, on_epoch=stop)
    out["stopped"] = n[0]
    cnn = nn.Net((1, 8, 8)).conv2d(4, 3, pad='same', act='relu').maxpool(2).dense(2, 'softmax')
    out["cnn"] = [list(cnn.layers()[1][2]), len(cnn.predict([0.5] * 64))]
    txt = nn.Net(6).embedding(20, 4).conv1d(8, 3, act='relu').global_maxpool().dense(2, 'softmax')
    txt.loss('cross_entropy')
    txt.fit([[1, 2, 3, 0, 0, 0], [4, 5, 6, 0, 0, 0]], [0, 1], epochs=60, batch=2, lr=0.01)
    out["text"] = [list(txt.shape), txt.classify([[1, 2, 3, 0, 0, 0], [4, 5, 6, 0, 0, 0]])]
    errors = []
    for f in (lambda: net.predict([1, 2, 3]), lambda: nn.Net(3).dense(2, 'bogus'),
              lambda: nn.load("nope.bnn3"), lambda: c.fit(xs, [5] * 30), lambda: nn.Net(0),
              lambda: net.predict("ab")):
        try:
            f()
            errors.append("no error")
        except Exception as e:
            errors.append(type(e).__name__)
    out["errors"] = errors
    net.free()
    out["freed"] = repr(net)
except Exception as e:
    import io
    s = io.StringIO()
    sys.print_exception(e, s)
    out["error"] = s.getvalue()
f = open("/root/nn_check.json", "w")
f.write(json.dumps(out))
f.close()
'''

WANT = {
    "repr": "<nn.Net (2, 1, 1) -> dense 8 tanh -> dense 1 sigmoid, 33 parameters>",
    "seen": [400, 800],
    "xor": [0, 1, 1, 0],
    "attrs": [2, 1, [2, 1, 1], 33],
    "layers": [["dense", "tanh", [8, 1, 1], 24], ["dense", "sigmoid", [1, 1, 1], 9]],
    "loaded": [0, 1, 1, 0],
    "array": 1,
    "bytes": 0,
    "acc": 1.0,
    "label_bytes": 1.0,
    "scaled": [0, 1, 2],
    "stopped": 1,
    "cnn": [[4, 4, 4], 2],
    "text": [[1, 1, 6], [0, 1]],
    "errors": ["ValueError", "ValueError", "OSError", "ValueError", "ValueError", "TypeError"],
    "freed": "<nn.Net, freed>",
}


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    tdsim = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="nn-check-") as work:
        root = Path(work) / "tinydesk_fs" / "root"
        root.mkdir(parents=True)
        (root / "probe.py").write_text(PROBE, encoding="utf-8")
        run = subprocess.run([str(tdsim), "wait=300", "key=Enter", "wait=1500", "type=py /root/probe.py\\r",
                              "wait=5000", "shot"], cwd=work, capture_output=True, text=True,
                             encoding="utf-8", errors="replace", timeout=120)
        result = root / "nn_check.json"
        if not result.exists():
            print(run.stdout[-3000:])
            sys.exit("check_nn: the probe did not run in the simulator (see the screen above)")
        got = json.loads(result.read_text(encoding="utf-8"))
        # The library's messages go to the module, never to the terminal.
        stray = [line for line in (run.stdout + run.stderr).splitlines() if line.startswith("nn_")]
    errors = []
    if "error" in got:
        errors.append("the probe failed:\n" + got["error"])
    for key, want in WANT.items():
        if got.get(key) != want:
            errors.append("%s: want %r, got %r" % (key, want, got.get(key)))
    if stray:
        errors.append("library output reached the terminal: %r" % stray[:3])
    for e in errors:
        print("check_nn:", e)
    if errors:
        print("check_nn: if td_py_nn.c changed its names, regenerate ports/common/python/gen with tools/micropython/gen.sh")
        return 1
    print("check_nn: nn works: dense, CNN and text networks train, predict, save and load")
    return 0


if __name__ == "__main__":
    sys.exit(main())
