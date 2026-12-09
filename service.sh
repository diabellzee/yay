#!/system/bin/sh
MODDIR=${0%/*}
YAY=/data/adb/yay

# Wait for full boot
until [ "$(getprop sys.boot_completed)" = "1" ]; do
    sleep 2
done

# Fresh run.log for this boot (run.log -> .1 -> .2). Done first and on its own,
# so every daemon below opens the new file and nothing has to wait for the
# slow apply pass to finish before it can start.
"$MODDIR/bin/yay_apply" --rotate-log >/dev/null 2>&1

# Watcher sentinel lives in /data/adb/yay so it survives module updates. Older
# versions kept it inside the module dir, which an update wipes; carry such a
# leftover over once.
if [ -f "$MODDIR/enable_watch" ]; then
    touch "$YAY/enable_watch" && rm -f "$MODDIR/enable_watch"
fi

# Optional inotify watcher (only when enabled in the WebUI / sentinel exists).
# Detaches itself; sleeps in poll() with no timeout — zero wakeups.
[ -f "$YAY/enable_watch" ] && "$MODDIR/bin/yay_watch" --start >/dev/null 2>&1

# Auto Private DNS: Wi-Fi -> NextDNS, mobile data -> Cloudflare. Exits at once
# (0 cost) unless dns_config.json has "enabled": true; detaches itself.
"$MODDIR/bin/yay_dns" --start >/dev/null 2>&1

# Network engine (PingPimp port): profiles, per-app boost/jail, Smart Auto.
# Same contract as yay_dns: exits at once unless net_config.json is enabled.
"$MODDIR/bin/yay_net" --start >/dev/null 2>&1

# One-shot tweaks (I/O scheduler, rules, game downscale). Backgrounded: a slow
# `cmd package` pass must never delay the daemons above. yay_apply serialises
# itself with a lock, so overlapping triggers are safe.
(
    "$MODDIR/bin/yay_apply" --boot >/dev/null 2>&1
) &

# Game log cleanup needs credential-encrypted storage, which only appears after
# the first unlock on a device with a screen lock. Wait for it (up to ~7 min),
# then clean once.
(
    i=0
    until [ -d /data/media/0/Android/data ] || [ "$i" -ge 90 ]; do
        sleep 5
        i=$((i + 1))
    done
    "$MODDIR/bin/yay_apply" --cleanup >/dev/null 2>&1
) &

# EEM (Extended Environment Monitor) undervolt offset.
# Backgrounded + delayed well past boot_completed.
# Not persisted anywhere by us — this only pokes a runtime kernel node.
# So a reboot (or module removal) alone reverts it to stock.
#(
#    sleep 60
#    [ -w /proc/eem/EEM_DET_B/eem_offset ]   && echo "-5" > /proc/eem/EEM_DET_B/eem_offset   2>/dev/null
#    [ -w /proc/eem/EEM_DET_L/eem_offset ]   && echo "-5" > /proc/eem/EEM_DET_L/eem_offset   2>/dev/null
#) &
#
exit 0
