#!/bin/sh
# End-to-end check of `yay_inspect --app` on the host, from the repo root:
#   sh tests/e2e_inspect.sh
# Real APKs (tests/fixtures/*.apk, built by aapt) + fake `cmd`/`dumpsys`/`getprop`
# that serve the synthetic dumps from tests/fixtures. Needs g++, zlib, python3.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd); FIX="$ROOT/tests/fixtures"; TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cd "$ROOT"

g++ -std=c++20 -O1 -I src -Wno-unused-result \
    src/main_inspect.cpp src/axml_parser.cpp src/zip_reader.cpp src/package_state.cpp \
    src/appops_state.cpp src/trackers.cpp src/logger.cpp src/exec_util.cpp -lz -o "$TMP/yay_inspect"

mkdir "$TMP/bin"
cat > "$TMP/bin/cmd" <<SH
#!/bin/sh
sleep \${FAKE_DELAY:-0}
case "\$1 \$2" in
  "package path") [ "\$3" = "com.example.demo" ] && printf 'package:$FIX/app1.apk\npackage:$FIX/app1_split.apk\n' && exit 0
                  [ "\$3" = "com.broken.apk" ] && printf 'package:$FIX/dumpsys_package.txt\n' && exit 0; exit 1 ;;
  "appops get") cat $FIX/appops_get.txt ;;
esac
SH
printf '#!/bin/sh\nsleep ${FAKE_DELAY:-0}\n[ "$1" = package ] && cat %s/dumpsys_package.txt\n' "$FIX" > "$TMP/bin/dumpsys"
printf '#!/bin/sh\necho ${FAKE_SDK:-31}\n' > "$TMP/bin/getprop"
printf '#!/bin/sh\nexit 1\n' > "$TMP/bin/pm"
chmod +x "$TMP/bin/"*
PATH="$TMP/bin:$PATH"; export PATH

"$TMP/yay_inspect" --app com.example.demo > "$TMP/app.json"
python3 - "$TMP/app.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1])); fails = 0
def ok(cond, msg):
    global fails
    if not cond: fails += 1; print("FAIL", msg)
by = {c["name"]: c for c in d["components"]}
ok(d["apks"] == 2 and d["target_sdk"] == 30 and d["app_state"] == "default", "header fields")
ok(len(d["components"]) == 13, "11 base + 2 from the split, duplicate dropped")
ok("com.example.demo.extra.ExtraActivity" in by, "split-APK component listed")
ok(by["com.example.demo.SyncService"]["state"] == "disabled" and by["com.example.demo.SyncService"]["enabled"] is False, "disabled override")
ok(by["com.example.demo.OddlyRelative"]["state"] == "enabled" and by["com.example.demo.OddlyRelative"]["enabled"] is True, "enable override beats manifest false")
ok(by["androidx.work.impl.background.systemalarm.SystemAlarmService"]["enabled_known"] is False, "@bool default flagged unknown")
ok(by["com.google.android.gms.ads.MobileAdsInitProvider"].get("tracker") == "ads", "ad tracker tag")
ok("tracker" not in by["com.example.demo.MainActivity"], "first-party not tagged")
ok("android.intent.action.BOOT_COMPLETED" in by["com.example.demo.BootReceiver"]["actions"], "intent-filter actions")
ops = {x["op"]: x for x in d["appops"]}
ok(ops["android:camera"]["mode"] == "ignore" and ops["android:vibrate"]["mode"] == "default", "appops modes")
ok("android:bluetooth_connect" in ops and "android:nearby_wifi_devices" not in ops, "ops filtered by SDK 31")
ok(ops["android:oem_custom_op"]["category"] == "Other", "unknown op still listed")
sys.exit(1 if fails else 0)
PY

err() { "$TMP/yay_inspect" "$@" | python3 -c "import sys,json; print(json.load(sys.stdin).get('error',''))"; }
[ "$(err --app not.installed)" = "package not installed: not.installed" ]
[ "$(err --app 'bad;pkg')" = "invalid package name" ]
case "$(err --app com.broken.apk)" in "could not read"*) ;; *) echo "FAIL broken apk"; exit 1 ;; esac
[ "$(err --app)" != "" ]

# the three queries must run concurrently, not back to back
S=$(date +%s%N); FAKE_DELAY=0.4 "$TMP/yay_inspect" --app com.example.demo > /dev/null; E=$(date +%s%N)
MS=$(( (E - S) / 1000000 )); [ "$MS" -lt 1000 ] || { echo "FAIL not parallel: ${MS}ms"; exit 1; }
echo "yay_inspect e2e: OK (parallel run ${MS} ms)"
