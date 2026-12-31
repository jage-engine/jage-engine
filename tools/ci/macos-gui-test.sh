#!/usr/bin/env bash
# GUI test suites in the console session of this Mac: [JAGE_GUI_DATA=<folder> [JAGE_GUI_APP=<its player>]] macos-gui-test.sh --check | <test executable> <suite>...
# | JAGE_GUI_EDITOR=<build dir> with a test executable: it runs from the editor's layout of --editor-identity (theme, shaders, fonts, Slang) beside it
# | --player <built layout> <player name>: the built test game in a window, its button clicked through the window system's queue
# | --built <built layout> <player name>: player.built's script (engine/player/tests/run_built.cmake), its first run in the game window
# | --editor-identity <build dir>: verifies cli/jage's embedded Info.plist with otool and two consecutive console starts of `jage editor`
# | --editor-layout <build dir> <folder> [<test executable>]: only lays out the editor of --editor-identity there (with the test executable as
#   JAGE_GUI_EDITOR places it) and checks with dyld that each tries and loads nothing outside it.
# When the limit hits, the run names the case it was in, ends its processes and removes and names what they left in JAGE_GUI_TEMP_DIR; each case logs its seconds.
# Every run in the session sets JAGE_GUI_TESTS=1, the switch that lets a test open windows (manual 01, "Test windows"); no other job sets it.
set -euo pipefail
UIDN=$(id -u)
TIMEOUT=${JAGE_GUI_TIMEOUT:-300}
# a layout is copied without its projects' caches and per-process files (manual 01, "Test layouts")
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SYNC="$ROOT/cmake/sync_project.cmake"
# the mode editor_layout names in its messages
LAYOUT_MODE=editor-identity

# The runner user must be logged in at the console (auto-login on the runner Mac): without it there is no window server.
console_session() {
  local owner
  owner=$(stat -f %Su /dev/console 2> /dev/null || echo unknown)
  if [ "$owner" = "$(id -un)" ] && launchctl print "gui/$UIDN" > /dev/null 2>&1; then
    echo "console session: $owner is logged in at the console of $(hostname)"
    return 0
  fi
  echo "NO CONSOLE USER: $(id -un) is not logged in at the console of $(hostname) (console owner: $owner); the GUI tests need a window server" >&2
  echo "enable auto-login for $(id -un) on this Mac (manual 01, \"Test windows\")" >&2
  return 1
}

# a step of editor_layout that fails stops it with its command named: callers test its status, which turns off set -e inside it
layout_step() {
  "$@" || { local rc=$?; echo "$LAYOUT_MODE: the layout step failed with $rc: $*" >&2; return "$rc"; }
}

