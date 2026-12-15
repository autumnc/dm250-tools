#!/bin/sh
# coldwarp.sh -- Lineo Warp!! cold warp on demand.
#
# A cold warp is a plain save (the only path on which the blob arms the W5BF
# bootflag at p5+0x20000) followed by cutting the power.  Both halves matter:
# keepbf must be set for the save so the bootflag survives it, and the cut
# below is what lets U-Boot take over on the next POWER press.
#
# The cut is a direct PMIC DEVCTRL bit0 write over /dev/i2c-0, NOT
# reboot(RB_POWER_OFF): rk818_device_shutdown() retries that write ten times
# and then parks the CPU in while(1) wfi() whatever happened, so a failed write
# leaves the board powered and frozen with no way back (2026-10-29: 13 h, ~5 Ah
# drained, panel lit).  The userspace path returns on failure, which is what
# lets this script clear the bootflag and hand the session back instead.
#
# The session that comes back is NOT this one continuing -- U-Boot rewinds DRAM
# to the save instant, so this script is replayed from the `echo disk` return.
# That is why the poweroff is guarded by a flash read: only the live side still
# has W5BF armed, and only the live side may power off.  Get that backwards and
# the board powers off again the moment it restores, forever.
#
# Refused on AC: a soft power-off on AC auto-reboots after ~60s, so the board
# would come straight back up instead of staying off.
#
# Everything this script prints goes to tmpfs.  Between the save and the
# poweroff nothing may touch ext4: the live session's newer metadata would be
# flushed by the shutdown umount while the restored kernel resumes with the
# ext4 view it had at the save instant, and the two disagreeing corrupts the
# filesystem.

exec >>/tmp/coldwarp.log 2>&1
echo "=== coldwarp $(date) pid=$$ ac=$(cat /sys/class/power_supply/ac/online 2>&1) ==="

# One cold warp at a time -- F12 and the lid timer share this script.
if [ -e /run/coldwarp.lock ]; then
    echo "REFUSED: already running (lock present)"
    exit 1
fi
: > /run/coldwarp.lock

ac=$(cat /sys/class/power_supply/ac/online 2>/dev/null)
if [ "$ac" != "0" ]; then
    echo "REFUSED: ac/online=$ac -- cold warp is forbidden on external power"
    rm -f /run/coldwarp.lock
    exit 1
fi

# #77: a lit panel hangs hibernate().  The lid path arrives here already
# blanked (lidscreen did it); the F12 path does not, so blank unconditionally.
# No unblank on this (live) side: the blob carries "panel off", and the replay
# branch below lights it again once the restore is over.
echo 1 > /sys/class/graphics/fb0/blank
sleep 3

# Quiesce wifi.  Two separate reasons, both measured:
#  - hibernate() needs the mmc2 SDIO device to freeze, and bcmdhd will not let
#    it: the dongle holds a wakelock and the freeze request is refused, so
#    `echo disk` aborts with -EBUSY.  Unbinding the driver before the save is
#    what took hot warp from 87.5% to 8/8 (#56/#57).  wpa_supplicant is killed
#    first because it keeps the interface busy and races the unbind.
#  - dhcpcd is an ext4 writer (leases + hooks).  See the file header: nothing
#    may write ext4 between the save and the poweroff.
# warpnet is parked FIRST -- it is the service that would otherwise notice the
# link disappear and reload the driver, which is the same ext4 write.
# /run is tmpfs, so the flag rides into the restored session inside the blob;
# the replay side below deletes it there and gives warpnet its job back.
touch /run/warpnet.off
sv down wpa_supplicant dhcpcd 2>/dev/null
# sv gives up after ~7s.  A wpa_supplicant that lingers past that races the
# unbind with an nl80211 P2P teardown aimed at a driver that is already gone
# (Oops + dead wifi, seen 2026-10-25).  Wait for it to really exit, then kill.
i=0
while [ $i -lt 20 ] && [ -n "$(pgrep -x wpa_supplicant)$(pgrep -x dhcpcd)" ]; do
    sleep 1
    i=$((i + 1))
