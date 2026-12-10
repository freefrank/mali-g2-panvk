#!/system/bin/sh
# Stop a running LOR benchmark chain: the chain, lorbench, the frequency pin; stop LOR, clear the
# test properties and restore the GPU/DDR frequency limits and LOR's driver preference from the
# state file lorbench saved ($R/lorbench.state; without it only the GPU core limits, to fixed
# values). usage: su -c sh lorstop.sh
R=/data/local/tmp/mali-g2; ST=$R/lorbench.state; BAK=$R/lor-gpu_driver.xml.bak
P=io.github.freefrank.lostodyssey; GP=/data/data/$P/shared_prefs/gpu_driver.xml
D=/sys/class/devfreq/gpufreq_core; TD=/sys/class/devfreq/gpufreq_top; DD=/sys/class/devfreq/ddr_devfreq
# Read the state before killing lorbench: its own cleanup removes the file.
omin=; omax=; tmin=; tmax=; dmin=; tpin_on=; props=
[ -s $ST ] && . $ST
for p in $(ps -A -o PID,ARGS | grep -E '^ *[0-9]+ sh [^ ]*(chain-lor|lorbench|pinfreq)' | awk '{print $1}'); do kill $p; done
sleep 1
am force-stop $P
for p in debug.mesa.panvk.g2.ird debug.mesa.panvk.g2.inv.by.stage $props; do setprop $p ""; done
[ -s $BAK ] && { cat $BAK > $GP; rm -f $BAK; }
echo ${omax:-1593600000} > $D/max_freq; echo ${omin:-119370000} > $D/min_freq
[ -n "$tpin_on" ] && { echo $tmax > $TD/max_freq; echo $tmin > $TD/min_freq; }
[ -n "$dmin" ] && echo $dmin > $DD/min_freq
rm -f $ST
ps -A -o PID,ARGS | grep -E '^ *[0-9]+ sh [^ ]*(chain-lor|lorbench|pinfreq)'
echo "stopped min=$(cat $D/min_freq) max=$(cat $D/max_freq)"