# The editor of --editor-identity in <folder>: cli/jage and the Slang libraries it loads through @rpath, none read from the build's volume.
editor_layout() {
  local build=$1 out=$2 slang lib bin deps dep missing=0
  [ -x "$build/cli/jage" ] || { echo "$LAYOUT_MODE: $build/cli/jage is not executable (build the target jage)" >&2; return 2; }
  slang=$(sed -n 's/^JAGE_SLANG_LIB_DIR:INTERNAL=//p' "$build/CMakeCache.txt" 2> /dev/null || true)
  layout_step mkdir -p "$out/bin" "$out/share/jage/engine/editor" "$out/share/jage/shaders" "$out/home" || return
  layout_step cp "$build/cli/jage" "$out/bin/jage" || return
  # the files the player's layout takes (engine/player/CMakeLists.txt): versioned names only
  if [ -n "$slang" ]; then
    for lib in "$slang"/libslang-compiler.*.dylib "$slang"/libslang-glsl*.dylib "$slang"/libslang-rt.*.dylib; do
      [ ! -f "$lib" ] || layout_step cp "$lib" "$out/bin/" || return
    done
  fi
  for bin in "$out/bin"/*; do
    deps=$(layout_step otool -L "$bin") || return
    for dep in $(echo "$deps" | awk 'NR > 1 && $1 ~ /^@rpath\// { sub(/^@rpath\//, "", $1); print $1 }'); do
      if [ ! -f "$out/bin/$dep" ]; then
        echo "$LAYOUT_MODE: $(basename "$bin") loads @rpath/$dep, which is not in $out/bin (JAGE_SLANG_LIB_DIR: ${slang:-not in $build/CMakeCache.txt}): dyld would read it from the build's volume" >&2
        missing=1
      fi
    done
  done
  [ "$missing" = 0 ] || return 1
  layout_step cmake "-DSRC=$ROOT/engine/editor/theme" "-DDST=$out/share/jage/engine/editor/theme" -DLAYOUT=ON -P "$SYNC" || return
  layout_step cmake "-DSRC=$ROOT/engine/editor/shaders" "-DDST=$out/share/jage/engine/editor/shaders" -DLAYOUT=ON -P "$SYNC" || return
  if [ -d "$build/share/jage/fonts" ]; then
    layout_step cmake "-DSRC=$build/share/jage/fonts" "-DDST=$out/share/jage/fonts" -DLAYOUT=ON -P "$SYNC" || return
  fi
  layout_step cmake "-DSRC=$ROOT/engine/shaders/library" "-DDST=$out/share/jage/shaders/library" -DLAYOUT=ON -P "$SYNC" || return
  if [ -d "$build/share/jage/shader-dependencies" ]; then
    layout_step cmake "-DSRC=$build/share/jage/shader-dependencies" "-DDST=$out/share/jage/shader-dependencies" -DLAYOUT=ON -P "$SYNC" || return
  fi
}

# dyld prints every path it tries (an open on the build's volume blocks a process of the GUI session before main) and every image it maps:
# <folder> <executable> <its expected exit> <args>... fails, naming them, on paths outside the folder, /System and /usr/lib
dyld_check() {
  local out=$1 exe=$2 expect=$3 rc=0 foreign log
  shift 3
  log="$out/dyld-$(basename "$exe").log"
  DYLD_PRINT_SEARCHING=1 DYLD_PRINT_LIBRARIES=1 "$exe" "$@" > /dev/null 2> "$log" || rc=$?
  if [ "$rc" != "$expect" ]; then
    echo "$LAYOUT_MODE: $exe $* ended with $rc, expected $expect; dyld's last lines:" >&2
    tail -n 5 "$log" >&2
    return 1
  fi
  if ! grep -q -F -x -e "$exe" <(sed -En 's/^dyld\[[0-9]+\]: (<[^>]*> )?(\/.*)$/\2/p' "$log"); then
    echo "$LAYOUT_MODE: dyld printed no image line for $exe ($(wc -l < "$log" | tr -d ' ') lines): the check would see nothing" >&2
    return 1
  fi
  foreign=$(sed -En 's/^dyld\[[0-9]+\]: +possible path\(([^)]*)\): "(.*)"$/\2 (tried, \1)/p; s/^dyld\[[0-9]+\]: (<[^>]*> )?(\/.*)$/\2 (mapped)/p' "$log" \
    | awk -v o="$out/" '
      function canon(p,  n, a, i, k, r) {
        n = split(p, a, "/"); k = 0
        for (i = 1; i <= n; i++) { if (a[i] == "" || a[i] == ".") continue; if (a[i] == "..") { if (k > 0) k--; continue }; st[++k] = a[i] }
        r = ""; for (i = 1; i <= k; i++) r = r "/" st[i]
        return r
      }
      { c = $0; if (match($0, / \([^()]*\)$/)) c = substr($0, 1, RSTART - 1); c = canon(c) "/" }
      index(c, "/System/") != 1 && index(c, "/usr/lib/") != 1 && index(c, o) != 1' | sort -u)
  if [ -n "$foreign" ]; then
    echo "$LAYOUT_MODE: the laid-out executable $(basename "$exe") tries or loads paths outside $out:" >&2
    echo "$foreign" >&2
    return 1
  fi
}

# A test executable as bin/tests of an editor layout: its build's absolute rpaths (JAGE_SLANG_LIB_DIR on the build's volume) give way to @executable_path
tests_layout() {
  local exe=$1 out=$2 rp
  layout_step cp "$exe" "$out/bin/tests" || return
  for rp in $(otool -l "$out/bin/tests" | awk '$1 == "cmd" { c = $2 } c == "LC_RPATH" && $1 == "path" { print $2 }'); do
    case "$rp" in @*) ;; *) layout_step install_name_tool -delete_rpath "$rp" "$out/bin/tests" || return ;; esac
  done
  layout_step install_name_tool -add_rpath @executable_path "$out/bin/tests" || return
  layout_step codesign -f -s - "$out/bin/tests" 2> /dev/null || return
}

if [ "${1:-}" = "--check" ]; then
  console_session
  exit $?
fi
USAGE="usage: macos-gui-test.sh --check | <test executable> <suite>... | --player <built layout> <player name> | --built <built layout> <player name> | --editor-identity <build dir> | --editor-layout <build dir> <folder> [<test executable>]"
if [ "${1:-}" = "--editor-layout" ]; then
  OUT=${3:?$USAGE}
  rm -rf "$OUT"
  mkdir -p "$OUT"
  OUT=$(cd "$OUT" && pwd -P)
  LAYOUT_MODE=editor-layout
  editor_layout "${2:?$USAGE}" "$OUT" || exit $?
  dyld_check "$OUT" "$OUT/bin/jage" 0 version || exit 1
  if [ -n "${4:-}" ]; then
    tests_layout "$4" "$OUT" || exit $?
    # a suite name that selects nothing: the runner starts, announces no test and ends with 1
    dyld_check "$OUT" "$OUT/bin/tests" 1 jage-layout-check || exit 1
  fi
  echo "editor-layout: $OUT/bin/jage${4:+ and its tests} try and load only the system's paths and their own ($(ls "$OUT/bin" | tr '\n' ' '))"
  exit 0
fi
PLAYER=0
BUILT=0
EDITOR_ID=0
if [ "${1:-}" = "--player" ] || [ "${1:-}" = "--built" ]; then
  if [ "$1" = "--player" ]; then PLAYER=1; else BUILT=1; fi
  LAYOUT=${2:?$USAGE}
  NAME=${3:?$USAGE}
elif [ "${1:-}" = "--editor-identity" ]; then
  EDITOR_ID=1
  BUILD_DIR=${2:?$USAGE}
else
  EXE=${1:?$USAGE}
  shift
  [ "$#" -gt 0 ] || { echo "$USAGE" >&2; exit 2; }
fi
console_session || exit 1

DIR=$(mktemp -d "/private/tmp/jage-gui.XXXXXX")
LABEL="io.jage.gui-test.$$"
DOMAIN="gui/$UIDN"
cleanup() {
  launchctl bootout "$DOMAIN/$LABEL" > /dev/null 2>&1 || true
  # a bundle started through LaunchServices is no child of the agent: one that still runs out of this folder is stopped with it
  pkill -f "$DIR/" > /dev/null 2>&1 || true
  rm -rf "$DIR"
}
trap cleanup EXIT

# a process and everything it started
tree_pids() { local c; echo "$1"; for c in $(pgrep -P "$1" 2> /dev/null); do tree_pids "$c"; done; }

# At the deadline: the agent's processes and the bundles that run out of $DIR are ended, then what they left in JAGE_GUI_TEMP_DIR
# (their jage-t-<pid>-* folders, a runtime's clr-debug-pipe-<pid>-* and dotnet-diagnostic-<pid>-*) is removed and named.
stop_at_deadline() {
  local agent p pids
  agent=$(launchctl print "$DOMAIN/$LABEL" 2> /dev/null | awk '$1 == "pid" && $2 == "=" { print $3; exit }' || true)
  pids=$({ [ -z "$agent" ] || tree_pids "$agent"; for p in $(pgrep -f "$DIR/" 2> /dev/null); do tree_pids "$p"; done; } | sort -un | tr '\n' ' ')
  cleanup
  for _ in $(seq 1 100); do
    p=""
    for p in $pids; do kill -0 "$p" 2> /dev/null && break; p=""; done
    [ -n "$p" ] || break
    sleep 0.1
  done
  [ -z "$p" ] || { for p in $pids; do kill -9 "$p" 2> /dev/null || true; done; sleep 0.5; }
  if [ -n "${JAGE_GUI_TEMP_DIR:-}" ] && [ -n "$pids" ]; then
    # shellcheck disable=SC2086
    python3 -X utf8 -I "$ROOT/tools/ci/check_test_temp.py" --remove-ended "$JAGE_GUI_TEMP_DIR" --pids $pids || true
  fi
}

# each case writes its name and out.log's length before it starts and logs its seconds when it ends
case_funcs() {
  echo "case_begin() { echo \"\$1\" > \"$DIR/case\"; cat \"$DIR/out.log\" 2> /dev/null | wc -l > \"$DIR/case_line\"; case_t0=\$(date +%s); }"
  echo "case_end() { echo \"case \$(cat \"$DIR/case\"): \$((\$(date +%s) - case_t0)) s\" >> \"$DIR/out.log\"; }"
}

# --player failure line: names an open system alert or lock screen when it blocked focus-gated --native-input
player_exit_message() {
  local status=$1 expect=$2 blocker=${3:-}
  if [ -n "$blocker" ]; then
    echo "the GUI run ended with $status, expected $expect: $blocker held the foreground on the console session, so macOS gave the game window no key focus and its focus gate (set_input_needs_focus) dropped --native-input; dismiss the alert or unlock the console"
  else
    echo "the GUI run ended with $status, expected $expect"
  fi
}

EXPECT=0
if [ "$PLAYER" = 1 ]; then
  # the test game's button ends the run with 7 when the click arrived on it (tests/testgame/csharp/Presentation.cs)
  EXPECT=7
  cmake "-DSRC=$LAYOUT" "-DDST=$DIR/game" -DLAYOUT=ON -P "$SYNC"
  echo '[{"frame": 60, "click": [320, 180]}]' > "$DIR/click.json"
  {
    echo '#!/bin/bash'
    echo "cd \"$DIR/game\""
    echo 'export JAGE_GUI_TESTS=1'
    echo 'export CI=1'
    [ -z "${JAGE_GUI_TEMP_DIR:-}" ] || echo "export TMPDIR=\"$JAGE_GUI_TEMP_DIR\" TEMP=\"$JAGE_GUI_TEMP_DIR\" TMP=\"$JAGE_GUI_TEMP_DIR\""
    # while a system alert or the lock screen holds the foreground, the player gets no key window and set_input_needs_focus drops --native-input
    cat << EOF
front=\$(/usr/bin/lsappinfo info -only name "\$(/usr/bin/lsappinfo front)" 2> /dev/null | cut -d '"' -f 4)
if [ "\$front" = UserNotificationCenter ] || [ "\$front" = loginwindow ]; then
  echo "\$front" > "$DIR/foreground_blocker"
  echo "foreground: \$front holds it: no start gets the key window, and the player's focus gate drops window-system --native-input" >> "$DIR/out.log"
else
  echo "foreground: \${front:-an unknown application} has it: a start takes the key window" >> "$DIR/out.log"
fi
EOF
    case_funcs
    echo "case_begin \"the built test game, its button clicked ($NAME)\""
    echo "\"./$NAME\" --frames 240 --fixed-hz 60 --size 640x360 --native-input --input \"$DIR/click.json\" -- --click-quit >> \"$DIR/out.log\" 2>&1"
    echo 'st=$?'
    cat << EOF
if [ "\$st" != 7 ] && [ ! -f "$DIR/foreground_blocker" ]; then
  front_after=\$(/usr/bin/lsappinfo info -only name "\$(/usr/bin/lsappinfo front)" 2> /dev/null | cut -d '"' -f 4)
  if [ "\$front_after" = UserNotificationCenter ] || [ "\$front_after" = loginwindow ]; then
    echo "\$front_after" > "$DIR/foreground_blocker"
    echo "foreground (after run): \$front_after holds it: the player's focus gate dropped window-system --native-input" >> "$DIR/out.log"
  fi
fi
EOF
    echo 'case_end'
    echo "echo \$st > \"$DIR/status\""
  } > "$DIR/run.sh"
elif [ "$BUILT" = 1 ]; then
  # the agent runs CMake itself: one on the runner's volume, directly or through a link, could not start there
  CMAKE=$(command -v cmake)
  REAL=$(/bin/realpath "$CMAKE" 2> /dev/null || /usr/bin/readlink -f "$CMAKE" 2> /dev/null || true)
  case "$CMAKE:$REAL" in /Volumes/* | *:/Volumes/* | *:) echo "cmake at $CMAKE (really ${REAL:-unresolved}) is on a volume a process of the GUI session cannot read, or does not resolve" >&2; exit 2 ;; esac
  cmake "-DSRC=$LAYOUT" "-DDST=$DIR/game" -DLAYOUT=ON -P "$SYNC"
  # the script and the four CMake files it includes, at the same places relative to each other
  mkdir -p "$DIR/src/cmake" "$DIR/src/engine/player/tests"
  cp "$ROOT/cmake/JageSyncProject.cmake" "$ROOT/cmake/JageTestWindows.cmake" "$ROOT/cmake/JageTestTemp.cmake" "$ROOT/cmake/JageTestDevice.cmake" "$DIR/src/cmake/"
  cp "$ROOT/engine/player/tests/run_built.cmake" "$DIR/src/engine/player/tests/"
  {
    echo '#!/bin/bash'
    echo "cd \"$DIR\""
    echo 'export JAGE_GUI_TESTS=1'
    echo 'export CI=1'
    GUI_TMP="${JAGE_GUI_TEMP_DIR:-$DIR}"
    echo "export TMPDIR=\"$GUI_TMP\" TEMP=\"$GUI_TMP\" TMP=\"$GUI_TMP\""
    case_funcs
    echo "case_begin \"player.built (run_built.cmake, $NAME)\""
    echo "\"$CMAKE\" \"-DLAYOUT=$DIR/game\" \"-DEXE=$NAME\" -P \"$DIR/src/engine/player/tests/run_built.cmake\" >> \"$DIR/out.log\" 2>&1"
    echo 'st=$?'
    echo 'case_end'
    echo "echo \$st > \"$DIR/status\""
  } > "$DIR/run.sh"
elif [ "$EDITOR_ID" = 1 ]; then
  JAGE_BIN="$BUILD_DIR/cli/jage"
  [ -x "$JAGE_BIN" ] || { echo "editor-identity: $JAGE_BIN is not executable (build the target jage)" >&2; exit 2; }
  # Pin the embedded __TEXT,__info_plist via otool -P (codesign -d reports linker ad-hoc "jage" on dev builds).
  python3 -X utf8 - "$JAGE_BIN" << 'PYEOF'
import plistlib, subprocess, sys
out = subprocess.check_output(["otool", "-P", sys.argv[1]], text=True)
start = out.find("<?xml")
if start < 0:
    sys.exit("editor-identity: cli/jage has no __TEXT,__info_plist section")
pl = plistlib.loads(out[start:].encode("utf-8"))
bid = pl.get("CFBundleIdentifier")
if bid != "io.jage.engine":
    sys.exit(f"editor-identity: expected CFBundleIdentifier=io.jage.engine, got {bid!r}")
if "CFBundleName" in pl:
    sys.exit(f"editor-identity: unexpected CFBundleName={pl['CFBundleName']!r} in cli/jage Info.plist")
print("editor-identity otool: CFBundleIdentifier=io.jage.engine (no CFBundleName)")
PYEOF
  editor_layout "$BUILD_DIR" "$DIR" || exit $?
  {
    echo '#!/bin/bash'
    echo "cd \"$DIR\""
    echo 'export JAGE_GUI_TESTS=1'
    echo 'export CI=1'
    echo "export HOME=\"$DIR/home\""
    echo 'unset JAGE_USER_CACHE_DIR JAGE_USER_DATA_DIR'
    echo "export JAGE_SHADER_LIBRARY=\"$DIR/share/jage/shaders/library\""
    case_funcs
    echo 'rc=0'
    echo 'case_begin "editor start 1 (crash-relaunch probe via kill -9)"'
    echo 'echo "=== editor start 1 (crash-relaunch probe via kill -9) ===" >> out.log'
    echo "\"$DIR/bin/jage\" editor --frames 600 --log-stdout >> out.log 2>&1 &"
    echo 'ep=$!'
    echo 'for _ in $(seq 1 150); do grep -q "app identity:" out.log && break; kill -0 "$ep" 2>/dev/null || break; sleep 0.1; done'
    echo 'sleep 0.5'
    echo 'kill -9 "$ep" 2>/dev/null || true'
    echo 'wait "$ep" 2>/dev/null || true'
    echo 'case_end'
    echo 'case_begin "editor start 2"'
    echo 'echo "=== editor start 2 ===" >> out.log'
    echo "\"$DIR/bin/jage\" editor --frames 4 --log-stdout >> out.log 2>&1 || rc=1"
    echo 'case_end'
    echo 'echo $rc > status'
  } > "$DIR/run.sh"
else
  RUN=./tests
  if [ -n "${JAGE_GUI_EDITOR:-}" ]; then
    # an editor test finds the editor's files beside its executable as an installed editor does, and its Slang libraries through @executable_path
    LAYOUT_MODE=editor-tests
    editor_layout "$JAGE_GUI_EDITOR" "$DIR/editor" || exit $?
    tests_layout "$EXE" "$DIR/editor" || exit $?
    # checked from this process, which reads the build's volume: a library sought there fails here at once, named
    dyld_check "$DIR/editor" "$DIR/editor/bin/tests" 1 jage-layout-check || exit 1
    RUN=./editor/bin/tests
  else
    cp "$EXE" "$DIR/tests"
  fi
  # a process of the GUI session cannot read the runner's volume: a suite's data folder (JAGE_GUI_DATA) is copied beside the executable
  if [ -n "${JAGE_GUI_DATA:-}" ]; then cmake "-DSRC=$JAGE_GUI_DATA" "-DDST=$DIR/data" -DLAYOUT=ON -P "$SYNC"; fi
  APP="$DIR/built/JAGE Test Game.app"
  if [ -n "${JAGE_GUI_APP:-}" ]; then
    [ -f "$DIR/data/$JAGE_GUI_APP" ] || { echo "JAGE_GUI_APP: $JAGE_GUI_APP is no file of JAGE_GUI_DATA (${JAGE_GUI_DATA:-not set})" >&2; exit 2; }
    build=$(cd "$JAGE_GUI_DATA/../.." && pwd -P)
    cmake --build "$build" --target jage_player_runtime --parallel 2
    cmake "-DSRC=$ROOT/tests/testgame/project" "-DDST=$DIR/bundle-project" -P "$SYNC"
    "$build/cli/jage" assets scan --project "$DIR/bundle-project"
    bundle_started=$(date +%s)
    CI=1 "$build/cli/jage" build "$DIR/bundle-project" --platform macos --out "$DIR/built" --development --coreclr \
      --runtime "$build/player/runtime" --assembly "$build/csharp/bin/TestGame.dll" --lock-wait 120
    echo "GUI test game export took $(($(date +%s) - bundle_started)) seconds"
    /usr/bin/codesign --verify --strict "$APP"
  fi
  {
    echo '#!/bin/bash'
    echo "cd \"$DIR\""
    echo 'export JAGE_GUI_TESTS=1'
    echo 'export CI=1'  # A failed player prints its reason without opening a box.
    [ -z "${JAGE_GUI_TEMP_DIR:-}" ] || echo "export TMPDIR=\"$JAGE_GUI_TEMP_DIR\" TEMP=\"$JAGE_GUI_TEMP_DIR\" TMP=\"$JAGE_GUI_TEMP_DIR\""
    [ ! -d "$DIR/data" ] || echo "export JAGE_GUI_TEST_DATA=\"$DIR/data\""
    [ ! -d "$APP" ] || echo "export JAGE_GUI_TEST_APP=\"$APP\""
    # while an alert of the system is in front (UserNotificationCenter), macOS gives the foreground to no start: the suites then require no key window
    cat << 'EOF'
front_app() { /usr/bin/lsappinfo info -only name "$(/usr/bin/lsappinfo front)" 2> /dev/null | cut -d '"' -f 4; }
front=$(front_app)
if [ "$front" = UserNotificationCenter ]; then
  echo "foreground: an open system alert holds it (UserNotificationCenter): no start gets it, the suites require no key window" >> out.log
else
  echo "foreground: ${front:-an unknown application} has it: a start takes it, the suites require the key window" >> out.log
  export JAGE_GUI_FOREGROUND=1
fi
EOF
    case_funcs
    [ -z "${JAGE_GUI_EDITOR:-}" ] || echo "export JAGE_SHADER_LIBRARY=\"$DIR/editor/share/jage/shaders/library\" HOME=\"$DIR/editor/home\" JAGE_USER_CACHE_DIR=\"$DIR/editor/home/cache\" JAGE_USER_DATA_DIR=\"$DIR/editor/home/data\""
    echo 'rc=0'
    for suite in "$@"; do
      echo "case_begin \"$(basename "$EXE") $suite\""
      echo "$RUN $suite >> out.log 2>&1 || rc=1"
      echo 'case_end'
      echo "echo \"foreground after $suite: \$(front_app)\" >> out.log"
    done
    echo 'echo $rc > status'
  } > "$DIR/run.sh"
fi
chmod +x "$DIR/run.sh"

cat > "$DIR/job.plist" << EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>$LABEL</string>
  <key>ProgramArguments</key><array><string>/bin/bash</string><string>$DIR/run.sh</string></array>
  <key>RunAtLoad</key><true/>
  <key>LimitLoadToSessionType</key><string>Aqua</string>
</dict></plist>
EOF

if ! launchctl bootstrap "$DOMAIN" "$DIR/job.plist"; then
  echo "launchctl bootstrap $DOMAIN failed: this job cannot start an agent in the GUI session" >&2
  exit 1
fi
START=$(date +%s)
while [ ! -f "$DIR/status" ]; do
  if [ $(($(date +%s) - START)) -ge "$TIMEOUT" ]; then
    running=$(cat "$DIR/case" 2> /dev/null || echo "none, the agent started no case")
    # a test executable prints "  <suite>.<name>" before each test (engine/test/src/test.cpp): the last one since the case began is running
    running_test=""
    if [ -n "${EXE:-}" ] && [ -f "$DIR/out.log" ]; then
      running_test=$(tail -n +"$(($(cat "$DIR/case_line" 2> /dev/null || echo 0) + 1))" "$DIR/out.log" | sed -En 's/^  ([A-Za-z0-9_]+\.[A-Za-z0-9_]+)$/\1/p' | tail -n 1 || true)
    fi
    quiet=""
    [ -z "${EXE:-}" ] || [ -n "$running_test" ] || [ ! -f "$DIR/case" ] || quiet=", which announced no test: it waits before its main (dyld's search on the build's volume was one such wait)"
    echo "the GUI tests did not finish in $TIMEOUT s; the case running: $running${running_test:+, its test $running_test}$quiet" >&2
    [ ! -f "$DIR/out.log" ] || cat "$DIR/out.log"
    stop_at_deadline
    exit 1
  fi
  sleep 1
done
cat "$DIR/out.log"
echo "the GUI tests took $(($(date +%s) - START)) s of $TIMEOUT"
STATUS=$(cat "$DIR/status")
if [ "$STATUS" != "$EXPECT" ]; then
  blocker=""
  if [ "$PLAYER" = 1 ] && [ -f "$DIR/foreground_blocker" ]; then blocker=$(cat "$DIR/foreground_blocker"); fi
  player_exit_message "$STATUS" "$EXPECT" "$blocker" >&2
  exit 1
fi
# --built: the test must have run in the window, not offscreen (cmake/JageTestWindows.cmake prints the line)
if [ "$BUILT" = 1 ] && ! grep -q "windows: JAGE_GUI_TESTS=1 declares that this run may open windows" "$DIR/out.log"; then
  echo "player.built did not say that it opens the game window: the run was not windowed" >&2
  exit 1
fi
if [ "$EDITOR_ID" = 1 ]; then
  hits=$(grep -c "app identity: bundle=io.jage.engine menu=JAGE policy=regular dock_icon_applied=1 restorable_windows=0 unexpected_windows=0" "$DIR/out.log" || true)
  if [ "$hits" -ne 2 ]; then
    echo "editor-identity: expected 2 starts (kill -9 then relaunch) with bundle=io.jage.engine, menu=JAGE, regular policy, dock_icon_applied=1, restorable_windows=0 and unexpected_windows=0 (got $hits)" >&2
    exit 1
  fi
fi