done
pkill -9 -x wpa_supplicant 2>/dev/null
pkill -9 -x dhcpcd 2>/dev/null
sleep 1
# The unbind itself can wedge in dhd/sdio teardown.  Without the timeout a
# hung write blocks this script -- and lidwarp with it -- forever; bail out
# instead so the failure path can unpark warpnet.
if ! timeout 30 sh -c 'echo 0 > /sys/class/rkwifi/driver' 2>/dev/null; then
    echo "wifi unbind failed/timed out -- staying up, unparking warpnet"
    rm -f /run/warpnet.off
    rm -f /run/coldwarp.lock
    exit 1
fi
sleep 2

# Plain save (halt=0) with keepbf set by hand.  DO NOT use halt=1: the blob
# treats a halt save as a different request and does not arm W5BF at all --
# the journal then records stat=1 on every record and p5+0x20000 stays zero,
# so U-Boot sees no bootflag and the next POWER is an ordinary boot.  That is
# exactly how the first F12 test came back as a hot warp.  halt=1 only sets
# keepbf+earlydisp before the save anyway, so ask for those two directly and
# leave the blob on the path that actually writes the bootflag.
echo 1 > /proc/warp/earlydisp
echo 1 > /proc/warp/keepbf
echo 0 > /proc/warp/halt
echo 0 > /proc/warp/canceled
echo 1 > /proc/warp/compress

# Battery line for the drain check, and it has to be here -- BEFORE the save.
# The blob captures memory at the snapshot; anything written after `echo disk`
# vanishes when the image is restored (proven 2026-10-29: the live side's
# post-save lines never appear in the restored copy of this log).  capacity can
# dip on the restore side with no real drain (rk818 sleep_dischrg adjusts the
# display for the off period), so the coulomb count is the honest number: the
# restore-side audit logs cap next to the pcap the driver stored at this
# poweroff, plus dt (RTC off seconds) on the resume line.
echo "pre-off battery: capacity=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)%" \
     "v=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)" \
     "i=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)" \
     "status=$(cat /sys/class/power_supply/battery/status 2>/dev/null)"

sync

# Mark the ext4 filesystems for a full check on the next normal boot.  A cold
# warp cuts power with them mounted rw, so if anything writes after the
# snapshot the disk ends up ahead of the restored kernel's cached view;
# e2fsck -p would otherwise skip a superblock still marked clean and never see
# the damage.  tune2fs accepts -E force_fsck on an rw mount, and the sync done
# after `echo disk` flushes it to eMMC before the cut.  The periodic tune2fs
# -c/-i in initramfs is the fallback for the restore -> clean-reboot path,
# where the final unmount clears this flag.
for fs in /dev/mmcblk0p7 /dev/mmcblk0p8 /dev/mmcblk0p25; do
    tune2fs -E force_fsck "$fs" || echo "force_fsck failed on $fs"
done

echo "saving ..."
echo disk > /sys/power/state
rc=$?
echo "save returned rc=$rc uptime=$(cut -d. -f1 /proc/uptime)"

# A failed save must not power off: the session is still live, so cutting the
# power would lose it outright and leave warpnet parked with no way back in.
if [ "$rc" != "0" ]; then
    echo "save failed -- staying up, unparking warpnet"
    # The blob may have armed W5BF before the failure.  Left behind, the next
    # POWER is a cold restore of a half-written image -- the "won't boot"
    # state.  Drop the two U-Boot gates exactly like nowarp.sh, but leave
    # W5HD at p5+0 alone: clearing that kills warp until it is restored.
    dd if=/dev/zero of=/dev/mmcblk0p5 bs=1024 seek=128 count=1 conv=notrunc 2>/dev/null
    dd if=/dev/zero of=/dev/mmcblk0p5 bs=1 seek=126976 count=8 conv=notrunc 2>/dev/null
    sync
    rm -f /run/warpnet.off
    rm -f /run/coldwarp.lock
    exit 1
fi

