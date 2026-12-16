"""Weekly: read the printer reports and add well-agreed printers to the bridge's known list.

A printer is added when at least MIN_REPORTS people said the same language and nobody said the other one.
Printers already in KNOWN_PRINTERS are left alone (a conflicting report is only listed in the summary).
Prints a summary for the pull request to stdout. Usage: python3 add-printers.py <printers.json> <btl-printer.ino>
"""
import json, re, sys

MIN_REPORTS = 2
data = json.load(open(sys.argv[1]))
ino_path = sys.argv[2]
ino = open(ino_path, encoding='utf-8').read()

start = ino.index('static const KnownPrinter KNOWN_PRINTERS[] = {')
end = ino.index('};', start)
table = ino[start:end]
known = {(int(v, 16), int(p, 16)): lang for v, p, lang in re.findall(r'\{0x([0-9A-Fa-f]{4}),\s*0x([0-9A-Fa-f]{4}),\s*"(\w+)"', table)}

added, conflicts = [], []
for p in data.get('printers', []):
    vid, pid = int(p['vid'], 16), int(p['pid'], 16)
    zpl, tspl = int(p.get('zpl', 0)), int(p.get('tspl', 0))
    names = sorted((p.get('names') or {}).items(), key=lambda kv: -kv[1])
    name = re.sub(r'[^A-Za-z0-9 .\-_/()+]', '', names[0][0] if names else '')[:40] or f'USB {vid:04X}:{pid:04X}'
    if (vid, pid) in known:
        other = tspl if known[(vid, pid)] == 'zpl' else zpl
        if other:
            conflicts.append(f'- {name} ({vid:04X}:{pid:04X}): known as {known[(vid, pid)].upper()}, but {other} report(s) said otherwise')
        continue
    if zpl >= MIN_REPORTS and tspl == 0: lang, n = 'zpl', zpl
    elif tspl >= MIN_REPORTS and zpl == 0: lang, n = 'tspl', tspl
    else: continue
    added.append((vid, pid, lang, name, n))

if added:
    lines = ''.join(f'  {{0x{v:04X}, 0x{p:04X}, "{l}", "{n}"}},   // {c} report(s)\n' for v, p, l, n, c in added)
    ino = ino[:end] + lines + ino[end:]
    open(ino_path, 'w', encoding='utf-8').write(ino)

print('Printers people reported with the share button on the bridge page.\n')
if added:
    print('**Added** (the bridge will pick their language by itself):')
    for v, p, l, n, c in added: print(f'- {n} ({v:04X}:{p:04X}): {l.upper()}, {c} matching report(s)')
if conflicts:
    print('\n**Please check** (reports disagree with the known list; not changed):')
    print('\n'.join(conflicts))
open('reports-changed.txt', 'w').write('yes' if added else ('conflicts' if conflicts else 'no'))
