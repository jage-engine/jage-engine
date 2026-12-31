"""Loads a built jage._jage without the package (no NumPy needed) and checks the CLI twin and the C++ hash sequence.
Usage: check_module.py <path of _jage.*.so or .pyd>"""
import importlib.machinery
import importlib.util
import sys
import types


def main() -> int:
    path = sys.argv[1]
    package = types.ModuleType("jage")
    package.__path__ = []
    sys.modules["jage"] = package
    loader = importlib.machinery.ExtensionFileLoader("jage._jage", path)
    spec = importlib.util.spec_from_file_location("jage._jage", path, loader=loader)
    assert spec is not None
    m = importlib.util.module_from_spec(spec)
    loader.exec_module(m)
    version = m.cli.run("version")
    print("module", path, "cli version", "ok" if version.ok else "FAILED")
    sim = m.Simulation("ecs-churn", seed=7, entities=400)
    hashes = []
    for _ in range(20):
        sim.step()
        hashes.append(sim.hash())
    r = m.cli.run("sim", "--scenario", "ecs-churn", "--seed", "7", "--entities", "400", "--hashes", "run", "20")
    cpp = [int(line.split()[2], 16) for line in r.output.splitlines() if line.startswith("step ") and len(line.split()) == 3]
    parity = r.ok and cpp == hashes
    print("hash parity with jage sim --hashes run:", "ok" if parity else "FAILED")
    sim.close()
    m.stop()
    return 0 if version.ok and parity else 1


if __name__ == "__main__":
    sys.exit(main())