# ---- replay guard --------------------------------------------------------
# Live side: W5BF is still armed, so powering off hands the image to U-Boot.
# Restored side: U-Boot consumed it and the kernel disarmed it, so this run is
# the replay -- leave the power alone and let the session carry on.
bf=$(dd if=/dev/mmcblk0p5 bs=1 skip=$((0x20000)) count=4 2>/dev/null \
     | od -An -tx1 | tr -d ' \n')
echo "post-save bootflag=$bf"

if [ "$bf" = "57354246" ]; then
    echo "live side -> cutting power (U-Boot cold-restores on the next POWER)"
    sync

    # The resume half of the save re-ran the display bring-up (earlydisp), so
    # the panel is lit again here.  If the cut fails, a closed lid must not
    # leave a lit screen in a bag (2026-10-29: 13 h, ~5 Ah).
    echo 1 > /sys/class/graphics/fb0/blank 2>/dev/null

    # Test knob: /run/fake_lrtc_secs holds N to make the coming restore report
    # dt as if the board had been off N seconds longer.  Off-duration is the
    # only thing that separates the rounds that freeze from the ones that do
    # not (overnight vs minutes), and waiting out a night per attempt is not a
    # test loop.  Wind the HW RTC back N for the store, then put it right: the
    # driver reads the RTC register straight as a UTC epoch, so "@epoch" is
    # exact.  One-shot -- the file is consumed here.
    fake=
    if [ -r /run/fake_lrtc_secs ]; then
        fsec=$(cat /run/fake_lrtc_secs 2>/dev/null)
        rm -f /run/fake_lrtc_secs
        case $fsec in
        ''|*[!0-9]*) echo "fake_lrtc: bad value '$fsec', ignored" ;;
        *)
            if hwclock --set --date "@$(( $(date +%s) - fsec ))" \
                    --utc --noadjfile; then
                fake=$fsec
                echo "fake_lrtc: HW RTC back ${fsec}s for the LRTC store"
            else
                echo "fake_lrtc: hwclock set failed"
            fi
            ;;
        esac
    fi

    # poweroff -f used to have rk818_rtc_shutdown record LRTC for us; the
    # direct cut below does not run device_shutdown(), so ask the RTC driver
    # itself (same store, alarm registers reused as NV).  This is PMIC state,
    # not image state, so it belongs at the cut, not before the save.  A
    # failure is harmless: an LRTC left invalid only makes the restore report
    # dt=0 and skip the display-only sleep_dischrg adjustment.
    [ -w /sys/class/rtc/rtc0/update_tc ] \
        && echo 1 > /sys/class/rtc/rtc0/update_tc 2>/dev/null

    if [ -n "$fake" ]; then
        hwclock --set --date "@$(date +%s)" --utc --noadjfile \
            && echo "fake_lrtc: HW RTC restored" \
            || echo "fake_lrtc: HW RTC restore failed"
    fi

    # Cut the power through the PMIC's DEVCTRL bit0 -- the exact register write
    # rk818_device_shutdown() makes.  Do NOT use reboot(RB_POWER_OFF) here: it
    # retries the write ten times and then sits in while(1) wfi() regardless of
    # the outcome.  That is the 2026-10-29 failure: the save's noirq phase left
    # the i2c controller timing out, the DEVCTRL writes never went out, and the
    # board stayed powered, lit and frozen for 13 h.  From userspace the
    # failure is visible and we can give the session back.
    #
    # /proc/wdt is armed by /etc/sv/wdt-arm and fed by a kernel thread every
    # 500 ms (28 s period, see kernel/rk312x_wdt.c).  Feeding is stopped around
    # each attempt so a hung i2c transfer resets the board -- W5BF is still
    # armed, so U-Boot brings the session straight back -- instead of freezing.
    PET=/sys/module/rk312x_wdt/parameters/petting
    echo 1 > /proc/wdt 2>/dev/null
    cut_failed=1
    n=0
    if command -v i2cset >/dev/null 2>&1; then
        while [ "$n" -lt 8 ]; do
            n=$((n + 1))
            echo 0 > "$PET" 2>/dev/null
            v=$(i2cget -f -y 0 0x1c 0x4b 2>/dev/null)
            if [ -n "$v" ]; then
                i2cset -f -y 0 0x1c 0x4b $((v | 1)) 2>/dev/null
                # A DEV_OFF that takes effect kills the board right here;
                # waking up from the sleep means the PMIC did not cut.
                sleep 1
                echo "cut $n: still alive (DEVCTRL=$(i2cget -f -y 0 0x1c 0x4b 2>&1))"
            else
                echo "cut $n: DEVCTRL unreadable"
            fi
            echo 1 > "$PET" 2>/dev/null
            sleep 1
        done
    else
        echo "i2cset missing -- falling back to poweroff -f"
        cut_failed=0
    fi

    if [ "$cut_failed" = "0" ]; then
        /usr/bin/poweroff -f
    fi

    # The PMIC would not cut.  Clear the two U-Boot gates -- the image is dead
    # now, and a W5BF left armed would cold-restore a snapshot whose session
    # has moved on -- restart the watchdog petter, unblank if the lid is open,
    # and hand the session back with wifi restored and the screen dark.
    # exit 2 tells lidwarp this was a cut failure: it must NOT escalate to an
    # ordinary poweroff, that is the same rk818 write that just failed.
    echo 1 > "$PET" 2>/dev/null
    echo "PMIC DEV_OFF failed after $n tries -- clearing U-Boot gates, staying up"
    dd if=/dev/zero of=/dev/mmcblk0p5 bs=1024 seek=128 count=1 conv=notrunc 2>/dev/null
    dd if=/dev/zero of=/dev/mmcblk0p5 bs=1 seek=126976 count=8 conv=notrunc 2>/dev/null
    sync
    rm -f /run/warpnet.off
    rm -f /run/coldwarp.lock
    lid=$(cat /sys/class/gpio/gpio20/value 2>/dev/null)
    if [ "$lid" != "0" ]; then
        echo 0 > /sys/class/graphics/fb0/blank 2>/dev/null
        sv restart fbblank 2>/dev/null
    fi
    exit 2
