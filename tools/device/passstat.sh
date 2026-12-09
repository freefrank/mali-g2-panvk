#!/system/bin/sh
F=${1:-/storage/emulated/0/mali-g2-sync/lorcnt/lor-pass34.log}
echo "== line types"
sed 's/^PANVK_G2_V1 [^ ]* [^ ]* [^ ]* //' $F | awk '{print $1}' | sort | uniq -c | sort -rn | head -15
echo "== pass time span, count"
grep -a ' pass ' $F | sed 's/.* t=\([0-9.]*\) .*/\1/' | awk 'NR==1{a=$1} {b=$1; n++} END {print a, b, b-a, n}'
echo "== pass kinds: count tiles16 key"
grep -a ' pass ' $F | sed 's/^PANVK_G2_V1 [^ ]* [^ ]* [^ ]* pass //' | awk '{
  split($1, wh, "[x+]"); w = wh[1]; h = wh[2]; t = int((w + 15) / 16) * int((h + 15) / 16);
  k = $0; sub(/ flags=.*/, "", k); n[k]++; tt[k] = t; tot += t; np++ }
  END { for (k in n) printf "%6d %7d %s\n", n[k], tt[k], k; printf "total passes %d tiles %d\n", np, tot }' | sort -rn | head -40
