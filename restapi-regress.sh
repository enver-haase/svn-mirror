#!/bin/zsh
# Regression suite for the Ultimate64-compatible REST API in VICE.
#
# Needs three fixtures in $S; restapi-fixtures.sh generates them.
#
# The emulator is driven over REST on 8464 and inspected through the text
# monitor on 6510, so it needs no display.
S=${RESTAPI_FIXTURES:-$(cd "$(dirname "$0")" && pwd)/fixtures}
V=${VICE_TREE:-$(cd "$(dirname "$0")" && pwd)/vice}
B=http://127.0.0.1:8464/v1
M="nc -w 4 127.0.0.1 6510"
pass=0; fail=0
ok()   { print -- "  PASS  $1"; pass=$((pass+1)) }
bad()  { print -- "  FAIL  $1"; fail=$((fail+1)) }
check(){ if [[ "$2" == *"$3"* ]]; then ok "$1"; else bad "$1 (got: ${2:0:90})"; fi }
screen(){ printf 'm 0400 07e7\nx\n' | eval $M | grep -ic "$1" }
hex(){ od -An -tx1 | tr -d ' \n' }
# the text on the screen the VIC shows, wherever the player put it
infoscreen(){ python3 - "$B" <<'PY'
import sys, urllib.request
B = sys.argv[1]
rd = lambda a, n: urllib.request.urlopen(f"{B}/machine:readmem?address={a:04X}&length={n}").read()
scr = (3 - (rd(0xDD00, 1)[0] & 3)) * 0x4000 + (rd(0xD018, 1)[0] >> 4) * 0x400
print("".join(chr(0x40 + c) if 1 <= c <= 26 else (chr(c) if 32 <= c <= 90 else " ")
              for c in (x & 0x7f for x in rd(scr, 1000))))
PY
}
drive_a(){ curl -s -m 5 $B/drives | python3 -c "import json,sys; d=json.load(sys.stdin)['drives'][0]['a']; print(d['$1'])" }

# -9: an emulator stuck in a loop ignores SIGTERM and would keep the port
pkill -9 -f "x64sc -config .*vicerc -restapi" 2>/dev/null; sleep 1
cd $V/src
# a configuration of its own: with SaveResourcesOnExit set, the emulator would
# write the state the tests leave behind into the user's. VICE drops whatever
# comes before -config.
rm -f $S/vicerc
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy VICE_DATADIR=$V/data \
  ./x64sc -config $S/vicerc -restapi -restapiaddress ip4://127.0.0.1:8464 \
          -remotemonitor -remotemonitoraddress ip4://127.0.0.1:6510 \
          -sounddev dummy -warp > $S/regress.log 2>&1 &
sleep 8

print "== basics =="
check "GET version"      "$(curl -s -m 5 $B/version)" '"version":"0.1"'
check "GET info"         "$(curl -s -m 5 $B/info)" '"product":"VICE C64SC"'
check "help needs command" "$(curl -s -m 5 $B/help)" "Function none requires parameter command"
check "help unknown param" "$(curl -s -m 5 "$B/help?command=x&foo=1")" "Function none does not have parameter foo"
check "help page"        "$(curl -s -m 5 "$B/help?command=machine")" "<h1>This function provides some help!</h1>"
check "help is HTML"     "$(curl -s -m 5 -o /dev/null -w '%{content_type}' "$B/help?command=machine")" "text/html"
check "GET drives parses" "$(curl -s -m 5 $B/drives | python3 -c 'import json,sys; json.load(sys.stdin); print("valid-json")')" "valid-json"

print "== runners: host file =="
check "PUT run_prg"      "$(curl -s -m 5 -X PUT "$B/runners:run_prg?file=$S/test.prg")" '"errors":[]'
sleep 6
[[ $(screen "rest ok") -gt 0 ]] && ok "program ran from host path" || bad "program did not run from host path"