fi

echo "restored side -> not powering off; handing warpnet its job back"

# Panel.  The blob was written with the screen blanked (#77), and the only
# thing that unblanks fbblank is an input event -- opening the lid is not one.
# On 2026-10-28 the kernel's own cold-restore unblank did not leave a usable
# panel (logo, then black for the whole restored session), so repeat the sysfs
# unblank here as the userspace last word.  By now pinmux, clocks and the
# backlight device are all up, and this is the exact call that lit the panel in
# the cw147 bench.  If the lid is shut, leave it dark; lidscreen owns that.
lid=$(cat /sys/class/gpio/gpio20/value 2>/dev/null)

# Display registers via memdump, which mmaps /dev/mem: plain read() on /dev/mem
# cannot reach MMIO on ARM (valid_phys_addr_range only admits the RAM span).
# A clock-gated LCDC reads back ffffffff, so ffffffff means "left off", not
# garbage.  Healthy is gpio0 09000000 (b24 panel power, b27 backlight enable),
# WIN0_YRGB_MST 10000000 (framebuffer base; 0 = snow), grf150 0000034c (LVDS
# on; 0000030c = off).
disp_sample() {
    _g=$(/root/bin/memdump r 0x2007c000 1 2>/dev/null | awk 'NR==1{print $2}')
    _mst=$(/root/bin/memdump r 0x1010e020 1 2>/dev/null | awk 'NR==1{print $2}')
    _grf=$(/root/bin/memdump r 0x20008150 1 2>/dev/null | awk 'NR==1{print $2}')
    echo "[disp:$1] bl_power=$(cat /sys/class/backlight/*/bl_power 2>&1)" \
         "brightness=$(cat /sys/class/backlight/*/brightness 2>&1)"
    if [ -n "$_g" ]; then
        echo "[disp:$1] gpio0=$_g pwr(b24)=$(( (0x$_g >> 24) & 1 ))" \
             "bl_en(b27)=$(( (0x$_g >> 27) & 1 ))"
    else
        echo "[disp:$1] gpio0 unreadable (memdump missing?)"
    fi
    echo "[disp:$1] WIN0_YRGB_MST=$_mst grf150=$_grf"
}

