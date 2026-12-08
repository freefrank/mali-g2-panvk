#!/system/bin/sh
# Stop a running LOR benchmark chain: the chain, lorbench, the frequency pin; stop LOR, clear the
# test properties and restore the GPU frequency limits. usage: su -c sh lorstop.sh
for p in $(ps -A -o PID,ARGS | grep -E '^ *[0-9]+ sh [^ ]*(chain-lor|lorbench|pinfreq)' | awk '{print $1}'); do kill $p; done
sleep 1
am force-stop io.github.freefrank.lostodyssey
for p in debug.mesa.panvk.g2.ird debug.mesa.panvk.g2.inv.by.stage; do setprop $p ""; done
D=/sys/class/devfreq/gpufreq_core
echo 1593600000 > $D/max_freq; echo 119370000 > $D/min_freq
ps -A -o PID,ARGS | grep -E '^ *[0-9]+ sh [^ ]*(chain-lor|lorbench|pinfreq)'
echo "stopped min=$(cat $D/min_freq) max=$(cat $D/max_freq)"
