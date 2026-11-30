"""Extract the GLES shaders from renderer/gl_gles3_backend.c and compile them with glslc from the NDK shader-tools.

A syntax/semantics check only (as GLSL ES 3.10, a superset of the 3.00 the backend uses): it does not run them on a GPU.
Usage: python tools/check_shaders.py   (exit code 1 if a shader does not compile)
"""
import ast
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts"))
import toolchain  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def find_glslc() -> str:
    """glslc from the NDK that scripts/toolchain.py finds."""
    ndk = toolchain.find_ndk() if hasattr(toolchain, "find_ndk") else None
    candidates = []
    if ndk:
        candidates.append(os.path.join(str(ndk), "shader-tools", "windows-x86_64", "glslc.exe"))
        candidates.append(os.path.join(str(ndk), "shader-tools", "linux-x86_64", "glslc"))
    sdk = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT") or os.path.join(os.environ.get("LOCALAPPDATA", ""), "Android", "Sdk")
    ndk_root = os.path.join(sdk, "ndk")
    if os.path.isdir(ndk_root):
        for v in sorted(os.listdir(ndk_root), reverse=True):
            candidates.append(os.path.join(ndk_root, v, "shader-tools", "windows-x86_64", "glslc.exe"))
            candidates.append(os.path.join(ndk_root, v, "shader-tools", "linux-x86_64", "glslc"))
    for c in candidates:
        if os.path.isfile(c):
            return c
    raise SystemExit("glslc not found (Android NDK shader-tools)")


def main() -> int:
    src = open(os.path.join(ROOT, "renderer", "gl_gles3_backend.c"), encoding="utf-8").read()
    glslc = find_glslc()
    out_dir = tempfile.mkdtemp(prefix="h2ae_shaders_")
    failed = False
    for name, stage in (("k_vs", "vert"), ("k_fs", "frag"), ("k_post_vs", "vert"), ("k_post_fs", "frag")):
        m = re.search(r"static const char \*" + name + r" =\s*\n(.*?);\s*\n", src, re.S)
        if not m:
            print(name, "NOT FOUND"); failed = True; continue
        lits = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))
        text = "".join(ast.literal_eval('"' + lit + '"') for lit in lits)
        path = os.path.join(out_dir, name + "." + stage)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text.replace("#version 300 es", "#version 310 es"))   # glslc needs 310 for SPIR-V; 310 is a superset of 300
        r = subprocess.run([glslc, "-fshader-stage=" + stage, "--target-env=opengl", "-fauto-map-locations",
                            "-fauto-bind-uniforms", "-o", os.devnull, path], capture_output=True, text=True)
        print(name, "OK" if r.returncode == 0 else "ERRORS", (r.stdout + r.stderr).strip()[:1500])
        failed |= r.returncode != 0
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
