import pathlib, sys
p = pathlib.Path(sys.argv[1])
s = p.read_text(encoding="utf-8", errors="replace")
pairs = [
  ("        flags = fri->Flags;", "        flags = *(PULONG)fri;"),
  ("        flags = fli->Flags;", "        flags = *(PULONG)fli;"),
]
n = 0
for old, new in pairs:
    if old in s:
        s = s.replace(old, new); n += 1
p.write_text(s, encoding="utf-8")
print("patched lines:", n)
