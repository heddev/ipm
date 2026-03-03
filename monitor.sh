#!/bin/bash

while true
do 
# (for i in `ps ax | grep ipm_test | grep -v grep | awk '{print $1}'`; do cat /proc/$i/maps | grep 'dev/shm' | awk '{print $1 " " $6}'; done) | sort | uniq -c
(for i in `ps ax | grep ipm_test | grep -v grep | awk '{print $1}'`; do echo $i && ps -o min_flt,maj_flt $i; done)
sleep 5
done

