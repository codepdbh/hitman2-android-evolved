"""Extract the GLES shaders from the backend's C string literals and check them with glslc (NDK shader-tools)."""
import ast, os, re, subprocess
src = open(r'C:\Users\Sistemas\Documents\H2-AndroidEvolved\renderer\gl_gles3_backend.c', encoding='utf-8').read()
D = os.path.dirname(os.path.abspath(__file__))
glslc = os.path.join(os.environ['LOCALAPPDATA'], r'Android\Sdk\ndk\29.0.14206865\shader-tools\windows-x86_64\glslc.exe')
for name, stage in (('k_vs', 'vert'), ('k_fs', 'frag'), ('k_post_vs', 'vert'), ('k_post_fs', 'frag')):
    m = re.search(r'static const char \*' + name + r' =\s*\n(.*?);\s*\n', src, re.S)
    lits = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))
    text = ''.join(ast.literal_eval('"' + l + '"') for l in lits)
    path = os.path.join(D, name + '.' + stage)
    open(path, 'w', encoding='utf-8').write(text.replace('#version 300 es', '#version 310 es'))   # glslc needs 310 for SPIR-V; 310 is a superset of 300
    r = subprocess.run([glslc, '-fshader-stage=' + stage, '--target-env=opengl', '-fauto-map-locations', '-fauto-bind-uniforms',
                        '-o', os.devnull, path], capture_output=True, text=True)
    print(name, 'OK' if r.returncode == 0 else 'ERRORS', (r.stdout + r.stderr).strip()[:1500])