print "== runners: multipart upload =="
curl -s -m 5 -X PUT $B/machine:reboot > /dev/null; sleep 4
[[ $(screen "rest ok") -eq 0 ]] && ok "reboot cleared the screen" || bad "reboot did not clear the screen"
check "POST run_prg"     "$(curl -s -m 10 -X POST -F file=@$S/test.prg $B/runners:run_prg)" '"errors":[]'
sleep 8
[[ $(screen "rest ok") -gt 0 ]] && ok "uploaded program ran" || bad "uploaded program did not run"

print "== drives: uploaded image stays readable =="
curl -s -m 5 -X PUT $B/machine:reboot > /dev/null; sleep 4
check "POST mount"       "$(curl -s -m 10 -X POST -F image=@$S/test.d64 $B/drives/a:mount)" '"errors":[]'
IMG=$(curl -s -m 5 $B/drives | python3 -c "import json,sys; d=json.load(sys.stdin)['drives'][0]['a']; print(d['image_path']+d['image_file'])")
[[ -f "$IMG" ]] && ok "uploaded image survives its request" || bad "uploaded image was deleted"
printf 'keybuf load"hello",8,1\\nrun\\n\nx\n' | eval $M > /dev/null; sleep 10
[[ $(screen "rest ok") -gt 0 ]] && ok "drive loaded from the uploaded image" || bad "drive could not read the uploaded image"

print "== drives: mode handling =="
check "bogus mode"       "$(curl -s -m 5 -X PUT "$B/drives/a:mount?image=$S/test.d64&mode=sideways")" "Unsupported mode"
check "unlinked mode"    "$(curl -s -m 5 -X PUT "$B/drives/a:mount?image=$S/test.d64&mode=unlinked")" "Unsupported mode"
check "invalid drive"    "$(curl -s -m 5 -X PUT "$B/drives/z:mount?image=$S/test.d64")" "Invalid Drive"
check "missing image"    "$(curl -s -m 5 -X PUT $B/drives/a:mount)" "Missing required parameter"
check "PUT remove"       "$(curl -s -m 5 -X PUT $B/drives/a:remove)" '"errors":[]'
check "PUT drive reset"  "$(curl -s -m 5 -X PUT $B/drives/a:reset)" '"errors":[]'

print "== drives: power, mode and ROM =="
check "set_mode 1581"    "$(curl -s -m 5 -X PUT "$B/drives/a:set_mode?mode=1581")" '"mode":"1581"'
check "now a 1581"       "$(drive_a type)" "1581"
check "off"              "$(curl -s -m 5 -X PUT $B/drives/a:off)" '"errors":[]'
check "reported off"     "$(drive_a enabled)" "False"
check "set_mode while off" "$(curl -s -m 5 -X PUT "$B/drives/a:set_mode?mode=1571")" '"errors":[]'
check "stays off"        "$(drive_a enabled)" "False"
check "on"               "$(curl -s -m 5 -X PUT $B/drives/a:on)" '"errors":[]'
check "comes back as set" "$(drive_a type)" "1571"
check "unknown mode"     "$(curl -s -m 5 -X PUT "$B/drives/a:set_mode?mode=1551")" "Invalid Drive Type"
check "unknown drive"    "$(curl -s -m 5 -X PUT $B/drives/softiec:on)" "Invalid Drive"
head -c 16384 /dev/zero > $S/rom16k.bin
check "16K ROM in a 1571" "$(curl -s -m 5 -X PUT "$B/drives/a:load_rom?file=$S/rom16k.bin")" "Drive ROM is invalid"
check "back to 1541"     "$(curl -s -m 5 -X PUT "$B/drives/a:set_mode?mode=1541")" '"errors":[]'
ROM=$(ls $V/data/DRIVES/dos1541-325302-01+901229-05.bin)
check "POST load_rom"    "$(curl -s -m 10 -X POST -F file=@$ROM $B/drives/a:load_rom)" '"errors":[]'
[[ "$(drive_a rom)" == */vice.* ]] && ok "drive runs the uploaded ROM" || bad "drive ROM not replaced ($(drive_a rom))"
check "alive after ROM"  "$(curl -s -m 5 $B/version)" '"version":"0.1"'

