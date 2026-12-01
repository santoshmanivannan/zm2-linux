#!/bin/sh
for i in $(seq 1 900); do
  echo $(date +%H:%M:%S) $(cat /run/zm2/dsp-stats 2>/dev/null) src=$(head -1 /proc/asound/Loopback/pcm0p/sub0/status | cut -c1-12) dac=$(sed -n "s/^state: //p" /proc/asound/card0/pcm0p/sub0/status) helper=$(pidof dsee-helper) vol=$(amixer -c0 cget name="master volume" | sed -n "s/.*: values=//p") >> /root/listen.log
  sleep 1
done
