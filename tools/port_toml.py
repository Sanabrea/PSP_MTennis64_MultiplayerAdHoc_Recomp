"""Write the N64Recomp config the port uses: MarioTennisRecomp's mt.us.toml as upstream has it (its
paths made absolute, since the copy lives elsewhere) followed by the port's own hooks.

    python3 -I tools/port_toml.py UPSTREAM_TOML PORT_HOOKS_TOML OUT_TOML
"""
import os
import re
import sys

up, hooks, out = sys.argv[1:4]
base = os.path.dirname(os.path.abspath(up))
text = open(up).read()
n = 0
for key in ('output_func_path', 'symbols_file_path', 'rom_file_path'):
    text, k = re.subn(r'^(%s\s*=\s*)"([^"/][^"]*)"' % key,
                      lambda m: '%s"%s"' % (m.group(1), os.path.join(base, m.group(2))), text, flags=re.M)
    n += k
if n != 3:
    sys.exit('port_toml.py: expected the 3 input paths in %s, found %d' % (up, n))
os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
with open(out, 'w') as f:
    f.write(text.rstrip('\n') + '\n\n# ---- the port\'s own hooks (%s) ----\n' % os.path.relpath(hooks, os.path.dirname(os.path.abspath(out))))
    f.write(open(hooks).read())