print "== drives: repeated type changes =="
# drive_set_disk_drive_type() once set the drive clock back to 0 without
# resetting the disk rotation; x64sc then spun through an unsigned wrap of
# the cycle count and hung, within a dozen rounds of this in every run
hung=0
for round in $(seq 1 15); do
  for m in 1571 1541 1581 1541 1571 1581; do
    if [[ -z "$(curl -s -m 5 -X PUT "$B/drives/a:set_mode?mode=$m")" ]]; then
      hung=1; break 2
    fi
    sleep 0.$((RANDOM % 9))
  done
  curl -s -m 5 -X PUT $B/drives/a:off > /dev/null; curl -s -m 5 -X PUT $B/drives/a:on > /dev/null
done
(( hung == 0 )) && ok "90 type changes, emulator still answers" || bad "emulator hung in round $round changing to $m"
curl -s -m 5 -X PUT "$B/drives/a:set_mode?mode=1541" > /dev/null

print "== pause / resume =="
check "pause"            "$(curl -s -m 5 -X PUT $B/machine:pause)" '"errors":[]'
check "served while paused" "$(curl -s -m 5 $B/version)" '"version":"0.1"'
check "resume"           "$(curl -s -m 5 -X PUT $B/machine:resume)" '"errors":[]'
check "alive after resume" "$(curl -s -m 5 $B/version)" '"version":"0.1"'

print "== memory =="
check "PUT writemem"     "$(curl -s -m 5 -X PUT "$B/machine:writemem?address=d020&data=05")" '"address":"d020-d020"'
check "VIC register"     "$(curl -s -m 5 "$B/machine:readmem?address=d020&length=1" | hex)" "f5"
check "KERNAL ROM"       "$(curl -s -m 5 "$B/machine:readmem?address=e000&length=2" | hex)" "8556"
check "binary response"  "$(curl -s -m 5 -o /dev/null -w '%{content_type}' "$B/machine:readmem?address=0400")" "application/octet-stream"
printf '\001\002\003' > $S/three.bin
check "POST writemem"    "$(curl -s -m 10 -X POST -F file=@$S/three.bin "$B/machine:writemem?address=c000")" '"address":"c000-c002"'
check "read back"        "$(curl -s -m 5 "$B/machine:readmem?address=c000&length=3" | hex)" "010203"
check "address not hex"  "$(curl -s -m 5 -X PUT "$B/machine:writemem?address=c0zz&data=00")" "Invalid address"
check "address empty"    "$(curl -s -m 5 "$B/machine:readmem?address=")" "Invalid address"
check "length 0"         "$(curl -s -m 5 "$B/machine:readmem?address=c000&length=0")" "Invalid length"
check "no menu screen"   "$(curl -s -m 5 -w '%{http_code}' $B/machine:menu_screen)" '"errors":["Menu screen unavailable."]}404'
check "address too high" "$(curl -s -m 5 "$B/machine:readmem?address=10000")" "Invalid address"
check "address signed"   "$(curl -s -m 5 "$B/machine:readmem?address=-1")" "Invalid address"
check "data not hex"     "$(curl -s -m 5 -X PUT "$B/machine:writemem?address=c000&data=0g")" "Invalid char 'g' at position 1."
check "write past FFFF"  "$(curl -s -m 5 -X PUT "$B/machine:writemem?address=ffff&data=0000")" 'exceeds location $FFFF'
check "read past FFFF"   "$(curl -s -m 5 "$B/machine:readmem?address=ff00&length=512")" 'exceeds location $FFFF'

