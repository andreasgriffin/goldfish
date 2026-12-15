#!/bin/bash
# A universal binary can link to Homebrew on just one architecture. Check
# every slice, even on a runner where that library happens to be installed.
set -euo pipefail
otool -arch all -L "$1" | awk '
  /^[[:space:]]/ {
    found = 1
    if ($1 !~ /^\/(System\/Library|usr\/lib)\//) {
      print "Unexpected macOS dependency:", $0
      failed = 1
    }
  }
  END { exit (!found || failed) }
'
