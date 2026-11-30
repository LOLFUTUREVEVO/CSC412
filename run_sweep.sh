#!/bin/bash
# Throughput vs loss sweep. 
# Writes to results.csv (with logs, and key lines)
# Usage: ./run_sweep.sh [file] [reps] [block] [M] [timeout_ms] [loss list...]
# Example: ./run_sweep.sh big_file.bin 3 1024 500 50 0 1 2 5 10 20 30 40
FILE=${1:-big_file.bin}; REPS=${2:-3}; BLOCK=${3:-1024}; M=${4:-500}; TO=${5:-50}
shift 5 2>/dev/null
LOSSES=${@:-0 1 2 5 10 15 20 30 40}
OUT=results.csv
mkdir -p logs
DIR=$(cd "$(dirname "$0")" && pwd)
[ -f "$FILE" ] || head -c 12582912 /dev/urandom > "$FILE" # 12 MB test file if none given
echo "loss_cfg,rep,time_ms,mbps,data_pkts,retx_pkts,is_over_pkts,timeouts,sender_arrived,sender_dropped,recv_arrived,recv_dropped,measured_loss_pct,correct" > $OUT
for L in $LOSSES; do
  for R in $(seq 1 $REPS); do
    rm -f recv_$(basename $FILE)
    $DIR/bpcp -t RECEIVER -l $L -m $M > logs/recv_${L}_${R}.log 2>&1 &
    RP=$!
    sleep 0.3
    $DIR/bpcp -t SENDER -f $FILE -s $BLOCK -m $M -l $L -to $TO > logs/send_${L}_${R}.log 2>&1
    wait $RP
    if cmp -s $FILE recv_$(basename $FILE); then OK=yes; else OK=NO; fi
    T=$(grep -o 'Time: [0-9.]*' logs/send_${L}_${R}.log | awk '{print $2}')
    MB=$(grep -o 'Throughput: [0-9.]*' logs/send_${L}_${R}.log | awk '{print $2}')
    DP=$(grep -o 'DATA_PKTs sent: [0-9]*' logs/send_${L}_${R}.log | awk '{print $3}')
    RX=$(grep -o 'retransmitted: [0-9]*)' logs/send_${L}_${R}.log | tr -dc 0-9)
    IO=$(grep -o 'IS_BLAST_OVER sent: [0-9]*' logs/send_${L}_${R}.log | awk '{print $3}')
    TM=$(grep -o 'timeouts: [0-9]*' logs/send_${L}_${R}.log | awk '{print $2}')
    SS=$(grep 'Sender garbler' logs/send_${L}_${R}.log | awk '{print $3}'); SD=$(grep 'Sender garbler' logs/send_${L}_${R}.log | awk '{print $6}')
    RS=$(grep 'Receiver garbler' logs/recv_${L}_${R}.log | awk '{print $3}'); RD=$(grep 'Receiver garbler' logs/recv_${L}_${R}.log | awk '{print $6}')
    ML=$(awk -v a=${SS:-0} -v b=${SD:-0} -v c=${RS:-0} -v d=${RD:-0} 'BEGIN{t=a+c; printf "%.2f", t?100*(b+d)/t:0}')
    echo "loss $L% run $R : $([ $OK = yes ] && echo 'PASS (file identical)' || echo 'FAIL (file differs)')"
    grep -h -E "Phase 2 Receiver finished|Receiver garbler|Disk writer thread finished" logs/recv_${L}_${R}.log
    grep -h -E "Throughput|Sender garbler" logs/send_${L}_${R}.log
    echo "$L,$R,${T:-0},${MB:-0},${DP:-0},${RX:-0},${IO:-0},${TM:-0},${SS:-0},${SD:-0},${RS:-0},${RD:-0},$ML,$OK" >> $OUT
  done
done