print "== machine:input =="
input(){ curl -s -m 5 -X POST -H 'Content-Type: application/json' -d "{\"events\":[$1]}" $B/machine:input }
key(){ print -rn -- "{\"kind\":\"keyboard\",\"transition\":\"$1\",\"inputs\":[$2]}" }
joy(){ print -rn -- "{\"kind\":\"joystick\",\"port\":$2,\"transition\":\"$1\",\"inputs\":[$3]}" }
peek(){ curl -s -m 5 "$B/machine:readmem?address=$1&length=1" | hex }
IDLE='{"keyboard":{"inputs":[]},"joysticks":[{"port":1,"inputs":[]},{"port":2,"inputs":[]}],"mouse":{"attached":false,"inputs":[],"pending":0},"errors":[]}'
curl -s -m 5 -X PUT $B/machine:reboot > /dev/null; sleep 4
check "nothing held"     "$(curl -s -m 5 $B/machine:input)" "$IDLE"
typed=()
for k in print 6 star 7 return; do
  [[ $k == print ]] && k=(p r i n t)
  for c in $k; do typed+=("$(key tap "\"$c\"")"); done
done
check "taps answered"    "$(input "${(j:,:)typed}")" '"keyboard":{"inputs":["return","r","6","t","7","i","n","p","star"]}'
sleep 2
[[ $(screen "^.*  *42 *$") -gt 0 ]] && ok "typed a PRINT statement" || bad "typed keys not executed"
check "taps let go"      "$(curl -s -m 5 $B/machine:input)" "$IDLE"
check "press"            "$(input "$(key press '"left_shift","a"')")" '"inputs":["a","left_shift"]'
sleep 1
check "KERNAL sees A"    "$(peek 00cb)" "0a"
check "and SHIFT"        "$(peek 028d)" "01"
check "release"          "$(input "$(key release '"a"')")" '"inputs":["left_shift"]'
sleep 1
check "KERNAL sees no key" "$(peek 00cb)" "40"
check "release_all"      "$(input '{"kind":"release_all"}')" "$IDLE"
check "joystick press"   "$(input "$(joy press 2 '"up","fire"')")" '{"port":2,"inputs":["up","fire"]}'
curl -s -m 5 -X PUT "$B/machine:writemem?address=dc00&data=7f" > /dev/null
check "port 2 lines"     "$(peek dc00)" "6e"
check "joystick port 1"  "$(input "$(joy press 1 '"left","fire2"')")" '{"port":1,"inputs":["left","fire2"]}'
check "port 1 lines"     "$(peek dc01)" "fb"
check "joystick release" "$(input "$(joy release 2 '"up"')")" '{"port":2,"inputs":["fire"]}'
check "reset lets go"    "$(curl -s -m 5 -X PUT $B/machine:reset; curl -s -m 5 $B/machine:input)" "$IDLE"
sleep 4
check "joystick tap"     "$(input "$(joy tap 2 '"fire"')")" '{"port":2,"inputs":["fire"]}'
sleep 1
check "tap lets go"      "$(curl -s -m 5 $B/machine:input)" "$IDLE"
curl -s -m 5 -X PUT "$B/machine:writemem?address=d020&data=05" > /dev/null
input "$(key tap '"run_stop","restore"')" > /dev/null; sleep 2
check "RUN/STOP+RESTORE" "$(peek d020)" "fe"
check "not JSON type"    "$(curl -s -m 5 -X POST -d '{}' $B/machine:input)" "Content type should be 'application/json'."
check "no body"          "$(curl -s -m 5 -X POST -H 'Content-Type: application/json' $B/machine:input)" "Request body is required."
check "not JSON"         "$(input x)" "JSON could not be parsed. Error: -2"
check "no events"        "$(input '')" '`events` must contain 1..64 entries.'
check "unknown key"      "$(input "$(key tap '"nokey"')")" 'events[0]: `nokey` is not a valid keyboard input.'
for n in 1.0 1e0 10e-1 0.1e1; do
  check "port $n"        "$(input "$(joy press $n '"up"')")" '{"port":1,"inputs":["up"]}'
