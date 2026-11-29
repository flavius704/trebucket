#!/bin/sh
# SPDX-License-Identifier: EUPL-1.2
# Regenerates docs/cli.md from the built binary's help texts.
# Usage: docs/gen-cli-md.sh [path/to/trebucket]
set -e
T=${1:-build/src/trebucket}
cd "$(dirname "$0")/.."
{
echo "# trebucket command line"
echo
echo "Generated from \`trebucket help\`; regenerate with \`docs/gen-cli-md.sh\` after changing src/cli/help.cpp."
echo
echo "## Overview"
echo
echo '```'
"$T" help
echo '```'
for c in list show add new remove get set edit version validate migrate schema cmdline launch running stop disc logs build data verify projectile lib convert prefix patch config profile sync remote serve mcp kiosk import-dbgl; do
  echo; echo "## $c"; echo; echo '```'; "$T" help "$c"; echo '```'
done
echo
sed -n '/^## Scripting notes/,$p' docs/cli-notes.md
} > docs/cli.md.new
mv docs/cli.md.new docs/cli.md
