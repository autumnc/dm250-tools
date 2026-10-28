#!/bin/sh
# clearwarp.sh -- drop the two U-Boot warp gates so the next POWER is an
# ordinary boot.  Same two writes as nowarp.sh, minus the shutdown, so it can
# be run by hand from a recovery boot when the board will not come up.
#
#   0x20000  W5BF     bootflag, 1 KB block   57354246 = armed
#   0x1f000  WARPCLD  cold-restore discriminator, 8 bytes
#
# DO NOT add p5+0x0 (W5HD) to this script.  Zeroing it does clear a stuck
# board, but it also kills warp for good: hibernate then fails with
# "Can't find hibernation driver." + "Warp!! error -5" and the bootflag is
# never armed, so every POWER is a cold boot and the lid timer can only keep
# the board awake until the battery dies.  Restoring it means copying 4 bytes
# from org_warp (/dev/mmcblk0p19) -- see WARP.md section 7.

DEV=/dev/mmcblk0p5

if [ ! -b "$DEV" ]; then
    echo "clearwarp: $DEV missing" >&2
    exit 1
fi

hex() { dd if=$DEV bs=1 skip=$1 count=$2 2>/dev/null | od -An -tx1 | tr -d ' \n'; }

# Informational only -- a broken W5HD means warp is already dead and clearing
# the gates will not bring it back.
if [ "$(hex 0 4)" != "57354844" ]; then
    echo "clearwarp: W5HD magic is not 57354844 -- warp is broken;" >&2
    echo "clearwarp: gates are cleared below, but restore W5HD from p19 too." >&2
fi
echo "before: W5BF=$(hex $((0x20000)) 4) WARPCLD=$(hex $((0x1f000)) 8)"

dd if=/dev/zero of=$DEV bs=1024 seek=128 count=1 conv=notrunc 2>/dev/null
dd if=/dev/zero of=$DEV bs=1 seek=$((0x1f000)) count=8 conv=notrunc 2>/dev/null
sync

echo "after:  W5BF=$(hex $((0x20000)) 4) WARPCLD=$(hex $((0x1f000)) 8)"
