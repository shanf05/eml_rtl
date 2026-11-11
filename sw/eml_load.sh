#!/bin/sh
# -----------------------------------------------------------------------------
# eml_load.sh - load an EML bitstream from Linux and smoke-test it (BusyBox sh)
#
# For the 2012 ZedBoard demo Linux (kernel with xdevcfg driver, busybox devmem).
#   1. copy eml_zynq.bit.bin (make bitbin on the PC) + this script to the board (FTP)
#   2. sh eml_load.sh /tmp/eml_zynq.bit.bin
# The script refuses to touch 0x43C0_0000 unless the FPGA reports prog_done = 1
# (a read from an unconfigured AXI address can hang the whole board).
# Note: the demo FSBL runs FCLK0 at 100 MHz (not 200 MHz) -> half throughput.
# -----------------------------------------------------------------------------
BIN=$1
B=0x43C00000
P=/sys/bus/platform/devices/f8007000.devcfg

[ -n "$BIN" ] && [ -f "$BIN" ] || { echo "usage: sh eml_load.sh <eml_zynq.bit.bin>"; exit 1; }
[ -c /dev/xdevcfg ] || mknod /dev/xdevcfg c 259 0

echo "== loading $BIN"
cat "$BIN" > /dev/xdevcfg || { echo "ERROR: write to /dev/xdevcfg failed"; exit 1; }
DONE=$(cat $P/prog_done)
if [ "$DONE" != "1" ]; then
    echo "ERROR: prog_done = $DONE -> FPGA not configured, not touching $B"
    exit 1
fi
LS=$(devmem 0xF8000900)
echo "   prog_done = 1, level shifters = $LS"
if [ "$LS" != "0x0000000F" ]; then
    echo "   enabling PS-PL level shifters"
    devmem 0xF8000900 32 0xF
fi

w() { devmem $(($B + $1)) 32 $2; }
r() { devmem $(($B + $1)); }
check() {   # check <name> <value> <expected>
    if [ "$2" = "$3" ]; then echo "   ok    $1 = $2"; else echo "   FAIL  $1 = $2 (expected $3)"; FAILS=$((FAILS + 1)); fi
}
FAILS=0

ID=$(r 0x00)
case "$ID" in
0x454D4C01)
    echo "== eml_axi (stream design), PARAMS = $(r 0x04)"
    w 0x20 0x000302CF                     # config x - y, low word first
    w 0x24 0x00000040                     # last word activates it
    check "CFG0" "$(r 0x20)" 0x000302CF
    check "CFG1" "$(r 0x24)" 0x00000040
    check "STATUS (idle, ready)" "$(r 0x0C)" 0x00010000
    echo "   (data path needs the AXI DMA -> bare-metal sw/eml_demo.c or a Linux DMA driver)"
    ;;
0x454D5301)
    echo "== eml_search (SR engine), PARAMS = $(r 0x04)"
    w 0x08 2                              # soft reset
    w 0x10 4; w 0x14 2; w 0x18 16; w 0x1C 0
    w 0x20 0                              # dataset: t = x - y
    w 0x24 0x40400000; w 0x28 0x3F800000; w 0x2C 0x40000000    #  3.0 - 1.0  =  2.0
    w 0x24 0x40200000; w 0x28 0x3F000000; w 0x2C 0x40000000    #  2.5 - 0.5  =  2.0
    w 0x24 0x3FC00000; w 0x28 0x40800000; w 0x2C 0xC0200000    #  1.5 - 4.0  = -2.5
    w 0x24 0x3F400000; w 0x28 0x3E800000; w 0x2C 0x3F000000    # 0.75 - 0.25 =  0.5
    w 0x30 0                              # candidates
    w 0x34 0x000302CF; w 0x38 0x00000040  # 0: EML[EML[1,EML[EML[1,x],1]],EML[y,1]] = x - y
    w 0x34 0x0000000D; w 0x38 0x00000000  # 1: some other tree
    w 0x08 1                              # start
    n=0
    while [ $(( $(r 0x0C) & 2 )) -eq 0 ]; do n=$((n + 1)); [ $n -gt 1000 ] && { echo "ERROR: no done"; exit 1; }; done
    echo "   done after $(($(r 0x54))) cycles"
    w 0x3C 0
    check "cand 0 HITS" "$(r 0x40)" 0x00000004
    check "cand 0 QSUM" "$(r 0x44)" 0x00000060
    w 0x3C 1
    check "cand 1 HITS" "$(r 0x40)" 0x00000000
    check "cand 1 QSUM" "$(r 0x44)" 0x00000000
    check "BEST_IDX"  "$(r 0x48)" 0x00000000
    check "BEST_QSUM" "$(r 0x4C)" 0x00000060
    check "BEST_HITS" "$(r 0x50)" 0x00000004
    ;;
*)
    echo "ERROR: unknown ID $ID at $B"
    exit 1
    ;;
esac

if [ $FAILS -eq 0 ]; then echo "== SMOKE TEST PASSED"; else echo "== SMOKE TEST FAILED ($FAILS)"; exit 1; fi
