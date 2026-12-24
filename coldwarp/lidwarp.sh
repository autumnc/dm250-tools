#!/bin/sh
# lidwarp.sh -- cold warp the board five minutes after the lid is closed.
#
# Three stages; this daemon owns only the timer and the power, because
# lidscreen already owns the panel (blank on close, unblank on the open
# transition, 30s re-blank watchdog).
#
#   1. lid closes           lidscreen blanks the panel and the system keeps
#                           running.  Deliberately no save here: a hot warp
#                           would burn a ~25s p5 write on every lid close for
#                           no benefit -- the session never stopped, so opening
#                           the lid is instant either way -- and it would turn
#                           #77's occasional save hang into a routine one.
#   2. lid opens < 5 min    lidscreen unblanks, the counter resets, and the
#                           same session just carries on.
#   3. lid closed >= 5 min  cold warp: save with the bootflag armed, then power
#                           off.  Press POWER -- or just open the lid, which is
#                           a hardware power-on on this board -- to bring it back.
#
# On AC coldwarp.sh refuses, so a lid left shut on the charger stays awake.
# That is the point: a soft power-off on AC auto-reboots after ~60s.
#
# A cold warp that keeps failing must not leave the board awake until the
# battery dies (2026-10-25).  After MAXFAIL attempts spanning ~15 min the lid
# is still shut and nobody is using the session, so fall back to an ordinary
# poweroff -- the save already failed, so there is no image to protect.
#
# coldwarp exits 2 when the save worked but the PMIC refused the DEV_OFF
# write.  That is not a save failure, and an ordinary poweroff is the same
# sick rk818 write, so the fallback above must not run.  Instead back off
# COOLDOWN seconds between attempts (each one costs a whole p5 write) and
# after MAXCUT of those leave the board up and dark until someone opens the
# lid -- the session is still there, only the power cut is broken.
LID=/sys/class/gpio/gpio20/value
AC=/sys/class/power_supply/ac/online
TICK=5
LIMIT=300
read_limit() {
	v=$(cat /root/.pjournal-lvgl/settings/lid_sleep_sec 2>/dev/null)
	case "$v" in
	0|5|10|30|60|300|600|1200|1800|3600) LIMIT=$v ;;
	*) LIMIT=300 ;;
	esac
}
MAXFAIL=3
MAXCUT=4
COOLDOWN=1800

closed=0
fails=0
cutfails=0
next=0
gave_up=0
while :; do
	read_limit
	if [ "$(cat $LID 2>/dev/null)" = "0" ]; then
		closed=$((closed + TICK))
		if [ "$LIMIT" = "0" ]; then
			closed=0
		elif [ "$closed" -ge "$LIMIT" ]; then
			# Reset before the call so the replayed copy of this daemon
			# starts its next five minutes from scratch instead of
			# firing again the instant it thaws.
			closed=0
			now=$(date +%s)
			if [ "$(cat $AC 2>/dev/null)" != "0" ]; then
				# coldwarp refuses on AC by design; not a failure.
				fails=0
				cutfails=0
				next=0
				gave_up=0
			elif [ "$gave_up" = "1" ] || [ "$now" -lt "$next" ]; then
				:	# staying up, dark, until the lid opens / cooldown
			else
				echo "$(date '+%F %T') lid shut ${LIMIT}s -- cold warp" >>/tmp/lidwarp.log
				timeout -k 10 180 /root/bin/coldwarp.sh
				rc=$?
				if [ "$rc" = "0" ]; then
					fails=0
					cutfails=0
				elif [ "$rc" = "2" ]; then
					cutfails=$((cutfails + 1))
					next=$((now + COOLDOWN))
					echo "$(date '+%F %T') cut failed (${cutfails}/${MAXCUT}), left up dark -- next try in ${COOLDOWN}s" >>/tmp/lidwarp.log
					if [ "$cutfails" -ge "$MAXCUT" ]; then
						gave_up=1
						echo "$(date '+%F %T') ${cutfails} cut failures -- leaving it up until the lid opens" >>/tmp/lidwarp.log
					fi
				else
					fails=$((fails + 1))
					echo "$(date '+%F %T') cold warp failed rc=$rc (${fails}/${MAXFAIL})" >>/tmp/lidwarp.log
					# A killed attempt leaves these behind; the next
					# attempt must not be refused by a stale lock.
					rm -f /run/coldwarp.lock /run/warpnet.off
					if [ "$fails" -ge "$MAXFAIL" ]; then
						echo "$(date '+%F %T') ${fails} failures -- ordinary poweroff to stop the drain" >>/tmp/lidwarp.log
						timeout 60 /root/bin/nowarp.sh /usr/bin/poweroff
						# If even the orderly path is wedged, cut the
						# power: no snapshot is armed at this point.
						/usr/bin/poweroff -f
						fails=0
					fi
				fi
			fi
		fi
	else
		closed=0
		fails=0
		cutfails=0
		next=0
		gave_up=0
	fi
	sleep $TICK
done
