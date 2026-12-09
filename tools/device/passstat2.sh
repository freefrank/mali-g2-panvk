#!/system/bin/sh
# Pair each "pass" diag line with its "endpass" line; per pass kind (area, ops, formats):
# passes, draws/pass, verts/pass, fragment shaders (bytes:regs).
F=${1:?log}
sed 's/^PANVK_G2_V1 [^ ]* [^ ]* [^ ]* //' $F | grep -a '^pass \|^endpass ' | awk '
  /^pass / { k = $0; sub(/^pass /, "", k); sub(/ flags=[^ ]*/, "", k); cur = k; next }
  /^endpass / && cur != "" {
    n[cur]++; split($0, f, " ");
    for (i in f) { split(f[i], kv, "="); if (kv[1] == "draws") d[cur] += kv[2]; if (kv[1] == "verts") v[cur] += kv[2]; if (kv[1] == "fs") fs[cur, kv[2]]++ }
    if (!(cur in ex)) { ex[cur] = 1 }
    cur = "" }
  END { for (k in n) { printf "%6d draws/p=%.1f verts/p=%.0f %s\n", n[k], d[k] / n[k], v[k] / n[k], k;
          for (kk in fs) { split(kk, p, SUBSEP); if (p[1] == k) printf "          fs %s x%d\n", p[2], fs[kk] } } }' | sort -rn
