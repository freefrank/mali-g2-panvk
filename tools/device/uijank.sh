#!/system/bin/sh
# UI smoothness next to a running game: pulls the notification shade down and up <cycles> times
# (2 s each) and records SystemUI's frame statistics for that period.
# usage: su -c sh uijank.sh <label> [cycles]     (lorbench: LOR_SAMPLE_HOOK=$R/uijank.sh)
# Output: Download/panvk-lor/<label>-ui.txt (total / janky frames, percentiles, miss counters).
# The shade is collapsed again on every exit path; nothing is captured from the screen.
export PATH=/system/bin:/system/xbin
unset LD_PRELOAD LD_LIBRARY_PATH
label=${1:?label}; n=${2:-12}
out=/storage/emulated/0/Download/panvk-lor
mkdir -p $out
trap 'cmd statusbar collapse' EXIT
trap 'exit 1' INT TERM HUP
dumpsys gfxinfo com.android.systemui reset > /dev/null 2>&1
i=0
while [ $i -lt $n ]; do
  cmd statusbar expand-notifications; sleep 1
  cmd statusbar collapse; sleep 1
  i=$((i + 1))
done
dumpsys gfxinfo com.android.systemui |
  grep -E 'Total frames rendered|Janky frames|percentile|Number (Missed Vsync|Slow UI thread|Frame deadline missed)' > $out/$label-ui.txt
echo "cycles=$n" >> $out/$label-ui.txt
