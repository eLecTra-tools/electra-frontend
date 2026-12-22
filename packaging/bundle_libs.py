#!/usr/bin/env python3
"""bundle_libs.py <app> - makes eLecTra.app independent of Homebrew

Copies every library its programs (Contents/MacOS, Contents/Helpers) use from outside macOS into
Contents/Frameworks, and points programs and libraries at those copies. Fails if anything still
refers to a place outside the app and the system. Sign the app afterwards.
"""
import os
import re
import shutil
import subprocess
import sys

app = os.path.abspath(sys.argv[1])
frameworks = os.path.join(app, "Contents/Frameworks")
SYSTEM = ("/usr/lib/", "/System/")


def out(*cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def deps(f):
    lines = [l.split(" (")[0].strip() for l in out("otool", "-L", f).splitlines()[1:]]
    return [l for l in lines if not l.startswith(SYSTEM)]


def rpaths(f):
    return re.findall(r"cmd LC_RPATH\n.*\n\s+path (.+?) \(offset", out("otool", "-l", f))


def locate(dep, f):
    """The file a dependency of f (where f was built) stands for"""
    here = os.path.dirname(f)
    tries = [dep]
    if dep.startswith("@rpath/"):
        tries = [os.path.join(r, dep[7:]) for r in rpaths(f)] + [os.path.join(here, dep[7:])]
    for t in tries:
        t = t.replace("@loader_path", here).replace("@executable_path", here)
        if os.path.exists(t):
            return os.path.realpath(t)
    sys.exit(f"bundle_libs: {f} needs {dep}, which is not on this Mac")


programs = []
for folder in ("MacOS", "Helpers"):
    d = os.path.join(app, "Contents", folder)
    programs += [os.path.join(d, n) for n in sorted(os.listdir(d))] if os.path.isdir(d) else []

os.makedirs(frameworks, exist_ok=True)
taken = {}                      # name in Frameworks -> the file it is a copy of
todo = [(p, p) for p in programs]   # (the copy to change, the file it came from)
while todo:
    copy, origin = todo.pop()
    is_lib = os.path.dirname(copy) == frameworks
    prefix = "@loader_path/" if is_lib else "@executable_path/../Frameworks/"
    change = []
    for dep in deps(origin):
        if is_lib and os.path.basename(dep) == os.path.basename(copy) and dep == deps(origin)[0]:
            continue            # a library lists its own name first
        src = locate(dep, origin)
        name = os.path.basename(src)
        if taken.get(name, src) != src:
            sys.exit(f"bundle_libs: two libraries are called {name}: {src}, {taken[name]}")
        if name not in taken:
            taken[name] = src
            dst = os.path.join(frameworks, name)
            shutil.copyfile(src, dst)
            os.chmod(dst, 0o755)
            todo.append((dst, src))
        change += ["-change", dep, prefix + name]
    if is_lib:
        change += ["-id", "@rpath/" + os.path.basename(copy)]
    for r in dict.fromkeys(rpaths(copy)):
        change += ["-delete_rpath", r]
    if change:
        subprocess.run(["install_name_tool", *change, copy], check=True, stderr=subprocess.DEVNULL)

bad = []
for f in programs + [os.path.join(frameworks, n) for n in taken]:
    bad += [f"{f}: {d}" for d in deps(f) if not d.startswith("@")]
if bad:
    sys.exit("bundle_libs: still outside the app:\n" + "\n".join(bad))
size = sum(os.path.getsize(os.path.join(frameworks, n)) for n in taken) / 1e6
print(f"bundled {len(taken)} libraries ({size:.0f} MB)")
