#!/bin/sh
# 10 s snapshot of how often the audio cores get interrupted
a=$(grep -E "arch_timer|IPI0|IPI1" /proc/interrupts | awk "{print \$4, \$5}"); c1=$(grep ctxt /proc/stat | cut -d" " -f2)
s2=$(grep -E "^(cpu2|cpu3) " /proc/stat)
sleep 10
b=$(grep -E "arch_timer|IPI0|IPI1" /proc/interrupts | awk "{print \$4, \$5}")
echo "$a" > /tmp/m1; echo "$b" > /tmp/m2
paste /tmp/m1 /tmp/m2 | awk "BEGIN{split(\"timer_tick resched_ipi call_ipi\",n,\" \")} {printf \"%s: cpu2 %d/s cpu3 %d/s\n\", n[NR], (\$3-\$1)/10, (\$4-\$2)/10}"
grep -o "dsee_max_ms=[0-9.]*" /run/zm2/dsp-stats; for n in zm2-dsp dsee-helper; do p=$(pidof $n); [ -n "$p" ] && echo $n $(grep -E "nonvoluntary" /proc/$p/status) $(chrt -p $p | head -1 | sed "s/.*: //"); done