done
input '{"kind":"release_all"}' > /dev/null
for n in 1.5 null 2147483648 4294967297 1e99 1e-99999999999 1e99999999999 true '"1"'; do
  check "port $n"        "$(input "$(joy tap $n '"up"')")" '`port` must be an integer.'
done
for n in 01 -01 1. .5 1e +1 0x1 1abc - nul tru; do
  check "port $n"        "$(input "$(joy tap $n '"up"')")" "JSON could not be parsed. Error: -2"
done
body(){ curl -s -m 5 -X POST -H 'Content-Type: application/json' -d "$1" $B/machine:input }
check "cut off"          "$(body '{"events":[')" "Error: -3"
check "cut off in a string" "$(body '{"eve')" "Error: -3"
check "a number alone"   "$(body '1')" "Error: -3"
check "wrong bracket"    "$(body '[1}')" "Error: -2"
check "two documents"    "$(body '{}{}')" "Error: -2"
check "32 brackets"      "$(body "${(l:32::[:)}${(l:32::]:)}")" "Error: -2"
check "31 brackets"      "$(body "${(l:31::[:)}${(l:31::]:)}")" "Root must be an object."
check "1025 values"      "$(body "[0${(l:2048::,0:)}]")" "The request has more than 1024 JSON values"
check "comma at the end" "$(input '{"kind":"release_all"},')" "JSON could not be parsed. Error: -2"
check "control character" "$(input "$(key tap $'"a\tb"')")" "JSON could not be parsed. Error: -2"
check "escapes"          "$(input "$(key tap '"\u0061"')")" '"inputs":["a"]'
check "surrogate pair"   "$(input "$(key tap '"\ud83d\ude00"')")" $'`\xf0\x9f\x98\x80` is not'
check "half a pair"      "$(input "$(key tap '"\ud83dx\ude00"')")" '`?x?` is not'
check "bad escape"       "$(input "$(key tap '"\u00g1"')")" "JSON could not be parsed. Error: -2"
sleep 1
check "key twice"        "$(input "$(key tap '"a","a"')")" 'events[0]: `a` appears more than once in `inputs`.'
check "restore pressed"  "$(input "$(key press '"restore"')")" '`restore` is only valid with transition `tap`.'
check "port 3"           "$(input "$(joy tap 3 '"up"')")" '`port` must be 1 or 2.'
check "bad batch"        "$(input "$(key press '"a"'),$(joy tap 3 '"up"')")" "events[1]"
check "changes nothing"  "$(curl -s -m 5 $B/machine:input)" "$IDLE"

