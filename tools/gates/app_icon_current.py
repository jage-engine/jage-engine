#!/usr/bin/env python3
"""App icon gate: the committed icon files in engine/platform/icon (PNG set, .icns, .ico and the
embedded table) must equal a fresh render of the brand set's SVG sources (the mark, the dark wordmark, the light logo). `jage app-icon --check` renders the sources,
compares the committed PNGs with the render and requires the containers to be exactly what the committed PNGs
build. Usage: app_icon_current.py <path-to-jage-binary> [--tolerance N] (N: largest allowed per-channel difference
between the committed PNGs and the render, 0 on the platform that wrote them). The logo kit in templates/logo-kit
holds the same files under names for a game's author, byte for byte. Exit 1 when stale."""
import pathlib, subprocess, sys

root = pathlib.Path(__file__).resolve().parents[2]
binary = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else str(root / "build" / "macos-clang" / "cli" / "jage")
extra = [a for a in sys.argv[1:] if a != binary]
result = subprocess.run([binary, "app-icon", "--src", str(root / "engine" / "platform" / "icon"), "--check", *extra], text=True, capture_output=True)
sys.stdout.write(result.stdout)
sys.stderr.write(result.stderr)
icon, kit = root / "engine" / "platform" / "icon", root / "templates" / "logo-kit"
copies = {p.name: p for p in (icon / "brand").iterdir() if p.name != "README.md"}
copies |= {f"png/jage-mark-{n}.png": icon / "png" / f"jage-{n}.png" for n in (16, 32, 48, 64, 128, 256, 512, 1024)}
copies |= {f"png/jage-logo-on-{s}-{h}.png": icon / "png" / f"splash-{s}-{h}.png" for s in ("dark", "light") for h in (64, 128, 256, 512)}
held = {p.relative_to(kit).as_posix() for p in kit.rglob("*") if p.is_file()} - {"README.md"}
stale = [f"{kit / name} is no copy of {source}" for name, source in sorted(copies.items()) if name not in held or (kit / name).read_bytes() != source.read_bytes()]
stale += [f"{kit / name} has no source in {icon}" for name in sorted(held - copies.keys())]
print("\n".join(stale) if stale else f"logo kit: {len(copies)} files equal their sources")
sys.exit(1 if result.returncode != 0 or stale else 0)