# Persistent audit slot.  Anything after the restore is safe to put on ext4:
# the live side wrote nothing between the save and the poweroff, so this
# session's view is the authoritative one.
#
# The disp pre-unblank sample is the kernel-side datapoint: whether #142's
# warp_display_unblank() left a lit panel can only be seen BEFORE the userspace
# unblank below -- once that runs the evidence is gone.  On 10/28 the panel was
# dark for the whole restored session, so a failing pre-unblank sample is what
# that incident would look like in this log.
{
    echo "=== cold restore $(date '+%F %T') up=$(cut -d. -f1 /proc/uptime) lid=$lid"
    echo "[bat:restore] capacity=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)%" \
         "v=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)" \
         "ac=$(cat /sys/class/power_supply/ac/online 2>/dev/null)"
    # The gauge re-runs its probe path on resume, so the newest dsoc= line is
    # this restore's reading -- and its pcap= field is the coulomb count the
    # driver stored at the poweroff, i.e. the pre-off baseline.  The resume
    # line adds dt= (RTC off seconds) next to cap=.
    /usr/bin/dmesg 2>/dev/null | /bin/grep 'rk818-bat: dsoc=' | tail -1 \
        | sed 's/^/[bat:probe] /'
    /usr/bin/dmesg 2>/dev/null | /bin/grep 'rk818-bat: resume:' | tail -1 \
        | sed 's/^/[bat:resume] /'
    disp_sample pre-unblank
} >> /var/log/warp-power.log 2>/dev/null

if [ "$lid" != "0" ]; then
    echo 0 > /sys/class/graphics/fb0/blank 2>/dev/null \
        && echo "panel unblanked (lid=${lid:-unreadable})"

    # fbblank keeps its idle deadline in wall-clock time().  The restore just
    # jumped that clock forward by the entire off period, so its next wakeup
    # sees an idle of hours and blanks a panel nobody touched.  A restart
    # re-bases the deadline on the restored clock (and clears its stale
    # "already blanked" idea).  Only restart it when the panel is meant to be
    # on: on SIGTERM fbblank unblanks first, and with the lid shut that would
    # light the panel for the ~30s until lidscreen's watchdog closes it again.
    sv restart fbblank 2>/dev/null

    # 空闲关屏会在存盘前把背光写成 0(合盖等 300s 足够触发),恢复后只
    # unblank fb 面板还是黑的。按设置里的档位把背光补回去,再留个标记让
    # app 清掉它快照里那份"已熄屏"状态并重置空闲计时。
    bl_dir=$(ls -d /sys/class/backlight/* 2>/dev/null | head -n 1)
    if [ -n "$bl_dir" ] && [ -r "$bl_dir/max_brightness" ]; then
        bl_pct=$(cat /root/.pjournal-lvgl/settings/backlight 2>/dev/null)
        case $bl_pct in ''|*[!0-9]*) bl_pct=50 ;; esac
        [ "$bl_pct" -ge 1 ] || bl_pct=50
        [ "$bl_pct" -le 100 ] || bl_pct=100
        bl_max=$(cat "$bl_dir/max_brightness" 2>/dev/null)
        case $bl_max in ''|*[!0-9]*) bl_max=0 ;; esac
        if [ "$bl_max" -gt 0 ]; then
            bl_raw=$((bl_pct * bl_max / 100))
            [ "$bl_raw" -ge 1 ] || bl_raw=1
            echo "$bl_raw" > "$bl_dir/brightness" \
                && echo "backlight restored (${bl_pct}% -> raw $bl_raw/$bl_max)"
        fi
    fi
    : > /run/pjournal-screen-wake

    disp_sample post-unblank >> /var/log/warp-power.log 2>/dev/null
else
    echo "lid closed -- panel left dark; lidscreen unblanks it on open"
fi

# The wifi driver was unbound for the save, so this session comes back with no
# wlan0.  Un-parking warpnet is what re-enumerates the SDIO card and brings the
# link back (~95s in the cw150 runs).  Leave it parked and the board restores
# into a working session with no network and no way in.
rm -f /run/warpnet.off
rm -f /run/coldwarp.lock
