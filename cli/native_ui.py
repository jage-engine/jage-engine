"""cli.native_ui: jage links no web view framework or library (manual 01, "Installing the engine"). Usage: native_ui.py <jage>.

Two reads: the Ninja build statement that links the executable, found in the build.ninja above it, and the libraries the built program
loads as the system's loader sees them (otool -L on macOS, ldd on Linux, the import and delay-import tables of the PE file on Windows),
which also catch auto-linked libraries and the ones a linked library brings. WebKit, JavaScriptCore, the WebView2 loader, CEF, Chromium,
Electron, Qt WebEngine and MSHTML are refused by name. A self-test proves the check finds each of them."""
import pathlib
import re
import shutil
import struct
import subprocess
import sys

CEF = re.compile(r"^(lib)?cef(_sandbox|_dll_wrapper)?(\.(dll|lib|so|dylib|framework|a))*$")
WEB_WORDS = ("webkit", "webview2", "javascriptcore", "chromium", "electron", "webengine", "mshtml")


def web_views(line):
    found = []
    if "chromium embedded framework" in line.lower():
        found.append("Chromium Embedded Framework")
    for token in line.split():
        name = re.split(r"[\\/]", token)[-1].lower()
        if any(w in name for w in WEB_WORDS) or CEF.match(name) or name == "-lcef":
            found.append(token)
    return found


def link_line(jage):
    exe = pathlib.Path(jage).resolve()
    for folder in exe.parents:
        ninja = folder / "build.ninja"
        if not ninja.exists():
            continue
        target = exe.relative_to(folder).as_posix()
        heads = (f"build {target}:", f"build {target.replace('/', chr(92))}:")
        lines = ninja.read_text(errors="replace").splitlines()
        for i, line in enumerate(lines):
            if line.startswith(heads) and "_EXECUTABLE_LINKER__" in line:
                block = [line]
                for more in lines[i + 1:]:
                    if not more.startswith("  "):
                        break
                    block.append(more)
                return "\n".join(block)
        return None
    return None


def otool_names(text):
    return [line.strip().split(" (compatibility")[0] for line in text.splitlines()[1:] if line.strip()]


def ldd_names(text):
    names = []
    for line in text.splitlines():
        parts = line.strip().split(" => ")
        path = parts[-1].split(" (")[0].strip()
        names.append(path if path and path != "not found" else parts[0].strip())
    return [n for n in names if n]


def pe_imports(data):
    if data[:2] != b"MZ":
        return None
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        return None
    sections, optional_size = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    dirs = optional + (112 if struct.unpack_from("<H", data, optional)[0] == 0x20B else 96)
    table = optional + optional_size
    spans = [struct.unpack_from("<IIII", data, table + 40 * i + 8) for i in range(sections)]

    def offset(rva):
        for size, address, _, raw in spans:
            if address <= rva < address + max(size, 1):
                return raw + rva - address
        return None

    def name_at(rva):
        at = offset(rva)
        return None if at is None else data[at:data.index(b"\0", at)].decode("ascii", "replace")

    names = []
    for index, stride, name_field in ((1, 20, 12), (13, 32, 4)):
        rva = struct.unpack_from("<I", data, dirs + 8 * index)[0]
        at = offset(rva) if rva else None
        while at is not None and at + stride <= len(data) and any(data[at:at + stride]):
            name = name_at(struct.unpack_from("<I", data, at + name_field)[0])
            if name:
                names.append(name)
            at += stride
    return names


def loaded_libraries(jage):
    exe = pathlib.Path(jage).resolve()
    if sys.platform == "darwin":
        seen, queue, names = set(), [exe], []
        while queue:
            path = queue.pop()
            if path in seen:
                continue
            seen.add(path)
            out = subprocess.run(["otool", "-L", str(path)], capture_output=True, text=True)
            if out.returncode != 0:
                return None, f"otool -L {path} failed"
            for name in otool_names(out.stdout):
                names.append(name)
                if not name.startswith(("/System/", "/usr/lib/")) and pathlib.Path(name).is_file():
                    queue.append(pathlib.Path(name).resolve())
        return names, None
    if sys.platform.startswith("linux"):
        tool = shutil.which("ldd")
        if tool is None:
            return None, "no ldd to read the libraries jage loads"
        out = subprocess.run([tool, str(exe)], capture_output=True, text=True)
        return (ldd_names(out.stdout), None) if out.returncode == 0 else (None, f"ldd {exe} failed")
    seen, queue, names = set(), [exe], []
    while queue:
        path = queue.pop()
        if path in seen:
            continue
        seen.add(path)
        found = pe_imports(path.read_bytes())
        if found is None:
            return None, f"{path} is no PE file"
        for name in found:
            names.append(name)
            beside = exe.parent / name
            if beside.is_file():
                queue.append(beside.resolve())
    return names, None


findings = []
for sample, expect in (("-framework WebKit", 1), ("C:/sdk/WebView2LoaderStatic.lib", 1), ("/opt/cef/libcef.so -lfoo", 1), ("-lcef", 1),
                       ("-framework JavaScriptCore", 1), ("Qt6WebEngineCore.dll", 1), ("/opt/app/libelectron.so", 1), ("mshtml.dll", 1),
                       ("libchromium_base.dylib", 1), ("-framework Cocoa -framework Metal sourcefile.o interface.a", 0)):
    if len(web_views(sample)) != expect:
        findings.append(f"self-test: {sample!r} gives {web_views(sample)}, expected {expect} finding(s)")
otool_sample = ("/x/jage:\n\t/System/Library/Frameworks/WebKit.framework/Versions/A/WebKit (compatibility version 1.0.0, current version 1.0.0)\n"
                "\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1.0.0)\n")
ldd_sample = "\tlinux-vdso.so.1 (0x00007ffd)\n\tlibQt6WebEngineCore.so.6 => /usr/lib/libQt6WebEngineCore.so.6 (0x00007f)\n\tlibc.so.6 => /lib/libc.so.6 (0x7f)\n"
for reader, sample in ((otool_names, otool_sample), (ldd_names, ldd_sample)):
    got = [w for name in reader(sample) for w in web_views(name)]
    if len(got) != 1:
        findings.append(f"self-test: {reader.__name__} finds {got} in its sample, expected 1")
line = link_line(sys.argv[1])
if line is None:
    findings.append(f"no build.ninja above {sys.argv[1]} links it")
else:
    findings += [f"the link line of jage names {w}" for w in web_views(line)]
libraries, error = loaded_libraries(sys.argv[1])
if error:
    findings.append(error)
else:
    findings += [f"jage loads {w}" for name in libraries for w in web_views(name)]
for f in findings:
    print(f"FAIL {f}")
print(f"cli.native_ui: {len(findings)} findings, {len(libraries or [])} loaded libraries read")
sys.exit(1 if findings else 0)
