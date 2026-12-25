"""Check relative links and #anchors in the project's Markdown files (GitHub heading slugs).
usage: python tools/docs/check_links.py [--fix-anchors]
--fix-anchors: a same-file #anchor that only exists in another file of the same folder is
rewritten to point at that file (used when a document is split). tools/docs/archive/ is
skipped: its links are kept as they were when archived."""
import re, sys, subprocess
from pathlib import Path

root = Path(__file__).resolve().parents[2]
files = [root / p for p in subprocess.run(['git', 'ls-files', '*.md'], cwd=root, capture_output=True,
         text=True).stdout.split() if not p.startswith(('driver/', 'references/', 'tools/docs/archive/'))]
files += [p for p in (root / 'tools/docs').glob('*.md') if p not in files]

def slugs(path):
    out, seen, fence = set(), {}, False
    for line in path.read_text(encoding='utf-8').splitlines():
        if line.startswith('```'):
            fence = not fence
        if fence:
            continue
        anchor = re.fullmatch(r"""\s*<a\s+(?:id|name)=(["'])([^"']+)\1></a>\s*""", line)
        if anchor:
            out.add(anchor[2])
        if not line.startswith('#'):
            continue
        t = line.lstrip('#').strip().lower()
        t = re.sub(r'[^\w\- ]', '', t).replace(' ', '-')
        n = seen.get(t, 0); seen[t] = n + 1
        out.add(t if n == 0 else f'{t}-{n}')
    return out

cache = {}
def S(p):
    if p not in cache: cache[p] = slugs(p)
    return cache[p]

link = re.compile(r'\]\(([^)\s]+)\)')
fix = '--fix-anchors' in sys.argv
bad = 0
for f in files:
    text = f.read_text(encoding='utf-8')
    new = text
    for m in link.finditer(text):
        t = m.group(1)
        if re.match(r'[a-z]+:', t) or t.startswith('<'):
            continue
        path, _, anchor = t.partition('#')
        target = (f.parent / path).resolve() if path else f
        if not target.exists():
            print(f'{f.relative_to(root)}: missing file {t}'); bad += 1; continue
        if anchor and target.suffix == '.md' and anchor not in S(target):
            others = [g for g in f.parent.glob('*.md') if anchor in S(g)] if not path else []
            if fix and len(others) == 1:
                new = new.replace(f']({t})', f']({others[0].name}#{anchor})')
                continue
            print(f'{f.relative_to(root)}: missing anchor {t}'); bad += 1
    if new != text:
        f.write_text(new, encoding='utf-8', newline='')
        cache.clear()
print('problems', bad)
