#!/usr/bin/env bash
# Open one issue for each newest Ubuntu package version that window glass does not support.
# Input: the output of `apt-cache madison`, newest version first for each package.
set -euo pipefail
gate="$(dirname "$0")/../desktop/window-glass/native/compatible"
seen=" "
while read -r package _ version _ _ suite _; do
  case "$seen" in *" $package "*) continue ;; esac
  seen="$seen$package "
  if grep -qF "'$version'" "$gate"; then
    echo "ok: $package $version"
    continue
  fi
  title="Window glass needs a build for Ubuntu's $package $version"
  echo "::warning::$title (${suite%/*})"
  if [ -z "$(gh issue list --state all --search "in:title \"$title\"" --json title --jq ".[] | select(.title == \"$title\") | .title")" ]; then
    gh issue create --title "$title" --body "Ubuntu offers \`$package\` \`$version\` in \`${suite%/*}\`. Window glass falls back to its slower renderer on every computer that installs it, until a build supports this version."
  fi
done < "$1"