print "== machine:input, the mouse =="
# a program that copies POT X, POT Y and the lines of port 1 to $C100
curl -s -m 5 -X PUT $B/machine:reboot > /dev/null; sleep 4
curl -s -m 5 -X PUT "$B/machine:writemem?address=c000&data=78a9ff8d02dca97f8d00dca200cad0fdad19d48d00c1ad1ad48d01c1ad01dc8d02c14c0bc0" > /dev/null
printf 'keybuf sys49152\\n\nx\n' | eval $M > /dev/null; sleep 2
mouse(){ input "{\"kind\":\"mouse\",$1}" }
# the lowest POT bit is noise
port1(){ curl -s -m 5 "$B/machine:readmem?address=c100&length=3" | python3 -c "import sys; x,y,j=sys.stdin.buffer.read(); print('%02x %02x %02x' % (x & 0xfe, y & 0xfe, j))" }
check "no mouse"         "$(port1)" "fe fe ff"
check "attached"         "$(mouse '"move":{"x":0}')" '"mouse":{"attached":true,"inputs":[],"pending":1}'
sleep 1
check "at the origin"    "$(port1)" "00 00 ff"
mouse '"move":{"x":11,"y":1}' > /dev/null; sleep 1
check "right and down"   "$(port1)" "16 7e ff"
mouse '"move":{"x":-11,"y":10}' > /dev/null; sleep 1
check "left and down"    "$(port1)" "00 6a ff"
mouse '"move":{"x":127}' > /dev/null; sleep 1
check "move is limited"  "$(port1)" "7e 6a ff"
mouse '"move":{"x":-127}' > /dev/null; sleep 1
mouse '"wheel":{"vertical":1}' > /dev/null; sleep 1
check "wheel away"       "$(port1)" "00 12 ff"
mouse '"wheel":{"vertical":-1,"horizontal":1}' > /dev/null; sleep 1
check "wheel sideways"   "$(port1)" "60 6a ff"
mouse '"wheel":{"horizontal":-1}' > /dev/null; sleep 1
check "press left"       "$(mouse '"transition":"press","inputs":["left"]')" '"pending":1'
sleep 1
check "is held"          "$(curl -s -m 5 $B/machine:input)" '"mouse":{"attached":true,"inputs":["left"],"pending":0}'
check "fire"             "$(port1)" "00 6a ef"
mouse '"transition":"press","inputs":["right","middle"]' > /dev/null; sleep 1
check "all buttons"      "$(port1)" "00 6a ec"
check "not a joystick"   "$(curl -s -m 5 $B/machine:input)" '{"port":1,"inputs":[]}'
mouse '"transition":"release","inputs":["left","middle"]' > /dev/null; sleep 1
check "release two"      "$(port1)" "00 6a fe"
check "tap left"         "$(mouse '"transition":"tap","inputs":["left"]')" '"pending":2'
sleep 1
check "tap lets go"      "$(port1)" "00 6a fe"
mouse '"path":[[1,0],[1,1],[0,1]]' > /dev/null; sleep 1
check "path"             "$(port1)" "04 66 fe"
check "button 2 wins"    "$(input "$(joy press 1 '"fire2"')")" '"inputs":["fire2"]'
sleep 1
check "on the POT lines" "$(port1)" "00 fe fe"
input "$(joy release 1 '"fire2"')" > /dev/null; sleep 1
check "and back"         "$(port1)" "04 66 fe"
check "slow path"        "$(mouse '"interval_ms":1000,"path":[[1,0],[1,0],[1,0],[1,0],[1,0],[1,0],[1,0],[1,0],[1,0],[1,0]]')" '"pending":10'
check "queue full"       "$(mouse '"wheel":{"vertical":64}' > /dev/null; for i in {1..15}; do mouse '"wheel":{"vertical":64}'; done | tail -c 300)" "The batch needs 64 mouse reports and the queue has room for "
check "release_all"      "$(input '{"kind":"release_all"}')" "$IDLE"
sleep 1
check "mouse gone"       "$(port1)" "fe fe ff"
mouse '"move":{"x":0}' > /dev/null; sleep 1
check "stayed in place"  "$(port1 | cut -c7-)" "ff"
curl -s -m 5 -X PUT $B/machine:reset > /dev/null
check "reset detaches"   "$(curl -s -m 5 $B/machine:input)" "$IDLE"
check "nothing to do"    "$(mouse '"kind":"mouse"')" "exactly one of \`inputs\`, \`move\`, \`wheel\`, or \`path\`."
check "two at once"      "$(mouse '"move":{"x":1},"wheel":{"vertical":1}')" "exactly one of"
check "move too far"     "$(mouse '"move":{"x":128}')" '`move.x` must be -127..127.'
check "move nowhere"     "$(mouse '"move":{}')" '`move` must have `x` or `y`.'
check "unknown member"   "$(mouse '"move":{"z":1}')" 'Unknown field `move.z`.'
check "wheel at rest"    "$(mouse '"wheel":{"vertical":0}')" '`wheel` must turn at least one wheel.'
check "bad button"       "$(mouse '"transition":"tap","inputs":["fire"]')" '`fire` is not a valid mouse input.'
check "bad step"         "$(mouse '"path":[[1,0],[1]]')" '`path[1]` must be an [x, y] pair.'
check "bad interval"     "$(mouse '"interval_ms":10,"path":[[1,0]]')" '`interval_ms` must be 20..1000.'
check "stray transition" "$(mouse '"transition":"tap","move":{"x":1}')" '`transition` is only valid with `inputs`.'

