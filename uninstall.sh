#!/system/bin/sh
# Runs when the module is removed. Put back everything yay changed so removing
# it leaves the device the way it was:
#   * yay_net: Settings.Global keys, Wi-Fi power-save/low-latency, iptables
#   * yay_apply --revert: components back to their default state, appops reset
#
# Magisk / KernelSU / APatch execute this during the boot that REMOVES the
# module — before system_server exists, so `cmd settings|package|appops` cannot
# work yet. The module directory is deleted right after, so private copies of
# the binaries are staged and the actual restore runs once boot has completed.
#
# Deliberately does NOT touch Private DNS: yay_dns only ever writes the two
# Settings keys and leaves them as-is (a forced "off" would silently override
# whatever the user had set).

MODDIR=${0%/*}
YAY=/data/adb/yay
RV="$YAY/revert"

pkill -x yay_watch >/dev/null 2>&1

STAGED=1
mkdir -p "$RV" 2>/dev/null || STAGED=0
for b in yay_apply yay_net; do
    if [ "$STAGED" = "1" ]; then
        cp -f "$MODDIR/bin/$b" "$RV/$b" 2>/dev/null && chmod 755 "$RV/$b" || STAGED=0
    fi
done
# Fallback: run straight from the module dir (works when it still exists).
[ "$STAGED" = "1" ] || RV="$MODDIR/bin"

(
    setsid sh -c '
        n=0
        until [ "$(getprop sys.boot_completed)" = "1" ] || [ "$n" -ge 300 ]; do
            sleep 2
            n=$((n + 1))
        done
        sleep 15
        "$1/yay_net" --restore
        "$1/yay_apply" --revert
        [ "$2" = "1" ] && rm -rf "$1"
    ' _ "$RV" "$STAGED" >/dev/null 2>&1 &
)

exit 0
