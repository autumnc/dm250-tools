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
LID=/sys/class/gpio/gpio20/value
AC=/sys/class/power_supply/ac/online
TICK=5
LIMIT=300
MAXFAIL=3

closed=0
fails=0
while :; do
	if [ "$(cat $LID 2>/dev/null)" = "0" ]; then
		closed=$((closed + TICK))
		if [ "$closed" -ge "$LIMIT" ]; then
			# Reset before the call so the replayed copy of this daemon
			# starts its next five minutes from scratch instead of
			# firing again the instant it thaws.
			closed=0
			if [ "$(cat $AC 2>/dev/null)" != "0" ]; then
				# coldwarp refuses on AC by design; not a failure.
				fails=0
			else
				echo "$(date '+%F %T') lid shut ${LIMIT}s -- cold warp" >>/tmp/lidwarp.log
				timeout -k 10 180 /root/bin/coldwarp.sh
				rc=$?
				if [ "$rc" = "0" ]; then
					fails=0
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
	fi
	sleep $TICK
done
