#!/usr/bin/env bash
# Sourced by windows-guest.sh and tools/ci/check_ctest_parts.py: splits JAGE_WIN_CTEST_ARGS, "-R <regex>" or "-E <regex>" or empty,
# into CTEST_FLAG and CTEST_REGEX. The regex ends up in a PowerShell and a cmd line of the guest, so it has one shape: the characters
# of the table below, no space, no trailing backslash (it would escape the closing quote). Returns 1 with a message otherwise.
ctest_args_parse() {
  CTEST_FLAG=
  CTEST_REGEX=
  local LC_ALL=C
  [ -n "$1" ] || return 0
  local allowed='^[A-Za-z0-9_.^$|\\()-]+$'
  case "$1" in
    "-R "* | "-E "*) ;;
    *) echo "JAGE_WIN_CTEST_ARGS is -R or -E and one regular expression, not: $1" >&2; return 1 ;;
  esac
  local flag=${1%% *} regex=${1#* }
  if ! [[ $regex =~ $allowed ]] || [[ $regex == *\\ ]]; then
    echo "JAGE_WIN_CTEST_ARGS: the expression may hold only letters, digits and _ . ^ \$ | \\ ( ) - and must not end in a backslash: $regex" >&2
    return 1
  fi
  CTEST_FLAG=$flag
  CTEST_REGEX=$regex
}