print "== files: creating images =="
C=$S/created; rm -rf $C; mkdir -p $C
check "create_d64"       "$(curl -s -m 5 -X PUT "$B/files$C/a.d64:create_d64?diskname=hello%2Cab")" '"bytes_written":174848'
check "create_d64 40"    "$(curl -s -m 5 -X PUT "$B/files$C/b.d64:create_d64?tracks=40")" '"bytes_written":196608'
check "create_d71"       "$(curl -s -m 5 -X PUT "$B/files$C/c.d71:create_d71")" '"bytes_written":349696'
check "create_d81"       "$(curl -s -m 5 -X PUT "$B/files$C/d.d81:create_d81")" '"bytes_written":819200'
check "37 tracks"        "$(curl -s -m 5 -X PUT "$B/files$C/e.d64:create_d64?tracks=37")" "Track count should be 35 or 40."
check "no overwrite"     "$(curl -s -m 5 -X PUT "$B/files$C/a.d64:create_d64")" "File exists"
check "D64 name and ID"  "$($V/src/c1541 -attach $C/a.d64 -dir 2>/dev/null)" '"hello           " ab 2a'
check "D64 40 tracks"    "$($V/src/c1541 -attach $C/b.d64 -dir 2>&1)" "40 tracks"
check "D71 blocks free"  "$($V/src/c1541 -attach $C/c.d71 -dir 2>/dev/null)" "1328 blocks free"
check "D81 blocks free"  "$($V/src/c1541 -attach $C/d.d81 -dir 2>/dev/null)" "3160 blocks free"
check "mount created"    "$(curl -s -m 5 -X PUT "$B/drives/a:mount?image=$C/c.d71")" '"errors":[]'
curl -s -m 5 -X PUT $B/drives/a:remove > /dev/null

print "== malformed input =="
check "no /v1"           "$(curl -s -m 5 http://127.0.0.1:8464/version)" "Not a supported API endpoint"
check "unknown route"    "$(curl -s -m 5 $B/bogus)" "Unknown route"
check "unknown command"  "$(curl -s -m 5 -X PUT $B/machine:selfdestruct)" "Unknown command"
check "bad method"       "$(curl -s -m 5 -X DELETE $B/version)" "Unsupported method"
check "chunked"          "$(curl -s -m 5 -X POST -H 'Transfer-Encoding: chunked' --data-binary xx $B/runners:run_prg)" "Chunked transfer encoding"
check "colon in query"   "$(curl -s -m 5 "$B/version?note=a:b")" '"version":"0.1"'
check "garbage line"     "$(printf 'NOTHTTP\r\n\r\n' | nc -w 2 127.0.0.1 8464 | head -1)" "404"
check "survives all"     "$(curl -s -m 5 $B/version)" '"version":"0.1"'

print "== runners: sidplay =="
mem(){ curl -s -m 5 "$B/machine:readmem?address=$1&length=$2" | hex }
check "PUT sidplay"      "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/test.sid")" '"errors":[]'
sleep 4
check "default song"     "$(mem 11f0 1)" "00"
A=$(mem 11f1 1); sleep 1; Z=$(mem 11f1 1)
[[ "$A" != "$Z" ]] && ok "tune plays ($A -> $Z)" || bad "tune does not play ($A -> $Z)"
check "cartridge gone"   "$(mem 8004 5)" "0000000000"
check "PUT song 3"       "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/test.sid&songnr=3")" '"errors":[]'
sleep 4
check "song 3 started"   "$(mem 11f0 1)" "02"
check "POST song 2"      "$(curl -s -m 10 -X POST -F file=@$S/test.sid "$B/runners:sidplay?songnr=2")" '"errors":[]'
sleep 4
check "song 2 started"   "$(mem 11f0 1)" "01"
check "song too high"    "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/test.sid&songnr=4")" "Invalid Song Number Requested"
check "song past 256"    "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/test.sid&songnr=300")" "Undefined subsystem command"
check "not a SID"        "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/test.prg")" "Error detected in file format"
check "no such file"     "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/nothing.sid")" "Cannot open file"
check "MUS data"         "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/test-mus.sid")" "not supported on this architecture"
# Compute's Sidplayer files take the MUS player cartridge, which puts the data
# at $1000 and the player at $E000, in RAM under the KERNAL, where readmem
# sees the ROM; so the info screen it leaves is what is checked
check "PUT .mus"         "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/test.mus")" '"errors":[]'
sleep 4
check "MUS data at 1000" "$(mem 1000 8)" "020002000200014f"
check "MUS player"       "$(infoscreen)" 'ULTIMATE MUS PLAYER'
check "title from name"  "$(infoscreen)" 'TITLE : TEST'
check "one SID"          "$(infoscreen)" 'NEEDS : $D400 : 8580    : NTSC    : CIA'
check "cartridge gone"   "$(mem 8004 5)" "0000000000"
# choosing the .str plays the .mus with it, and a second SID at $D500
check "PUT .str"         "$(curl -s -m 5 -X PUT "$B/runners:sidplay?file=$S/stereo.str")" '"errors":[]'
sleep 4
check "stereo title"     "$(infoscreen)" 'TITLE : STEREO'
check "second SID"       "$(infoscreen)" 'NEEDS2: $D500 : 8580'
# an upload keeps the name it was sent with, so its extension still tells a
# .mus from a SID file; its .str is not next to it, and an uploaded .str finds
# no .mus
check "POST .mus"        "$(curl -s -m 10 -X POST -F file=@$S/stereo.mus $B/runners:sidplay)" '"errors":[]'
sleep 4
check "uploaded, mono"   "$(infoscreen)" 'NEEDS : $D400 : 8580    : NTSC    : CIA'
[[ "$(infoscreen)" != *'NEEDS2'* ]] && ok "no second SID for an upload" || bad "an uploaded .mus found its .str"
check "POST .str"        "$(curl -s -m 10 -X POST -F file=@$S/stereo.str $B/runners:sidplay)" "Cannot open file"
check "POST raw .mus"    "$(curl -s -m 10 -X POST --data-binary @$S/test.mus -H 'Content-Type: application/octet-stream' $B/runners:sidplay)" "Error detected in file format"

print "== runners: cartridge =="
check "PUT run_crt"      "$(curl -s -m 5 -X PUT "$B/runners:run_crt?file=$S/test.crt")" '"errors":[]'
sleep 5
[[ $(screen "crt ok") -gt 0 ]] && ok "cartridge cold-started" || bad "cartridge did not start"

# the test cartridge parks the CPU in a loop, so this runs after anything
# that needs the keyboard
print "== poweroff quits and removes retained uploads =="
T=${TMPDIR:-/tmp}
curl -s -m 10 -X POST -F image=@$S/test.d64 $B/drives/b:mount > /dev/null
BEFORE=$(ls $T/vice.* 2>/dev/null | wc -l | tr -d ' ')
check "poweroff answers" "$(curl -s -m 5 -X PUT $B/machine:poweroff)" '"errors":[]'
sleep 3
pgrep -f "x64sc -config .*vicerc -restapi" > /dev/null && bad "emulator still running after poweroff" || ok "emulator quit"
AFTER=$(ls $T/vice.* 2>/dev/null | wc -l | tr -d ' ')
[[ $AFTER -lt $BEFORE ]] && ok "temp files removed on exit ($BEFORE -> $AFTER)" || bad "temp files left behind ($BEFORE -> $AFTER)"

pkill -f "x64sc -config .*vicerc -restapi" 2>/dev/null
print ""
print "RESULT: $pass passed, $fail failed"
(( fail == 0 ))
